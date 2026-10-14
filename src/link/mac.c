#include "mac.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/config.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "link/arq.h"
#include "link/link_int.h"
#include "link/reasm.h"
#include "nvs.h"
#include "radio/radio_ctl.h"

static const char *TAG = "mac";

#define PKTQ_LEN            8
#define PKTQ_BYTES          8192
#define TURN_MAX_MS         4000
#define IDLE_MIN_MS         200
#define IDLE_FLOOR_MS       1000
#define IDLE_AIR_PCT        5
#define MISSED_OFFLINE      8    // 0.36^8 = 0.03 %: no false offline at 20 % loss each way
#define OFFLINE_POLL_MS     2000
#define MISS_RETRY_MS       500  // an unanswered idle POLL is repeated soon
#define SESSION_DROP_S      120
#define TURNAROUND_US       3000
#define EARLY_MARGIN_US     60000   // scheduling jitter of the client's answer
#define TURN_MARGIN_MS      150
#define JOIN_RETRY_MIN_MS   2000
#define JOIN_RETRY_SPAN_MS  3000
#define SEARCH_S            45   // minimum; at least 3 BEACON intervals, see search_us()
#define RESCUE_LISTEN_S     70
#define RESCUE_PERIOD_S     300
#define RESCUE_PERIOD_FAST_S 60
#define RESCUE_BEACON_LEN   56   // upper bound of a BEACON with profile extension, for airtime
#define RESCUE_AFTER_CHANGE_S 600
#define REASM_TIMEOUT_US    15000000LL
#define TRIES_NORMAL        6    // lost turns are refunded; the age limit bounds the rest
#define TRIES_HIGH          8
#define AGE_LOW_US          10000000LL
#define AGE_HIGH_US         60000000LL
#define SLOT_TABLE_MAX      16
#define PROFILE_DELAY_MIN_MS 1500

// payload sizes
#define POLL_LEN            10   // max_frames(1) max_ms(2) rssi(2) snr(1) boot_id(2) idle_max(2, x100 ms)
#define DUTY_POLL_SHARE     4    // idle polling uses at most 1/4 of a duty-cycle budget
#define DUTY_RESERVE_DIV    10   // data stops when less than 1/10 of the budget is left
#define ACK_LEN             6    // rssi(2) snr(1) idle_max(2, x100 ms) flags(1)
#define ACKF_DUTY_LOW       0x01 // client is down to its duty-cycle reserve: poll it slowly
#define JOIN_REQ_FIXED      19   // mac(6) nonce(8) services(1) first_seq(2) proto_cur(1) proto_min(1) + name
#define JOIN_RESP_LEN       29   // client mac(6) server mac(6) nonce(8) slot(1) boot(2) first_seq(2)
                                 // proto(1, agreed) server_cur(1) server_min(1) result(1)
#define JOIN_OK             0
#define JOIN_REFUSED_PROTO  1
#define PROTO_PROBLEM_S     600  // a version problem is shown for 10 min after the last sign
#define PROP_LEN            13   // profile(1) freq(4) sf(1) bw(1) cr(1) preamble(2) sync(1) switch_in_ms(2)

#define I16_NONE            0x7FFF
#define I8_NONE             0x7F

typedef struct {
    uint8_t  type;
    uint8_t  prio;
    uint16_t len;
    uint8_t *data;
} pkt_t;

typedef struct {
    bool     used;
    uint8_t  slot;              // server side: client slot; client side: ADDR_SERVER
    uint8_t  mac[6];
    arq_t    arq;
    reasm_t  reasm;
    pkt_t    q[PKTQ_LEN];
    int      q_n;
    uint32_t q_bytes;
    pkt_t    cur;               // packet being fragmented
    uint8_t  cur_idx;
    uint8_t  cur_cnt;
    // server side polling
    bool     online;
    uint8_t  missed;
    int64_t  next_poll_us;
    uint32_t idle_ms;
    uint32_t peer_idle_ms;      // client's own minimum idle interval (its duty-cycle limit)
    bool     peer_duty_low;     // client reported it is down to its airtime reserve
    bool     probe;             // last turn unanswered with frames in flight: ask for SACK first
    uint32_t gen;               // session generation: changes with every accepted JOIN
    uint8_t  proto;             // protocol version agreed in JOIN
    uint32_t duty_held;         // packets held back: not enough airtime budget for all fragments
    bool     held;              // the next packet is waiting for airtime
    uint32_t probes;
    int64_t  last_heard_us;
    int64_t  offline_since_us;
    uint32_t turns;
    uint32_t missed_total;
    uint32_t stale_rx;     // answers to an earlier turn
    bool     resp_pending;      // JOIN_RESP to send
    uint8_t  join_nonce[8];
    int16_t  last_rssi;         // how we heard its last frame
    int8_t   last_snr_q4;
    bool     have_rx;
    uint32_t test_rx_bytes;
} sess_t;

typedef enum {
    CS_SEARCH = 0,      // listening on the configured profile, JOIN when the server is heard
    CS_JOINED,
    CS_RESCUE,          // listening on the rescue channel
} client_state_t;

typedef struct {
    uint8_t mac[6];
    uint8_t slot;
} slot_entry_t;

static uint8_t        s_own_mac[6];
static uint8_t        s_role;
static sess_t         s_sess[MAC_SESSIONS];
static uint16_t       s_boot_id;
static uint32_t       s_joins;
static uint32_t       s_rescue_beacons;

// server
static slot_entry_t   s_slots[SLOT_TABLE_MAX];
static bool           s_slots_dirty;
static bool           s_turn_active;
static int            s_turn_idx;
static int64_t        s_turn_deadline_us;
static int64_t        s_turn_poll_us;
static bool           s_turn_first_rx;
static bool           s_turn_sent;          // own frames of the turn have left the radio
static bool           s_turn_heard;         // any frame of the client's answer received
static int64_t        s_turn_early_us;      // no preamble by then: the turn is lost
static uint32_t       s_early_misses;
static bool           s_turn_duty_limited;  // data held back by the duty-cycle budget
static uint32_t       s_duty_waits;         // polls postponed for lack of airtime
static int64_t        s_turn_wait_us;       // answer window after the POLL
static bool           s_turn_activity;
static int64_t        s_next_rescue_us;
static int64_t        s_last_change_us;

// client
static client_state_t s_cstate;
static uint8_t        s_my_slot;
static uint8_t        s_server_mac[6];
static uint16_t       s_server_boot;
static bool           s_server_boot_known;
static int64_t        s_last_poll_us;
static uint32_t       s_server_idle_ms;     // server's idle POLL interval (from POLL), 0 = unknown
static int64_t        s_last_server_us;
static int64_t        s_join_due_us;
static int64_t        s_join_retry_us;
static uint8_t        s_join_nonce[8];
static bool           s_join_fresh = true;  // next JOIN_REQ starts a new attempt (new nonce)
static uint32_t       s_gen_ctr;
static uint32_t       s_bulk_gen;
static uint32_t       s_join_dups;          // repeated JOIN_REQ of the current attempt (server)
// Protocol version problems, for the web UI and the display.
static struct {
    bool     pending;      // server: refusal JOIN_RESP to send
    uint8_t  mac[6];
    uint8_t  nonce[8];
    uint8_t  cur, min;     // the peer's versions
    int64_t  at_us;        // 0 = none
} s_vrefuse;
static uint16_t       s_join_first_seq;
static bool           s_turn_seen;          // SACK of the current server turn applied
static int64_t        s_state_since_us;
static bool           s_rescue_found;
static lora_params_t  s_rescue_found_params;
static uint8_t        s_rescue_found_profile;
static bool           s_tuned_rescue;

// both
static bool           s_switch_pending;
static int64_t        s_switch_at_us;
static lora_params_t  s_switch_params;
static uint8_t        s_switch_profile;
static mac_bulk_t     s_bulk;
static int            s_bulk_sess = -1;
static int64_t        s_bulk_start_us;
static uint32_t       s_bulk_retx0;
static uint32_t       s_bulk_given0;

// ---------------------------------------------------------------- helpers

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t air_ms(uint8_t len)
{
    return (radio_ctl_airtime_us((uint8_t)(len + FRAME_HOPTAG_LEN)) + 999) / 1000;   // + hop tag
}

uint32_t mac_idle_max_ms(void)
{
    uint32_t pair = air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + POLL_LEN) + air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + ACK_LEN);
    uint32_t cap = pair * 100u / IDLE_AIR_PCT;
    uint32_t budget = radio_ctl_duty_budget_ms();
    if (budget != UINT32_MAX && budget > 0) {
        // idle POLL+ACK pairs per hour must fit into budget / DUTY_POLL_SHARE
        uint64_t d = (uint64_t)pair * 3600000u * DUTY_POLL_SHARE / budget;
        if (d > cap) {
            cap = d > 600000 ? 600000 : (uint32_t)d;
        }
    }
    return cap > IDLE_FLOOR_MS ? cap : IDLE_FLOOR_MS;
}

// Airtime still usable for data: the last 1/DUTY_RESERVE_DIV of the budget is kept for
// POLL/ACK/BEACON so a saturated link degrades to slow polling instead of going silent.
static uint32_t duty_data_left_ms(void)
{
    uint32_t left = radio_ctl_duty_left_ms();
    if (left == UINT32_MAX) {
        return UINT32_MAX;
    }
    uint32_t reserve = radio_ctl_duty_budget_ms() / DUTY_RESERVE_DIV;
    return left > reserve ? left - reserve : 0;
}

// Idle POLL interval for one client: the stricter of our and the client's airtime limits.
static uint32_t sess_idle_max(const sess_t *s)
{
    uint32_t m = mac_idle_max_ms();
    return s->peer_idle_ms > m ? s->peer_idle_ms : m;
}

// Fragments of one packet may be several poll intervals apart on a slow or duty-limited link.
static int64_t reasm_timeout_us(const sess_t *s)
{
    uint32_t idle = sess_idle_max(s);
    if (s_server_idle_ms > idle) {
        idle = s_server_idle_ms;
    }
    int64_t t = (int64_t)idle * 3000;
    return t > REASM_TIMEOUT_US ? t : REASM_TIMEOUT_US;
}

// Frames of a packet already on its way (later fragments, retransmissions) may use the
// reserve: stopping half way would leave the receiver with a partial packet for minutes.
static bool frame_continues(const arq_slot_t *a)
{
    return a->tries > 0 || (a->is_frag && frag_index(a->frag) > 0);
}

static uint32_t grant_ms(void)
{
    uint32_t g = MAC_TURN_FRAMES * air_ms(FRAME_BODY_MAX);
    return g > TURN_MAX_MS ? TURN_MAX_MS : g;
}

bool mac_proto_problem(mac_proto_problem_t *o)
{
    memset(o, 0, sizeof(*o));
    int64_t now = esp_timer_get_time();
    if (s_vrefuse.at_us && now - s_vrefuse.at_us < PROTO_PROBLEM_S * 1000000LL) {
        o->kind = s_role == ROLE_SERVER ? MAC_PROTO_CLIENT_REFUSED : MAC_PROTO_SERVER_REFUSED;
        memcpy(o->mac, s_vrefuse.mac, 6);
        o->peer_cur = s_vrefuse.cur;
        o->peer_min = s_vrefuse.min;
        o->age_s = (uint32_t)((now - s_vrefuse.at_us) / 1000000);
        return true;
    }
    uint8_t v;
    uint32_t age;
    if (link_int_version_seen(&v, &age) && age < PROTO_PROBLEM_S) {
        o->kind = MAC_PROTO_HEARD;
        o->peer_cur = v;
        o->peer_min = v;
        o->age_s = age;
        return true;
    }
    return false;
}

void mac_rescue_params(lora_params_t *out, int8_t power_dbm)
{
    memset(out, 0, sizeof(*out));
    out->freq_hz = LORA_DEFAULT_FREQ_HZ;
    out->sync_word = LORA_DEFAULT_SYNC;
    out->power_dbm = power_dbm > LORA_POWER_MAX_DBM ? LORA_POWER_MAX_DBM : power_dbm;
    out->high_power = false;
    lora_profile_apply(LORA_PROFILE_RANGE, out);
}

static void params_put(uint8_t *p, const lora_params_t *lp, uint8_t profile)
{
    p[0] = profile;
    put_u32(p + 1, lp->freq_hz);
    p[5] = lp->sf;
    p[6] = lp->bw;
    p[7] = lp->cr;
    put_u16(p + 8, lp->preamble);
    p[10] = lp->sync_word;
}

// Returns false if the parameters are not valid for this radio.
static bool params_get(const uint8_t *p, lora_params_t *lp, uint8_t *profile)
{
    lora_params_t cur;
    radio_ctl_get_applied(&cur);
    *lp = cur;                     // power and high-power mode stay local
    *profile = p[0];
    lp->freq_hz = get_u32(p + 1);
    lp->sf = p[5];
    lp->bw = p[6];
    lp->cr = p[7];
    lp->preamble = get_u16(p + 8);
    lp->sync_word = p[10];
    return lora_params_validate(lp) == NULL && *profile < LORA_PROFILE_COUNT;
}

static int sess_by_slot(uint8_t slot)
{
    for (int i = 0; i < MAC_SESSIONS; i++) {
        if (s_sess[i].used && s_sess[i].slot == slot) {
            return i;
        }
    }
    return -1;
}

static void pkt_free(pkt_t *p)
{
    free(p->data);
    memset(p, 0, sizeof(*p));
}

static void sess_reset(sess_t *s)
{
    for (int i = 0; i < s->q_n; i++) {
        pkt_free(&s->q[i]);
    }
    pkt_free(&s->cur);
    reasm_clear(&s->reasm);
    memset(s, 0, sizeof(*s));
}

// Queue with priorities: the highest priority, then FIFO.
static bool pktq_push(sess_t *s, uint8_t type, uint8_t prio, const uint8_t *data, size_t len)
{
    if (s->q_n >= PKTQ_LEN || s->q_bytes + len > PKTQ_BYTES || len == 0 || reasm_frag_count(len) == 0) {
        return false;
    }
    uint8_t *d = malloc(len);
    if (!d) {
        return false;
    }
    memcpy(d, data, len);
    s->q[s->q_n++] = (pkt_t){ .type = type, .prio = prio, .len = (uint16_t)len, .data = d };
    s->q_bytes += len;
    return true;
}

static int pktq_best(const sess_t *s)
{
    if (s->q_n == 0) {
        return -1;
    }
    int best = 0;
    for (int i = 1; i < s->q_n; i++) {
        if (s->q[i].prio > s->q[best].prio) {
            best = i;
        }
    }
    return best;
}

static bool pktq_pop(sess_t *s, pkt_t *out)
{
    int best = pktq_best(s);
    if (best < 0) {
        return false;
    }
    *out = s->q[best];
    s->q_bytes -= out->len;
    memmove(&s->q[best], &s->q[best + 1], (size_t)(s->q_n - best - 1) * sizeof(pkt_t));
    s->q_n--;
    memset(&s->q[s->q_n], 0, sizeof(pkt_t));
    return true;
}

// Moves fragments of queued packets into the ARQ window.
static void fill_window(sess_t *s, int64_t now)
{
    while (arq_can_push(&s->arq)) {
        if (!s->cur.data) {
            int b = pktq_best(s);
            if (b < 0) {
                return;
            }
            // Under a duty-cycle limit a packet is started only if all its fragments fit into
            // the remaining budget: half a packet would wait for airtime up to an hour.
            uint32_t left = duty_data_left_ms();
            if (left != UINT32_MAX) {
                size_t len = s->q[b].len;
                size_t full = (len - 1) / ARQ_FRAME_MAX;
                uint32_t need = (uint32_t)full * air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + ARQ_FRAME_MAX) +
                                air_ms((uint8_t)(FRAME_HDR_LEN + FRAME_SACK_LEN + (len - full * ARQ_FRAME_MAX)));
                need += air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + POLL_LEN);
                if (need > left) {
                    if (!s->held) {
                        s->duty_held++;
                    }
                    s->held = true;
                    return;
                }
            }
            s->held = false;
            if (!pktq_pop(s, &s->cur)) {
                return;
            }
            s->cur_idx = 0;
            s->cur_cnt = reasm_frag_count(s->cur.len);
        }
        size_t off = (size_t)s->cur_idx * ARQ_FRAME_MAX;
        size_t n = s->cur.len - off > ARQ_FRAME_MAX ? ARQ_FRAME_MAX : s->cur.len - off;
        bool frag = s->cur_cnt > 1;
        bool high = s->cur.prio >= 2;
        arq_push(&s->arq, s->cur.type, s->cur.prio, frag, frag ? frag_field(s->cur_idx, s->cur_cnt) : 0,
                 s->cur.data + off, (uint8_t)n, high ? TRIES_HIGH : TRIES_NORMAL,
                 high ? AGE_HIGH_US : AGE_LOW_US);
        if (++s->cur_idx >= s->cur_cnt) {
            pkt_free(&s->cur);
        }
    }
}

static bool sess_has_tx(sess_t *s)
{
    return s->q_n > 0 || s->cur.data || arq_pending(&s->arq);
}

// Builds a reliable data frame for slot `a` (marks it sent).
static size_t build_data(uint8_t *buf, sess_t *s, arq_slot_t *a, uint8_t dst, uint8_t src, bool eot, int64_t now)
{
    uint16_t ab, bits;
    arq_sack(&s->arq, &ab, &bits);
    uint8_t flags = FF_ACKREQ | FF_SACK | (uint8_t)(a->prio << FF_PRIO_SHIFT) | (a->is_frag ? FF_FRAG : 0) |
                    (eot ? FF_EOT : 0);
    if (a->type == FT_PROFILE_PROP && a->len >= PROP_LEN && s_switch_pending) {
        int64_t left = (s_switch_at_us - now) / 1000;
        put_u16(a->data + 11, (uint16_t)(left < 0 ? 0 : left > 60000 ? 60000 : left));   // time left now
    }
    size_t h = link_int_hdr(buf, s->proto, a->type, flags, dst, src, a->seq, a->frag, ab, bits);
    memcpy(buf + h, a->data, a->len);
    arq_mark_sent(&s->arq, a, now);
    return h + a->len;
}

// Delivers a complete packet to the upper layers.
static void deliver(sess_t *s, uint8_t type, const uint8_t *d, size_t len, int64_t now)
{
    switch (type) {
    case FT_TEST:
        s->test_rx_bytes += (uint32_t)len;
        break;
    case FT_PROFILE_PROP: {
        lora_params_t lp;
        uint8_t prof;
        if (s_role != ROLE_SERVER && len >= PROP_LEN && params_get(d, &lp, &prof)) {
            uint16_t in_ms = get_u16(d + 11);
            s_switch_params = lp;
            s_switch_profile = prof;
            s_switch_at_us = now + (int64_t)in_ms * 1000;
            s_switch_pending = true;
            ESP_LOGW(TAG, "profile change from the server: %s %.3f MHz SF%u in %u ms", lora_profile_name(prof),
                     lp.freq_hz / 1e6, lp.sf, in_ms);
        }
        break;
    }
    default:
        break;   // stage 5+: data channel, stage 8: IP tunnel
    }
}

static void rx_data(sess_t *s, const frame_hdr_t *h, const uint8_t *p, size_t plen, int64_t now)
{
    if (arq_rx(&s->arq, h->seq) != ARQ_RX_DELIVER) {
        return;
    }
    if (!(h->flags & FF_FRAG)) {
        deliver(s, h->type, p, plen, now);
        return;
    }
    uint8_t *buf;
    size_t len, alloc;
    if (reasm_add(&s->reasm, h->seq, h->frag, h->type, p, plen, now, &buf, &len, &alloc)) {
        deliver(s, h->type, buf, len, now);
        reasm_release(buf, alloc);
    }
}

// ---------------------------------------------------------------- slot table (server)

static void slots_load(void)
{
    nvs_handle_t h;
    size_t len = sizeof(s_slots);
    memset(s_slots, 0, sizeof(s_slots));
    if (nvs_open("slots", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "tab", s_slots, &len) != ESP_OK || len != sizeof(s_slots)) {
            memset(s_slots, 0, sizeof(s_slots));
        }
        nvs_close(h);
    }
}

static void slots_save(void)
{
    nvs_handle_t h;
    if (nvs_open("slots", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "tab", s_slots, sizeof(s_slots));
        nvs_commit(h);
        nvs_close(h);
    }
}

static uint8_t slot_for(const uint8_t mac[6])
{
    for (int i = 0; i < SLOT_TABLE_MAX; i++) {
        if (s_slots[i].slot && memcmp(s_slots[i].mac, mac, 6) == 0) {
            return s_slots[i].slot;
        }
    }
    // new device: lowest free slot number in a free entry
    for (int i = 0; i < SLOT_TABLE_MAX; i++) {
        if (s_slots[i].slot == 0) {
            uint8_t cand = 1;
            for (bool clash = true; clash && cand < ADDR_UNREG;) {
                clash = false;
                for (int k = 0; k < SLOT_TABLE_MAX; k++) {
                    if (s_slots[k].slot == cand) {
                        clash = true;
                        cand++;
                        break;
                    }
                }
            }
            memcpy(s_slots[i].mac, mac, 6);
            s_slots[i].slot = cand;
            s_slots_dirty = true;
            return cand;
        }
    }
    return 0;   // table full
}

// ---------------------------------------------------------------- server receive

static void server_join_req(const frame_hdr_t *h, const uint8_t *p, size_t plen, int64_t now)
{
    if (plen < JOIN_REQ_FIXED) {
        return;
    }
    uint8_t c_cur = p[17], c_min = p[18];
    uint8_t agreed = c_cur < PROTO_VERSION ? c_cur : PROTO_VERSION;
    if (agreed < PROTO_MIN || agreed < c_min) {
        // No common version: answer with a refusal so the client can tell the user why.
        bool same = s_vrefuse.at_us && memcmp(s_vrefuse.mac, p, 6) == 0 && memcmp(s_vrefuse.nonce, p + 6, 8) == 0;
        memcpy(s_vrefuse.mac, p, 6);
        memcpy(s_vrefuse.nonce, p + 6, 8);
        s_vrefuse.cur = c_cur;
        s_vrefuse.min = c_min;
        s_vrefuse.at_us = now;
        s_vrefuse.pending = true;
        if (!same) {
            ESP_LOGW(TAG, "JOIN %02X%02X%02X%02X%02X%02X refused: client protocol v%u..v%u, server v%u..v%u",
                     p[0], p[1], p[2], p[3], p[4], p[5], c_min, c_cur, PROTO_MIN, PROTO_VERSION);
        }
        return;
    }
    if (s_vrefuse.at_us && memcmp(s_vrefuse.mac, p, 6) == 0) {
        s_vrefuse.at_us = 0;   // that client found a common version now
        s_vrefuse.pending = false;
    }
    uint8_t slot = slot_for(p);
    if (!slot) {
        ESP_LOGW(TAG, "slot table full, JOIN refused");
        return;
    }
    int i = sess_by_slot(slot);
    if (i < 0) {
        for (i = 0; i < MAC_SESSIONS && s_sess[i].used; i++) {
        }
        if (i >= MAC_SESSIONS) {
            ESP_LOGW(TAG, "too many sessions, JOIN refused");
            return;
        }
    }
    sess_t *s = &s_sess[i];
    if (s->used && memcmp(s->mac, p, 6) == 0 && memcmp(s->join_nonce, p + 6, 8) == 0) {
        s->resp_pending = true;   // our JOIN_RESP was lost: answer again, keep the session
        s->last_heard_us = now;
        s_join_dups++;
        return;
    }
    if (s_turn_active && s_turn_idx == i) {
        s_turn_active = false;   // the client restarted during its turn
    }
    sess_reset(s);
    s->used = true;
    s->slot = slot;
    memcpy(s->mac, p, 6);
    memcpy(s->join_nonce, p + 6, 8);
    arq_init(&s->arq, (uint16_t)esp_random());
    arq_set_rx_base(&s->arq, get_u16(p + 15));
    reasm_init(&s->reasm);
    s->online = true;
    s->resp_pending = true;
    s->idle_ms = IDLE_MIN_MS;
    s->last_heard_us = now;
    s->next_poll_us = now + 100000;
    s->gen = ++s_gen_ctr;
    s->proto = agreed;
    s_joins++;
    ESP_LOGI(TAG, "JOIN %02X%02X%02X%02X%02X%02X -> slot %u", p[0], p[1], p[2], p[3], p[4], p[5], slot);
}

static void server_end_turn(int64_t now, bool answered)
{
    sess_t *s = &s_sess[s_turn_idx];
    s_turn_active = false;
    s->turns++;
    if (answered) {
        s->missed = 0;
        if (!s->online) {
            ESP_LOGI(TAG, "slot %u back online", s->slot);
        }
        s->online = true;
    } else {
        s->missed++;
        s->missed_total++;
        arq_turn_lost(&s->arq, now);    // no feedback: everything goes again, tries refunded
        // Most frames of the lost turn usually arrived and only the answer was lost: a bare
        // POLL (a few ms of air) fetches the SACK before anything is resent.
        s->probe = arq_in_flight(&s->arq) > 0;
        link_int_exchange(s->mac, false, 0, false, 0, 0);
        if (s->missed >= MISSED_OFFLINE && s->online) {
            s->online = false;
            s->offline_since_us = now;
            ESP_LOGW(TAG, "slot %u offline (%u polls unanswered)", s->slot, s->missed);
        }
    }
    uint32_t idle_cap = sess_idle_max(s);
    if (!s->online) {
        s->next_poll_us = now + (int64_t)(idle_cap > OFFLINE_POLL_MS ? idle_cap : OFFLINE_POLL_MS) * 1000;
    } else if (s_turn_activity || (sess_has_tx(s) && !s_turn_duty_limited && !s->peer_duty_low && !s->held)) {
        s->idle_ms = IDLE_MIN_MS;
        s->next_poll_us = now;            // more to do: next turn right away
    } else if (!answered) {
        // idle POLL lost: repeat soon, unless the airtime limit stretches the interval
        s->next_poll_us = now + (int64_t)(idle_cap > IDLE_FLOOR_MS ? idle_cap : MISS_RETRY_MS) * 1000;
    } else {
        uint32_t max = idle_cap;
        s->idle_ms = s->idle_ms * 2 > max ? max : s->idle_ms * 2;
        s->next_poll_us = now + (int64_t)s->idle_ms * 1000;
    }
}

static void server_rx(const frame_hdr_t *h, const uint8_t *p, size_t plen, int16_t rssi, int8_t snr_q4, int64_t now)
{
    int i = sess_by_slot(h->src);
    if (i < 0 || h->dst != ADDR_SERVER) {
        return;
    }
    sess_t *s = &s_sess[i];
    s->last_heard_us = now;
    s->last_rssi = rssi;
    s->last_snr_q4 = snr_q4;
    s->have_rx = true;
    link_int_seen(s->mac, ROLE_CLIENT, h->ctr, rssi, snr_q4, now);
    // An answer belongs to the current turn only once our POLL is out: a late answer to the
    // previous turn can arrive while this turn's frames still wait in the radio queue.
    bool in_turn = s_turn_active && s_turn_idx == i && now >= s_turn_poll_us && radio_ctl_tx_idle();
    if (in_turn) {
        s_turn_heard = true;
    }
    if (s_turn_active && s_turn_idx == i && !in_turn) {
        s->stale_rx++;
    }
    if (h->flags & FF_SACK) {
        arq_apply_sack(&s->arq, h->ack_base, h->ack_bitmap);
        if (in_turn && !s_turn_first_rx) {
            s_turn_first_rx = true;
            arq_turn_start(&s->arq, now);
        }
    }
    if (h->type == FT_ACK) {
        if (plen >= ACK_LEN) {
            s->peer_idle_ms = (uint32_t)get_u16(p + 3) * 100u;
            s->peer_duty_low = (p[5] & ACKF_DUTY_LOW) != 0;
        }
        bool rv = plen >= 3 && (int16_t)get_u16(p) != I16_NONE;
        if (in_turn) {
            link_int_exchange(s->mac, true, (int32_t)((now - s_turn_poll_us) / 1000), rv,
                              rv ? (int16_t)get_u16(p) : 0, rv ? (int8_t)p[2] : 0);
        }
    } else if (h->flags & FF_ACKREQ) {
        s->peer_duty_low = false;
        if (in_turn) {
            s_turn_activity = true;
            if (s_turn_first_rx && h->flags & FF_EOT) {
                link_int_exchange(s->mac, true, (int32_t)((now - s_turn_poll_us) / 1000), false, 0, 0);
            }
        }
        rx_data(s, h, p, plen, now);
    }
    if (in_turn && (h->flags & FF_EOT)) {
        server_end_turn(now, true);
    }
}

// ---------------------------------------------------------------- client receive

static void client_reset_session(void)
{
    sess_reset(&s_sess[0]);
    s_my_slot = 0;
}

static void client_set_state(client_state_t st, int64_t now)
{
    if (st != s_cstate) {
        static const char *const n[] = { "searching", "joined", "rescue listen" };
        ESP_LOGI(TAG, "client state: %s -> %s", n[s_cstate], n[st]);
    }
    if (st == CS_SEARCH && st != s_cstate) {
        s_join_fresh = true;
    }
    s_cstate = st;
    s_state_since_us = now;
}

static void client_lost(int64_t now, const char *why)
{
    ESP_LOGW(TAG, "lost the server (%s): searching", why);
    client_reset_session();
    client_set_state(CS_SEARCH, now);
    s_join_retry_us = now;
}

// How long a searching client listens on its profile before trying the rescue channel:
// long enough to hear at least three server BEACONs even under loss.
static int64_t search_us(void)
{
    uint32_t s = 3 * link_int_beacon_s() + 5;
    return (int64_t)(s > SEARCH_S ? s : SEARCH_S) * 1000000LL;
}

static void client_heard_server(int64_t now)
{
    s_last_server_us = now;
    if (s_cstate == CS_SEARCH && now >= s_join_retry_us && s_join_due_us == 0) {
        s_join_due_us = now + 30000 + (int64_t)(esp_random() % 270) * 1000;   // spread JOINs of several clients
    }
}

static void client_join_resp(const uint8_t *p, size_t plen, int64_t now)
{
    if (plen < JOIN_RESP_LEN || memcmp(p, s_own_mac, 6) != 0 || memcmp(p + 12, s_join_nonce, 8) != 0) {
        return;
    }
    if (s_cstate == CS_JOINED) {
        return;   // duplicate answer
    }
    if (p[28] != JOIN_OK) {
        if (!s_vrefuse.at_us) {
            ESP_LOGW(TAG, "JOIN refused: server protocol v%u..v%u, this device v%u..v%u: update the older one",
                     p[27], p[26], PROTO_MIN, PROTO_VERSION);
        }
        memcpy(s_vrefuse.mac, p + 6, 6);
        s_vrefuse.cur = p[26];
        s_vrefuse.min = p[27];
        s_vrefuse.at_us = now;
        s_join_retry_us = now + 60000000LL;   // nothing changes until one side is updated
        return;
    }
    s_vrefuse.at_us = 0;
    sess_t *s = &s_sess[0];
    sess_reset(s);
    s->used = true;
    s->gen = ++s_gen_ctr;
    s->proto = p[25];
    s->slot = ADDR_SERVER;
    memcpy(s->mac, p + 6, 6);
    memcpy(s_server_mac, p + 6, 6);
    s_my_slot = p[20];
    s_server_boot = get_u16(p + 21);
    s_server_boot_known = true;
    arq_init(&s->arq, s_join_first_seq);
    arq_set_rx_base(&s->arq, get_u16(p + 23));
    reasm_init(&s->reasm);
    s_last_poll_us = now;
    s_turn_seen = false;
    s_joins++;
    client_set_state(CS_JOINED, now);
    ESP_LOGI(TAG, "joined: slot %u, server boot %04X", s_my_slot, s_server_boot);
}

// Answers a POLL: uplink frames within the grant, the last with EOT, or a bare ACK.
static void client_answer(const uint8_t *p, size_t plen, int16_t rssi, int8_t snr_q4, int64_t now)
{
    sess_t *s = &s_sess[0];
    uint8_t max_frames = plen >= 1 ? p[0] : 1;
    uint32_t max_ms = plen >= 3 ? get_u16(p + 1) : 0;
    if (max_frames > MAC_TURN_FRAMES) {
        max_frames = MAC_TURN_FRAMES;
    }
    fill_window(s, now);
    static uint8_t buf[MAC_TURN_FRAMES][FRAME_MAX_LEN];
    size_t lens[MAC_TURN_FRAMES];
    int n = 0;
    uint32_t used_ms = 0;
    arq_slot_t *a;
    while (n < max_frames && (a = arq_next_tx(&s->arq))) {
        uint32_t f_ms = air_ms((uint8_t)(FRAME_HDR_LEN + FRAME_SACK_LEN + a->len));
        if (n > 0 && used_ms + f_ms > max_ms) {
            break;
        }
        if (!frame_continues(a) && used_ms + f_ms > duty_data_left_ms()) {
            break;   // duty-cycle budget: answer with a bare ACK
        }
        used_ms += f_ms;
        lens[n] = build_data(buf[n], s, a, ADDR_SERVER, s_my_slot, false, now);
        n++;
        fill_window(s, now);
    }
    int64_t nb = now + TURNAROUND_US;
    if (n == 0) {
        uint16_t ab, bits;
        arq_sack(&s->arq, &ab, &bits);
        uint8_t f[FRAME_HDR_LEN + FRAME_SACK_LEN + ACK_LEN];
        size_t h = link_int_hdr(f, s->proto, FT_ACK, FF_SACK | FF_EOT | (3 << FF_PRIO_SHIFT), ADDR_SERVER, s_my_slot,
                                0, 0, ab, bits);
        put_u16(f + h, (uint16_t)rssi);
        f[h + 2] = (uint8_t)snr_q4;
        put_u16(f + h + 3, (uint16_t)((mac_idle_max_ms() + 99) / 100));
        f[h + 5] = duty_data_left_ms() == 0 ? ACKF_DUTY_LOW : 0;
        link_int_send(f, h + ACK_LEN, nb);
    } else {
        buf[n - 1][1] |= FF_EOT;   // flags byte of the last frame
        for (int i = 0; i < n; i++) {
            link_int_send(buf[i], lens[i], nb);
        }
    }
    s_turn_seen = false;   // the next server frame starts a new server turn
}

static void client_rx(const frame_hdr_t *h, const uint8_t *p, size_t plen, int16_t rssi, int8_t snr_q4, int64_t now)
{
    if (h->src != ADDR_SERVER) {
        return;   // other clients' uplink
    }
    client_heard_server(now);
    if (h->type == FT_JOIN_RESP) {
        client_join_resp(p, plen, now);
        return;
    }
    if (s_cstate != CS_JOINED || h->dst != s_my_slot) {
        return;
    }
    sess_t *s = &s_sess[0];
    link_int_seen(s->mac, ROLE_SERVER, h->ctr, rssi, snr_q4, now);
    if (h->flags & FF_SACK) {
        arq_apply_sack(&s->arq, h->ack_base, h->ack_bitmap);
        if (!s_turn_seen) {
            s_turn_seen = true;
            arq_turn_start(&s->arq, now);
        }
    }
    if (h->type == FT_POLL) {
        s_last_poll_us = now;
        if (plen >= POLL_LEN) {
            uint16_t boot = get_u16(p + 6);
            if (s_server_boot_known && boot != s_server_boot) {
                client_lost(now, "server restarted");
                return;
            }
            s_server_idle_ms = plen >= 10 ? (uint32_t)get_u16(p + 8) * 100u : 0;
            bool rv = (int16_t)get_u16(p + 3) != I16_NONE;
            link_int_exchange(s->mac, true, -1, rv, rv ? (int16_t)get_u16(p + 3) : 0, rv ? (int8_t)p[5] : 0);
        }
        client_answer(p, plen, rssi, snr_q4, now);
    } else if (h->flags & FF_ACKREQ) {
        rx_data(s, h, p, plen, now);
    }
}

void mac_on_rx(const frame_hdr_t *h, const uint8_t *p, size_t plen, int16_t rssi, int8_t snr_q4, int64_t now)
{
    if (s_role == ROLE_SERVER) {
        if (h->type == FT_JOIN_REQ && h->dst == ADDR_SERVER) {
            link_int_seen(p, ROLE_CLIENT, h->ctr, rssi, snr_q4, now);
            server_join_req(h, p, plen, now);
        } else {
            server_rx(h, p, plen, rssi, snr_q4, now);
        }
    } else {
        client_rx(h, p, plen, rssi, snr_q4, now);
    }
}

void mac_on_server_beacon(const uint8_t mac[6], bool has_boot, uint16_t boot_id, bool has_params,
                          const lora_params_t *params, uint8_t profile, int64_t now)
{
    if (s_role == ROLE_SERVER) {
        return;
    }
    if (has_params && s_cstate == CS_RESCUE) {
        s_rescue_found = true;
        s_rescue_found_params = *params;
        s_rescue_found_profile = profile;
        return;
    }
    if (s_cstate == CS_JOINED && has_boot && s_server_boot_known && boot_id != s_server_boot &&
        memcmp(mac, s_server_mac, 6) == 0) {
        client_lost(now, "server restarted");
    }
    client_heard_server(now);
}

uint8_t mac_beacon_ext(uint8_t *p, size_t *len, bool rescue)
{
    *len = 0;
    if (s_role != ROLE_SERVER) {
        return 0;
    }
    put_u16(p, s_boot_id);
    *len = 2;
    if (!rescue) {
        return 0x02;
    }
    lora_params_t cur;
    radio_ctl_get_applied(&cur);
    app_config_t c;
    config_get(&c);
    params_put(p + 2, &cur, c.lora_profile);
    memset(&c, 0, sizeof(c));
    *len = 2 + 11;
    return 0x02 | 0x04;
}

// ---------------------------------------------------------------- tick (link task, locked)

static void server_tick(int64_t now, mac_out_t *out)
{
    if (s_slots_dirty) {
        s_slots_dirty = false;
        out->action = MAC_ACT_SAVE_SLOTS;
        return;
    }
    for (int i = 0; i < MAC_SESSIONS; i++) {
        sess_t *s = &s_sess[i];
        if (!s->used) {
            continue;
        }
        arq_expire(&s->arq, now);
        reasm_expire(&s->reasm, now, reasm_timeout_us(s));
        if (!s->online && now - s->offline_since_us > SESSION_DROP_S * 1000000LL && !(s_turn_active && s_turn_idx == i)) {
            ESP_LOGW(TAG, "slot %u dropped (offline %d s)", s->slot, SESSION_DROP_S);
            sess_reset(s);
        }
    }
    if (s_turn_active && !s_turn_sent) {
        if (now < s_turn_poll_us || !radio_ctl_tx_idle()) {
            return;   // still sending (queue, LBT): the answer window starts after the POLL
        }
        s_turn_sent = true;
        int64_t end = radio_ctl_last_tx_end_us();
        if (end > s_turn_poll_us) {
            s_turn_poll_us = end;
        }
        s_turn_deadline_us = s_turn_poll_us + s_turn_wait_us;
        // The client answers TURNAROUND_US after our POLL; its preamble is detectable within
        // preamble + 12 symbols. Silence after that means the POLL or the answer was lost, so
        // the rest of the answer window (up to the full grant) need not be waited out.
        lora_params_t lp;
        radio_ctl_get_applied(&lp);
        uint32_t bw = lora_bw_hz(lp.bw);
        int64_t sym_us = bw ? ((int64_t)1000000 << lp.sf) / bw : 1000;
        s_turn_early_us = s_turn_poll_us + TURNAROUND_US + sym_us * (lp.preamble + 12) + EARLY_MARGIN_US;
    }
    if (s_turn_active) {
        if (now >= s_turn_deadline_us) {
            server_end_turn(now, false);
        } else if (!s_turn_heard && now >= s_turn_early_us && !radio_ctl_rx_signal()) {
            s_early_misses++;
            server_end_turn(now, false);
        } else {
            return;
        }
    }
    // profile switch time reached
    if (s_switch_pending && now >= s_switch_at_us) {
        s_switch_pending = false;
        out->action = MAC_ACT_SWITCH;
        out->params = s_switch_params;
        out->profile = s_switch_profile;
        return;
    }
    if (!link_int_antenna() || link_int_busy(now)) {
        return;
    }
    // JOIN answers first; a refusal for a client without a common protocol version
    if (s_vrefuse.pending) {
        s_vrefuse.pending = false;
        uint8_t *f = out->buf[out->n];
        size_t h = link_int_hdr(f, PROTO_MIN, FT_JOIN_RESP, 3 << FF_PRIO_SHIFT, ADDR_UNREG, ADDR_SERVER, 0, 0, 0, 0);
        memset(f + h, 0, JOIN_RESP_LEN);
        memcpy(f + h, s_vrefuse.mac, 6);
        memcpy(f + h + 6, s_own_mac, 6);
        memcpy(f + h + 12, s_vrefuse.nonce, 8);
        put_u16(f + h + 21, s_boot_id);
        f[h + 26] = PROTO_VERSION;
        f[h + 27] = PROTO_MIN;
        f[h + 28] = JOIN_REFUSED_PROTO;
        out->len[out->n++] = (uint8_t)(h + JOIN_RESP_LEN);
        return;
    }
    for (int i = 0; i < MAC_SESSIONS; i++) {
        sess_t *s = &s_sess[i];
        if (s->used && s->resp_pending) {
            s->resp_pending = false;
            uint8_t *f = out->buf[out->n];
            size_t h = link_int_hdr(f, s->proto, FT_JOIN_RESP, 3 << FF_PRIO_SHIFT, ADDR_UNREG, ADDR_SERVER, 0, 0, 0, 0);
            memcpy(f + h, s->mac, 6);
            memcpy(f + h + 6, s_own_mac, 6);
            memcpy(f + h + 12, s->join_nonce, 8);
            f[h + 20] = s->slot;
            put_u16(f + h + 21, s_boot_id);
            put_u16(f + h + 23, s->arq.next_seq);
            f[h + 25] = s->proto;
            f[h + 26] = PROTO_VERSION;
            f[h + 27] = PROTO_MIN;
            f[h + 28] = JOIN_OK;
            out->len[out->n++] = (uint8_t)(h + JOIN_RESP_LEN);
            s->next_poll_us = now + (int64_t)air_ms(FRAME_HDR_LEN + JOIN_RESP_LEN) * 1000 + 200000;
            return;
        }
    }
    // rescue BEACON on the fixed channel
    if (now >= s_next_rescue_us) {
        bool need_fast = now - s_last_change_us < RESCUE_AFTER_CHANGE_S * 1000000LL;
        for (int i = 0; i < MAC_SESSIONS; i++) {
            need_fast |= s_sess[i].used && !s_sess[i].online;
        }
        int64_t period_us = (need_fast ? RESCUE_PERIOD_FAST_S : RESCUE_PERIOD_S) * 1000000LL;
        uint32_t budget = radio_ctl_duty_budget_ms();
        if (budget != UINT32_MAX && budget > 0) {
            // rescue BEACONs (slow profile) take at most 1/10 of the airtime budget
            lora_params_t cur, rp;
            radio_ctl_get_applied(&cur);
            mac_rescue_params(&rp, cur.power_dbm);
            int64_t min_us = (int64_t)(lora_airtime_us(&rp, RESCUE_BEACON_LEN) / 1000 + 1) * 3600000LL * 10 / budget * 1000;
            if (period_us < min_us) {
                period_us = min_us;
            }
        }
        s_next_rescue_us = now + period_us;
        if (duty_data_left_ms() == 0) {
            return;   // down to the reserve: polls first
        }
        out->action = MAC_ACT_RESCUE_BEACON;
        return;
    }
    // next client to poll
    int best = -1;
    for (int i = 0; i < MAC_SESSIONS; i++) {
        sess_t *s = &s_sess[i];
        if (s->used && now >= s->next_poll_us && (best < 0 || s->next_poll_us < s_sess[best].next_poll_us)) {
            best = i;
        }
    }
    if (best < 0) {
        return;
    }
    sess_t *s = &s_sess[best];
    uint32_t poll_air = air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + POLL_LEN);
    if (radio_ctl_duty_left_ms() < poll_air) {
        s->next_poll_us = now + 1000000;   // out of airtime: not a missed poll, just wait
        s_duty_waits++;
        return;
    }
    fill_window(s, now);
    uint32_t turn_ms = 0;
    arq_slot_t *a;
    uint32_t data_left = duty_data_left_ms();
    s_turn_duty_limited = false;
    bool probe = s->probe;
    s->probe = false;
    if (probe) {
        s->probes++;
    }
    while (!probe && out->n < MAC_TURN_FRAMES && (a = arq_next_tx(&s->arq))) {
        if (!frame_continues(a) &&
            turn_ms + air_ms((uint8_t)(FRAME_HDR_LEN + FRAME_SACK_LEN + a->len)) + poll_air > data_left) {
            s_turn_duty_limited = true;
            break;
        }
        out->len[out->n] = (uint8_t)build_data(out->buf[out->n], s, a, s->slot, ADDR_SERVER, false, now);
        turn_ms += air_ms(out->len[out->n]);
        out->n++;
        fill_window(s, now);
    }
    uint16_t ab, bits;
    arq_sack(&s->arq, &ab, &bits);
    uint8_t *f = out->buf[out->n];
    size_t h = link_int_hdr(f, s->proto, FT_POLL, FF_SACK | (3 << FF_PRIO_SHIFT), s->slot, ADDR_SERVER, 0, 0, ab, bits);
    uint32_t g = grant_ms();
    f[h] = MAC_TURN_FRAMES;
    put_u16(f + h + 1, (uint16_t)g);
    put_u16(f + h + 3, s->have_rx ? (uint16_t)s->last_rssi : I16_NONE);
    f[h + 5] = s->have_rx ? (uint8_t)s->last_snr_q4 : I8_NONE;
    put_u16(f + h + 6, s_boot_id);
    put_u16(f + h + 8, (uint16_t)((sess_idle_max(s) + 99) / 100));
    out->len[out->n] = (uint8_t)(h + POLL_LEN);
    turn_ms += air_ms(out->len[out->n]);
    out->n++;
    s_turn_active = true;
    s_turn_idx = best;
    s_turn_first_rx = false;
    s_turn_sent = false;
    s_turn_heard = false;
    s_turn_activity = out->n > 1;
    s_turn_poll_us = now + (int64_t)turn_ms * 1000;   // POLL leaves after the data frames
    s_turn_wait_us = (int64_t)(g + air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + ACK_LEN) + TURN_MARGIN_MS) * 1000;
    s_turn_deadline_us = s_turn_poll_us + s_turn_wait_us;
}

static void client_tick(int64_t now, mac_out_t *out)
{
    sess_t *s = &s_sess[0];
    if (s->used) {
        arq_expire(&s->arq, now);
        reasm_expire(&s->reasm, now, reasm_timeout_us(s));
    }
    if (s_switch_pending && now >= s_switch_at_us) {
        s_switch_pending = false;
        out->action = MAC_ACT_SWITCH;
        out->params = s_switch_params;
        out->profile = s_switch_profile;
        s_last_poll_us = now;   // give the server time to poll on the new profile
        return;
    }
    uint32_t idle_max = mac_idle_max_ms();
    if (s_server_idle_ms > idle_max) {
        idle_max = s_server_idle_ms;
    }
    switch (s_cstate) {
    case CS_JOINED: {
        int64_t lost_after = (int64_t)(idle_max * 4 > 15000 ? idle_max * 4 : 15000) * 1000;
        if (now - s_last_poll_us > lost_after) {
            client_lost(now, "no POLL");
        }
        break;
    }
    case CS_SEARCH:
        if (now - s_state_since_us > search_us() && now - s_last_server_us > search_us()) {
            client_set_state(CS_RESCUE, now);
            s_rescue_found = false;
            out->action = MAC_ACT_TUNE_RESCUE;
            return;
        }
        if (s_join_due_us && now >= s_join_due_us && link_int_antenna() && !link_int_busy(now)) {
            s_join_due_us = 0;
            s_join_retry_us = now + JOIN_RETRY_MIN_MS * 1000LL + (int64_t)(esp_random() % JOIN_RETRY_SPAN_MS) * 1000;
            if (s_join_fresh) {
                // Retries of one attempt repeat nonce and first seq: the server answers them
                // without resetting a session it may already have started to use.
                esp_fill_random(s_join_nonce, sizeof(s_join_nonce));
                s_join_first_seq = (uint16_t)esp_random();
                s_join_fresh = false;
            }
            uint8_t *f = out->buf[out->n];
            size_t h = link_int_hdr(f, PROTO_MIN, FT_JOIN_REQ, 3 << FF_PRIO_SHIFT, ADDR_SERVER, ADDR_UNREG, 0, 0, 0, 0);
            memcpy(f + h, s_own_mac, 6);
            memcpy(f + h + 6, s_join_nonce, 8);
            f[h + 14] = SVC_TUNNEL | SVC_DATA;
            put_u16(f + h + 15, s_join_first_seq);
            f[h + 17] = PROTO_VERSION;
            f[h + 18] = PROTO_MIN;
            const char *name = link_int_name();
            size_t nl = strnlen(name, CFG_NAME_MAX);
            memcpy(f + h + JOIN_REQ_FIXED, name, nl);
            out->len[out->n++] = (uint8_t)(h + JOIN_REQ_FIXED + nl);
        }
        break;
    case CS_RESCUE:
        if (s_rescue_found) {
            s_rescue_found = false;
            ESP_LOGW(TAG, "rescue BEACON: profile %s %.3f MHz SF%u", lora_profile_name(s_rescue_found_profile),
                     s_rescue_found_params.freq_hz / 1e6, s_rescue_found_params.sf);
            out->action = MAC_ACT_SWITCH;
            out->params = s_rescue_found_params;
            out->profile = s_rescue_found_profile;
            client_set_state(CS_SEARCH, now);
            s_last_server_us = now;
            return;
        }
        if (now - s_state_since_us > RESCUE_LISTEN_S * 1000000LL) {
            client_set_state(CS_SEARCH, now);   // try the configured profile again
            s_last_server_us = now;
            out->action = MAC_ACT_TUNE_BACK;
            return;
        }
        break;
    }
}

void mac_tick(int64_t now, mac_out_t *out)
{
    out->n = 0;
    out->action = MAC_ACT_NONE;
    out->not_before_us = 0;
    if (s_role == ROLE_SERVER) {
        server_tick(now, out);
    } else {
        client_tick(now, out);
    }
    // bulk test progress (both roles)
    if (s_bulk.running && s_bulk_sess >= 0) {
        sess_t *s = &s_sess[s_bulk_sess];
        if (!s->used || s->gen != s_bulk_gen) {
            strlcpy(s_bulk.error, s->used ? "session replaced by a new JOIN" : "session lost", sizeof(s_bulk.error));
            s_bulk.running = false;
            s_bulk.done = true;
            return;
        }
        while (s_bulk.queued_bytes < s_bulk.bytes && s->q_n < 2) {
            static uint8_t pkt[REASM_MAX_PACKET];
            uint32_t n = s_bulk.bytes - s_bulk.queued_bytes;
            if (n > s_bulk.pkt_size) {
                n = s_bulk.pkt_size;
            }
            put_u32(pkt, s_bulk.queued_bytes);
            for (uint32_t k = 4; k < n; k++) {
                pkt[k] = (uint8_t)(k * 31);
            }
            if (!pktq_push(s, FT_TEST, 0, pkt, n)) {
                break;
            }
            s_bulk.queued_bytes += n;
        }
        bool drained = s_bulk.queued_bytes >= s_bulk.bytes && s->q_n == 0 && !s->cur.data && arq_in_flight(&s->arq) == 0;
        if (drained) {
            s_bulk.running = false;
            s_bulk.done = true;
            s_bulk.duration_ms = (uint32_t)((now - s_bulk_start_us) / 1000);
            s_bulk.retx = s->arq.tx_retx - s_bulk_retx0;
            s_bulk.given_up = s->arq.tx_given_up - s_bulk_given0;
            s_bulk.acked_bytes = s_bulk.bytes;   // given-up frames are counted separately
            s_bulk.goodput_bps = s_bulk.duration_ms ? (uint32_t)((uint64_t)s_bulk.bytes * 8000 / s_bulk.duration_ms) : 0;
            ESP_LOGI(TAG, "bulk test: %lu B in %lu ms = %lu bit/s, retx %lu, given up %lu",
                     (unsigned long)s_bulk.bytes, (unsigned long)s_bulk.duration_ms, (unsigned long)s_bulk.goodput_bps,
                     (unsigned long)s_bulk.retx, (unsigned long)s_bulk.given_up);
        }
    }
}

void mac_action_done(mac_action_t a, bool ok, int64_t now)
{
    switch (a) {
    case MAC_ACT_SWITCH:
        if (s_role == ROLE_SERVER) {
            s_last_change_us = now;
            s_next_rescue_us = now + RESCUE_PERIOD_FAST_S * 1000000LL;
            for (int i = 0; i < MAC_SESSIONS; i++) {
                if (s_sess[i].used) {
                    s_sess[i].next_poll_us = now + 300000;   // clients switch at about the same time
                    s_sess[i].idle_ms = IDLE_MIN_MS;
                }
            }
        }
        s_tuned_rescue = false;
        break;
    case MAC_ACT_TUNE_RESCUE:
        s_tuned_rescue = ok;
        break;
    case MAC_ACT_TUNE_BACK:
        s_tuned_rescue = false;
        break;
    case MAC_ACT_RESCUE_BEACON:
        if (ok) {
            s_rescue_beacons++;
        }
        break;
    case MAC_ACT_SAVE_SLOTS:
        slots_save();
        break;
    default:
        break;
    }
}

bool mac_joined(void)
{
    if (s_role == ROLE_SERVER) {
        for (int i = 0; i < MAC_SESSIONS; i++) {
            if (s_sess[i].used) {
                return true;
            }
        }
        return false;
    }
    return s_cstate == CS_JOINED;
}

bool mac_tx_allowed_unsolicited(void)
{
    return s_role == ROLE_SERVER || s_cstate != CS_RESCUE;
}

void mac_init(const uint8_t own_mac[6], uint8_t role)
{
    memcpy(s_own_mac, own_mac, 6);
    s_role = role;
    s_boot_id = (uint16_t)esp_random();
    for (int i = 0; i < MAC_SESSIONS; i++) {
        reasm_init(&s_sess[i].reasm);
    }
    if (role == ROLE_SERVER) {
        slots_load();
        s_next_rescue_us = 20 * 1000000LL;   // first rescue BEACON 20 s after start
    }
    s_cstate = CS_SEARCH;
}

void mac_set_role(uint8_t role)
{
    if (role != s_role) {
        // role changes reboot the device; this only keeps the state consistent until then
        s_role = role;
    }
}

// ---------------------------------------------------------------- thread-safe API

void mac_get_status(mac_status_t *out)
{
    memset(out, 0, sizeof(*out));
    link_int_lock();
    out->role = s_role;
    if (s_role == ROLE_SERVER) {
        out->state = "server";
    } else {
        static const char *const n[] = { "searching", "joined", "rescue listen" };
        out->state = n[s_cstate];
        out->slot = s_my_slot;
    }
    out->boot_id = s_role == ROLE_SERVER ? s_boot_id : s_server_boot;
    out->idle_max_ms = mac_idle_max_ms();
    out->switch_in_ms = s_switch_pending ? (int32_t)((s_switch_at_us - esp_timer_get_time()) / 1000) : -1;
    out->rescue_beacons = s_rescue_beacons;
    out->duty_waits = s_duty_waits;
    out->proto_cur = PROTO_VERSION;
    out->proto_min = PROTO_MIN;
    mac_proto_problem(&out->proto);
    out->join_dups = s_join_dups;
    out->early_misses = s_early_misses;
    out->joins = s_joins;
    for (int i = 0; i < MAC_SESSIONS; i++) {
        sess_t *s = &s_sess[i];
        if (!s->used) {
            continue;
        }
        mac_session_info_t *o = &out->s[out->n++];
        o->used = true;
        o->slot = s->slot;
        memcpy(o->mac, s->mac, 6);
        o->online = s_role == ROLE_SERVER ? s->online : s_cstate == CS_JOINED;
        o->missed = s->missed;
        o->turns = s->turns;
        o->missed_total = s->missed_total;
        o->stale_rx = s->stale_rx;
        o->probes = s->probes;
        o->proto = s->proto;
        o->duty_held = s->duty_held;
        o->idle_ms = s->idle_ms;
        o->queued = (uint32_t)s->q_n + (s->cur.data ? 1u : 0u);
        o->tx_new = s->arq.tx_new;
        o->tx_retx = s->arq.tx_retx;
        o->tx_given_up = s->arq.tx_given_up;
        o->rx_delivered = s->arq.rx_delivered;
        o->rx_dup = s->arq.rx_dup;
        o->rx_skipped = s->arq.rx_skipped;
        o->reasm_done = s->reasm.completed;
        o->reasm_timeouts = s->reasm.timeouts;
        o->reasm_dropped = s->reasm.dropped;
        o->test_rx_bytes = s->test_rx_bytes;
    }
    out->bulk = s_bulk;
    if (s_bulk.running) {
        out->bulk.duration_ms = (uint32_t)((esp_timer_get_time() - s_bulk_start_us) / 1000);
    }
    link_int_unlock();
}

esp_err_t mac_bulk_start(uint32_t bytes, uint32_t pkt_size, const char **why)
{
    if (bytes < 1 || bytes > 1000000) {
        *why = "bytes must be 1..1000000";
        return ESP_ERR_INVALID_ARG;
    }
    if (pkt_size < 8 || pkt_size > REASM_MAX_PACKET) {
        *why = "packet size must be 8..3600";
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = ESP_OK;
    link_int_lock();
    int target = -1;
    if (s_role == ROLE_SERVER) {
        for (int i = 0; i < MAC_SESSIONS; i++) {
            if (s_sess[i].used && s_sess[i].online) {
                target = i;
                break;
            }
        }
    } else if (s_cstate == CS_JOINED) {
        target = 0;
    }
    if (s_bulk.running) {
        *why = "a bulk test is already running";
        err = ESP_ERR_INVALID_STATE;
    } else if (target < 0) {
        *why = s_role == ROLE_SERVER ? "no client joined" : "not joined to a server";
        err = ESP_ERR_NOT_FOUND;
    } else {
        memset(&s_bulk, 0, sizeof(s_bulk));
        s_bulk.running = true;
        s_bulk.bytes = bytes;
        s_bulk.pkt_size = pkt_size;
        s_bulk_sess = target;
        s_bulk_gen = s_sess[target].gen;
        s_bulk_start_us = esp_timer_get_time();
        s_bulk_retx0 = s_sess[target].arq.tx_retx;
        s_bulk_given0 = s_sess[target].arq.tx_given_up;
        s_sess[target].test_rx_bytes = 0;
    }
    link_int_unlock();
    return err;
}

esp_err_t mac_profile_propose(const lora_params_t *p, uint8_t profile)
{
    if (s_role != ROLE_SERVER) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t d[PROP_LEN];
    params_put(d, p, profile);
    link_int_lock();
    // switch delay: a few POLL turns on the current profile, so the proposal arrives and is acked
    uint32_t turn = air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + PROP_LEN) + air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + POLL_LEN) +
                    air_ms(FRAME_HDR_LEN + FRAME_SACK_LEN + ACK_LEN) + TURN_MARGIN_MS;
    uint32_t delay = PROFILE_DELAY_MIN_MS + 3 * turn;
    put_u16(d + 11, (uint16_t)delay);
    int n = 0;
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < MAC_SESSIONS; i++) {
        sess_t *s = &s_sess[i];
        if (s->used && pktq_push(s, FT_PROFILE_PROP, 3, d, PROP_LEN)) {
            s->next_poll_us = now;
            n++;
        }
    }
    if (n > 0) {
        s_switch_params = *p;
        s_switch_profile = profile;
        s_switch_at_us = now + (int64_t)delay * 1000;
        s_switch_pending = true;
    }
    link_int_unlock();
    if (n == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGW(TAG, "profile change proposed to %d client(s): %s %.3f MHz SF%u in %lu ms", n,
             lora_profile_name(profile), p->freq_hz / 1e6, p->sf, (unsigned long)delay);
    return ESP_OK;
}
