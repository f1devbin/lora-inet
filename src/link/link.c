#include "link.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "crypto/hash.h"
#include "link/frame.h"
#include "link/link_int.h"
#include "link/mac.h"
#include "radio/radio_ctl.h"

static const char *TAG = "link";

#define LINK_TASK_PRIO      5
#define LINK_TASK_STACK     4096
#define LINK_TICK_MS        20
#define OUTSTANDING_MAX     8
#define PING_TIMEOUT_MIN_MS 300       // + 2 x airtime of the frame
#define PONG_TURNAROUND_US  3000      // let the pinger switch from TX to RX
#define ONLINE_MIN_S        15
#define NEIGH_EXPIRE_S      600
#define EWMA_ALPHA          0.2f
#define SEQ_GAP_MAX         200       // larger jumps = peer rebooted, not loss
#define TEST_GAP_MS         50        // pause between test PINGs
#define BEACON_QUIET_US     2000000   // no BEACON / keepalive for 2 s + 3 x frame airtime after a PING (PONG exchange)

// PING payload: from[6] to[6] rtt_ms(2) rssi(2) snr_q4(1) loss_pct(1) [padding]
#define PING_FIELDS_LEN     18
// PONG payload: from[6] to[6] echo_seq(2) rssi(2) snr_q4(1) [padding to the PING length]
#define PONG_FIELDS_LEN     17
// BEACON payload: mac[6] role(1) flags(1) name(0..16)
#define BEACON_FIXED_LEN    8

// Airtime caps for periodic traffic, so slow profiles are not filled with housekeeping:
// BEACON <= 1 % of airtime, keepalive PING+PONG <= 2 % per peer.
#define BEACON_AIR_PCT      1
#define KEEPALIVE_AIR_PCT   2

#define U16_NONE            0xFFFF
#define I16_NONE            0x7FFF
#define I8_NONE             0x7F
#define U8_NONE             0xFF

typedef struct {
    bool     used;
    uint8_t  mac[6];
    char     name[CFG_NAME_MAX + 1];
    uint8_t  role;
    int64_t  last_seen_us;
    int16_t  rssi;
    int8_t   snr_q4;
    float    rssi_avg;
    float    snr_avg;
    uint32_t rx_frames;
    uint32_t rx_lost;
    bool     ctr_valid;
    uint32_t last_ctr;
    uint32_t pings;
    uint32_t pongs;
    uint32_t loss_bits;      // 1 = answered, newest in bit 0
    uint8_t  loss_n;
    int32_t  rtt_ms;
    int32_t  rtt_min_ms;
    int32_t  rtt_max_ms;
    float    rtt_avg_ms;
    bool     remote_valid;
    int16_t  remote_rssi;
    int8_t   remote_snr_q4;
    int32_t  peer_rtt_ms;
    int      peer_loss_pct;
    int64_t  next_ping_us;
} neigh_t;

typedef struct {
    bool     used;
    uint16_t seq;
    uint8_t  mac[6];
    int64_t  sent_us;
    int64_t  deadline_us;
    bool     test;
    bool     survey;
} outstanding_t;

typedef struct {
    uint8_t  role;
    uint8_t  slot;
    char     name[CFG_NAME_MAX + 1];
    bool     relay;
    bool     antenna_ok;
    uint8_t  ping_s;
    uint8_t  beacon_s;
    uint16_t net_id;
} cfg_cache_t;

static SemaphoreHandle_t s_lock;
static neigh_t           s_neigh[LINK_NEIGH_MAX];
static outstanding_t     s_out[OUTSTANDING_MAX];
static link_test_t       s_test;
static int64_t           s_test_next_us;
static bool              s_test_waiting;
static link_counters_t   s_cnt;
static cfg_cache_t       s_cfg;
static uint8_t           s_ver_seen;        // last undecodable protocol version heard
static int64_t           s_ver_seen_us;
static uint8_t           s_mac[6];
static uint16_t          s_seq;
static uint32_t          s_ctr;
static const uint8_t     s_zero_mac[6];
static int64_t           s_quiet_until_us;   // no own BEACON / keepalive before this time
static uint32_t          s_beacon_eff_s;     // effective intervals after the airtime caps
static uint32_t          s_ping_eff_s;
static link_survey_hooks_t s_hooks;
static uint32_t          s_test_drops_start;
static uint8_t           s_sim_drop_pct;    // test only: drop received frames (not saved)

// ---------------------------------------------------------------- helpers

static int64_t now_us(void)
{
    return esp_timer_get_time();
}

static uint32_t online_window_s(void)
{
    uint32_t w = ONLINE_MIN_S;
    if (s_ping_eff_s && 3u * s_ping_eff_s > w) {
        w = 3u * s_ping_eff_s;
    }
    if (s_beacon_eff_s && 3u * s_beacon_eff_s > w) {
        w = 3u * s_beacon_eff_s;
    }
    return w;
}

static bool is_online(const neigh_t *n, int64_t now)
{
    return n->used && (now - n->last_seen_us) < (int64_t)online_window_s() * 1000000;
}

// Effective interval: configured value, raised so that the frames use at most pct % airtime.
static uint32_t capped_interval_s(uint32_t cfg_s, uint32_t airtime_us, uint32_t pct)
{
    if (cfg_s == 0) {
        return 0;
    }
    uint32_t min_s = (uint32_t)(((uint64_t)airtime_us * 100u / pct + 999999u) / 1000000u);
    return cfg_s > min_s ? cfg_s : min_s;
}

static void update_intervals(void)
{
    size_t beacon_len = FRAME_HDR_LEN + BEACON_FIXED_LEN + strnlen(s_cfg.name, CFG_NAME_MAX) + FRAME_HOPTAG_LEN;
    uint32_t b = capped_interval_s(s_cfg.beacon_s, radio_ctl_airtime_us((uint8_t)beacon_len), BEACON_AIR_PCT);
    uint32_t k = (mac_idle_max_ms() + 999) / 1000;   // stage 3: max idle POLL interval
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (b != s_beacon_eff_s || k != s_ping_eff_s) {
        ESP_LOGI(TAG, "intervals: BEACON %lu s (set %u), idle POLL up to %lu s",
                 (unsigned long)b, s_cfg.beacon_s, (unsigned long)k);
    }
    s_beacon_eff_s = b;
    s_ping_eff_s = k;
    xSemaphoreGive(s_lock);
}

// Public 16-bit id of the network key: a cheap "our network?" filter before the hop tag
// check. Not secret (an HMAC output does not reveal the key). 0 while no key is set.
static uint16_t net_id_of(const app_config_t *c)
{
    if (!c->net_key_set) {
        return 0;
    }
    static const char label[] = "lora-inet net-id v2";
    uint8_t d[CRYPTO_SHA256_LEN];
    uint16_t id = 0;
    if (crypto_hmac_sha256(c->net_key, sizeof(c->net_key), (const uint8_t *)label, sizeof(label) - 1, d) == ESP_OK) {
        id = (uint16_t)((d[0] << 8) | d[1]);
    }
    memset(d, 0, sizeof(d));
    return id;
}

static void load_cfg(void)
{
    app_config_t c;
    config_get(&c);
    uint16_t nid = net_id_of(&c);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg.role = c.role;
    s_cfg.slot = c.slot;
    strlcpy(s_cfg.name, c.name, sizeof(s_cfg.name));
    s_cfg.relay = c.relay_enabled;
    s_cfg.antenna_ok = c.antenna_ok;
    s_cfg.ping_s = c.ping_interval_s;
    s_cfg.beacon_s = c.beacon_interval_s;
    s_cfg.net_id = nid;
    xSemaphoreGive(s_lock);
    memset(&c, 0, sizeof(c));
}

static uint8_t own_addr(void)
{
    if (s_cfg.role == ROLE_SERVER) {
        return ADDR_SERVER;
    }
    return s_cfg.slot ? s_cfg.slot : ADDR_UNREG;
}

// Builds the header for a new frame. Caller holds s_lock.
static size_t build_hdr(uint8_t *buf, uint8_t type, uint8_t prio)
{
    frame_hdr_t h = {
        .flags = (uint8_t)(prio << FF_PRIO_SHIFT),
        .dst = ADDR_BCAST,
        .src = own_addr(),
        .type = type,
        .version = PROTO_MIN,   // neighbour frames: understood by every version in range
        .net_id = s_cfg.net_id,
        .seq = s_seq++,
        .frag = 0x00,
        .ctr = s_ctr++,
        .hop_limit = 0,
        .hops = 0,
    };
    h.last_hop = h.src;
    return frame_encode_hdr(&h, buf);
}

static neigh_t *find_neigh(const uint8_t mac[6])
{
    for (int i = 0; i < LINK_NEIGH_MAX; i++) {
        if (s_neigh[i].used && memcmp(s_neigh[i].mac, mac, 6) == 0) {
            return &s_neigh[i];
        }
    }
    return NULL;
}

static neigh_t *get_neigh(const uint8_t mac[6], int64_t now)
{
    neigh_t *n = find_neigh(mac);
    if (n) {
        return n;
    }
    int victim = 0;
    for (int i = 0; i < LINK_NEIGH_MAX; i++) {
        if (!s_neigh[i].used) {
            victim = i;
            break;
        }
        if (s_neigh[i].last_seen_us < s_neigh[victim].last_seen_us) {
            victim = i;
        }
    }
    n = &s_neigh[victim];
    memset(n, 0, sizeof(*n));
    n->used = true;
    memcpy(n->mac, mac, 6);
    snprintf(n->name, sizeof(n->name), "%02X%02X", mac[4], mac[5]);
    n->rtt_ms = n->rtt_min_ms = n->rtt_max_ms = -1;
    n->peer_rtt_ms = -1;
    n->peer_loss_pct = -1;
    n->next_ping_us = now + 1000000;   // first keepalive PING one second after discovery
    ESP_LOGI(TAG, "new neighbour %02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return n;
}

// Frame loss from gaps in the sender's ctr (every transmission increments it).
static void neigh_count_rx(neigh_t *n, uint32_t ctr)
{
    n->rx_frames++;
    if (n->ctr_valid) {
        uint32_t d = ctr - n->last_ctr;
        if (d >= 2 && d <= SEQ_GAP_MAX) {
            n->rx_lost += d - 1u;
        }
    }
    n->ctr_valid = true;
    n->last_ctr = ctr;
}

static void neigh_rx_signal(neigh_t *n, int16_t rssi, int8_t snr_q4, int64_t now)
{
    n->last_seen_us = now;
    n->rssi = rssi;
    n->snr_q4 = snr_q4;
    if (n->rx_frames == 0) {
        n->rssi_avg = rssi;
        n->snr_avg = snr_q4 / 4.0f;
    } else {
        n->rssi_avg += EWMA_ALPHA * (rssi - n->rssi_avg);
        n->snr_avg += EWMA_ALPHA * (snr_q4 / 4.0f - n->snr_avg);
    }
}

static int loss_pct(const neigh_t *n)
{
    if (n->loss_n == 0) {
        return -1;
    }
    uint32_t mask = n->loss_n >= 32 ? 0xFFFFFFFFu : ((1u << n->loss_n) - 1);
    int ok = __builtin_popcount(n->loss_bits & mask);
    return (int)((n->loss_n - ok) * 100 / n->loss_n);
}

static void loss_push(neigh_t *n, bool answered)
{
    n->loss_bits = (n->loss_bits << 1) | (answered ? 1u : 0u);
    if (n->loss_n < 32) {
        n->loss_n++;
    }
}

static void to_public(const neigh_t *n, link_neigh_t *o, int64_t now)
{
    memset(o, 0, sizeof(*o));
    memcpy(o->mac, n->mac, 6);
    strlcpy(o->name, n->name, sizeof(o->name));
    o->role = n->role;
    o->online = is_online(n, now);
    o->age_s = (uint32_t)((now - n->last_seen_us) / 1000000);
    o->rssi = n->rssi;
    o->snr = n->snr_q4 / 4.0f;
    o->rssi_avg = n->rssi_avg;
    o->snr_avg = n->snr_avg;
    o->rx_frames = n->rx_frames;
    o->rx_lost = n->rx_lost;
    o->pings = n->pings;
    o->pongs = n->pongs;
    o->loss_pct = loss_pct(n);
    o->rtt_ms = n->rtt_ms;
    o->rtt_min_ms = n->rtt_min_ms;
    o->rtt_max_ms = n->rtt_max_ms;
    o->rtt_avg_ms = n->rtt_avg_ms;
    o->remote_valid = n->remote_valid;
    o->remote_rssi = n->remote_rssi;
    o->remote_snr = n->remote_snr_q4 / 4.0f;
    o->peer_rtt_ms = n->peer_rtt_ms;
    o->peer_loss_pct = n->peer_loss_pct;
}

// Peer for this role. Caller holds s_lock.
static neigh_t *peer_locked(int64_t now)
{
    neigh_t *best = NULL;
    uint8_t want = s_cfg.role == ROLE_SERVER ? ROLE_CLIENT : ROLE_SERVER;
    for (int i = 0; i < LINK_NEIGH_MAX; i++) {
        neigh_t *n = &s_neigh[i];
        if (is_online(n, now) && n->role == want && (!best || n->last_seen_us > best->last_seen_us)) {
            best = n;
        }
    }
    return best;
}

// ---------------------------------------------------------------- transmit

static void send_frame(const uint8_t *buf, size_t len, int64_t not_before)
{
    if (len > FRAME_BODY_MAX) {
        ESP_LOGW(TAG, "frame too long (%u B)", (unsigned)len);
        return;
    }
    uint8_t f[FRAME_MAX_LEN];
    memcpy(f, buf, len);
    memset(f + len, 0, FRAME_HOPTAG_LEN);   // hop tag: computed from the network key in stage 4
    esp_err_t err = radio_ctl_send(f, (uint8_t)(len + FRAME_HOPTAG_LEN), not_before);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "send failed: %s", esp_err_to_name(err));
    }
}

static void send_beacon(bool rescue)
{
    uint8_t buf[FRAME_HDR_LEN + BEACON_FIXED_LEN + 16 + CFG_NAME_MAX];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = build_hdr(buf, FT_BEACON, 2);
    memcpy(&buf[n], s_mac, 6);
    buf[n + 6] = s_cfg.role;
    size_t ext = 0;
    uint8_t ef = mac_beacon_ext(&buf[n + BEACON_FIXED_LEN], &ext, rescue);
    buf[n + 7] = (uint8_t)((s_cfg.relay ? 0x01 : 0x00) | ef);
    size_t name_len = strnlen(s_cfg.name, CFG_NAME_MAX);
    memcpy(&buf[n + BEACON_FIXED_LEN + ext], s_cfg.name, name_len);
    n += BEACON_FIXED_LEN + ext + name_len;
    s_cnt.beacons_tx++;
    xSemaphoreGive(s_lock);
    send_frame(buf, n, 0);
}

// Sends a PING to neighbour n (caller holds s_lock; the frame goes out after unlocking).
static size_t build_ping(uint8_t *buf, neigh_t *n, uint16_t frame_len, bool test, bool survey, int64_t now)
{
    if (frame_len < LINK_PING_MIN_FRAME) {
        frame_len = LINK_PING_MIN_FRAME;
    }
    if (frame_len > LINK_PING_MAX_FRAME) {
        frame_len = LINK_PING_MAX_FRAME;
    }
    uint16_t seq = s_seq;
    size_t h = build_hdr(buf, FT_PING, 2);
    uint8_t *p = &buf[h];
    memcpy(p, s_mac, 6);
    memcpy(p + 6, n->mac, 6);
    put_u16(p + 12, n->rtt_ms >= 0 && n->rtt_ms < 0xFFFF ? (uint16_t)n->rtt_ms : U16_NONE);
    put_u16(p + 14, n->rx_frames ? (uint16_t)n->rssi : (uint16_t)I16_NONE);   // how WE hear it
    p[16] = n->rx_frames ? (uint8_t)n->snr_q4 : I8_NONE;
    int lp = loss_pct(n);
    p[17] = lp < 0 ? U8_NONE : (uint8_t)lp;
    size_t body = frame_len - FRAME_HOPTAG_LEN;   // on-air size includes the hop tag
    for (size_t i = h + PING_FIELDS_LEN; i < body; i++) {
        buf[i] = (uint8_t)i;   // deterministic padding
    }

    uint32_t air = radio_ctl_airtime_us((uint8_t)frame_len);
    int slot = -1;
    for (int i = 0; i < OUTSTANDING_MAX; i++) {
        if (!s_out[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {   // all busy: reuse the oldest
        slot = 0;
        for (int i = 1; i < OUTSTANDING_MAX; i++) {
            if (s_out[i].sent_us < s_out[slot].sent_us) {
                slot = i;
            }
        }
    }
    s_out[slot] = (outstanding_t){
        .used = true, .seq = seq, .sent_us = now, .test = test, .survey = survey,
        .deadline_us = now + 2LL * air + PING_TIMEOUT_MIN_MS * 1000LL,
    };
    memcpy(s_out[slot].mac, n->mac, 6);
    n->pings++;
    s_cnt.pings_tx++;
    return body;
}

// ---------------------------------------------------------------- receive (radio task context)

static void on_ping(const frame_hdr_t *h, const uint8_t *p, size_t plen, size_t frame_len,
                    neigh_t *n, int16_t rssi, int8_t snr_q4)
{
    if (plen < PING_FIELDS_LEN) {
        s_cnt.rx_short++;
        return;
    }
    const uint8_t *to = p + 6;
    if (memcmp(to, s_mac, 6) != 0 && memcmp(to, s_zero_mac, 6) != 0) {
        return;   // PING for another device
    }
    // The pinger sends its next PING right after our PONG: keep quiet for a few exchanges.
    s_quiet_until_us = now_us() + BEACON_QUIET_US + 3LL * radio_ctl_airtime_us((uint8_t)frame_len);
    // What the pinger knows about us.
    uint16_t rtt = get_u16(p + 12);
    int16_t r_rssi = (int16_t)get_u16(p + 14);
    int8_t r_snr = (int8_t)p[16];
    n->peer_rtt_ms = rtt == U16_NONE ? -1 : rtt;
    n->peer_loss_pct = p[17] == U8_NONE ? -1 : p[17];
    if (r_rssi != I16_NONE && r_snr != I8_NONE) {
        n->remote_valid = true;
        n->remote_rssi = r_rssi;
        n->remote_snr_q4 = r_snr;
    }
    if (s_hooks.ping_rx) {
        s_hooks.ping_rx(n->mac, rssi, snr_q4, r_rssi, r_snr);
    }

    uint8_t buf[FRAME_MAX_LEN];
    size_t hl = build_hdr(buf, FT_PONG, 2);
    uint8_t *q = &buf[hl];
    memcpy(q, s_mac, 6);
    memcpy(q + 6, n->mac, 6);
    put_u16(q + 12, h->seq);
    put_u16(q + 14, (uint16_t)rssi);
    q[16] = (uint8_t)snr_q4;
    size_t len = hl + PONG_FIELDS_LEN;
    size_t body = frame_len > FRAME_HOPTAG_LEN ? frame_len - FRAME_HOPTAG_LEN : 0;
    if (body > len) {   // same size as the PING: both directions carry the test load
        for (size_t i = len; i < body; i++) {
            buf[i] = (uint8_t)i;
        }
        len = body;
    }
    s_cnt.pongs_tx++;
    // radio_ctl_send only queues the frame (lock order link -> radio is kept everywhere).
    send_frame(buf, len, now_us() + PONG_TURNAROUND_US);
}

static void on_pong(const frame_hdr_t *h, const uint8_t *p, size_t plen, neigh_t *n,
                    int16_t rssi, int8_t snr_q4, int64_t now)
{
    if (plen < PONG_FIELDS_LEN) {
        s_cnt.rx_short++;
        return;
    }
    if (memcmp(p + 6, s_mac, 6) != 0) {
        return;   // answer to someone else
    }
    uint16_t echo = get_u16(p + 12);
    outstanding_t *o = NULL;
    for (int i = 0; i < OUTSTANDING_MAX; i++) {
        if (s_out[i].used && s_out[i].seq == echo &&
            (memcmp(s_out[i].mac, n->mac, 6) == 0 || memcmp(s_out[i].mac, s_zero_mac, 6) == 0)) {
            o = &s_out[i];
            break;
        }
    }
    if (!o) {
        return;   // late (already counted as lost) or duplicate
    }
    int32_t rtt = (int32_t)((now - o->sent_us) / 1000);
    o->used = false;
    s_cnt.pongs_rx++;
    n->pongs++;
    n->rtt_ms = rtt;
    n->rtt_min_ms = (n->rtt_min_ms < 0 || rtt < n->rtt_min_ms) ? rtt : n->rtt_min_ms;
    n->rtt_max_ms = rtt > n->rtt_max_ms ? rtt : n->rtt_max_ms;
    n->rtt_avg_ms = n->pongs == 1 ? rtt : n->rtt_avg_ms + EWMA_ALPHA * (rtt - n->rtt_avg_ms);
    n->remote_valid = true;
    n->remote_rssi = (int16_t)get_u16(p + 14);
    n->remote_snr_q4 = (int8_t)p[16];
    loss_push(n, true);
    if (o->survey && s_hooks.pong) {
        s_hooks.pong(n->mac, rssi, snr_q4, n->remote_rssi, n->remote_snr_q4, (uint32_t)rtt);
    }

    if (o->test && s_test.running) {
        uint16_t k = s_test.received++;
        s_test.rtt_min_ms = (s_test.rtt_min_ms < 0 || rtt < s_test.rtt_min_ms) ? rtt : s_test.rtt_min_ms;
        s_test.rtt_max_ms = rtt > s_test.rtt_max_ms ? rtt : s_test.rtt_max_ms;
        s_test.rtt_avg_ms += (rtt - s_test.rtt_avg_ms) / (k + 1);
        s_test.rssi_avg += (rssi - s_test.rssi_avg) / (k + 1);
        s_test.snr_avg += (snr_q4 / 4.0f - s_test.snr_avg) / (k + 1);
        s_test.remote_rssi_avg += (n->remote_rssi - s_test.remote_rssi_avg) / (k + 1);
        s_test.remote_snr_avg += (n->remote_snr_q4 / 4.0f - s_test.remote_snr_avg) / (k + 1);
        s_test_waiting = false;
        s_test_next_us = now + TEST_GAP_MS * 1000LL;
    }
}

static void on_rx(const uint8_t *data, uint8_t len, int16_t rssi, int8_t snr_q4)
{
    if (s_sim_drop_pct && esp_random() % 100 < s_sim_drop_pct) {
        s_cnt.rx_sim_dropped++;
        return;
    }
    frame_hdr_t h;
    int hl = frame_decode_hdr(data, len, &h);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (hl < 0) {
        if (hl == FRAME_ERR_MAGIC) {
            s_cnt.rx_foreign++;
        } else if (hl == FRAME_ERR_VERSION) {
            s_cnt.rx_version++;
            s_ver_seen = (uint8_t)frame_peek_version(data, len);
            s_ver_seen_us = now_us();
        } else {
            s_cnt.rx_short++;
        }
        xSemaphoreGive(s_lock);
        return;
    }
    const size_t tl = frame_trailer_len(h.flags);
    if ((size_t)len < (size_t)hl + tl) {
        s_cnt.rx_short++;
        xSemaphoreGive(s_lock);
        return;
    }
    if (h.net_id != s_cfg.net_id) {
        s_cnt.rx_other_net++;   // our protocol, another network (or a key mismatch)
        xSemaphoreGive(s_lock);
        return;
    }
    const uint8_t *p = data + hl;
    const size_t plen = len - (size_t)hl - tl;
    if (h.type != FT_BEACON && h.type != FT_PING && h.type != FT_PONG) {
        if (h.type == FT_POLL || h.type == FT_ACK || h.type == FT_JOIN_REQ || h.type == FT_JOIN_RESP ||
            (h.flags & FF_ACKREQ)) {
            mac_on_rx(&h, p, plen, rssi, snr_q4, now_us());
        } else {
            s_cnt.rx_unhandled++;
        }
        xSemaphoreGive(s_lock);
        return;
    }
    if (plen < 6) {
        s_cnt.rx_short++;
        xSemaphoreGive(s_lock);
        return;
    }
    if (memcmp(p, s_mac, 6) == 0) {
        s_cnt.rx_own++;
        xSemaphoreGive(s_lock);
        return;
    }

    const int64_t now = now_us();
    neigh_t *n = get_neigh(p, now);
    neigh_rx_signal(n, rssi, snr_q4, now);
    neigh_count_rx(n, h.ctr);
    if (h.type != FT_BEACON) {   // role from the source address until a BEACON tells more
        n->role = h.src == ADDR_SERVER ? ROLE_SERVER : (n->role == ROLE_RELAY ? ROLE_RELAY : ROLE_CLIENT);
    }

    switch (h.type) {
    case FT_BEACON:
        if (plen >= BEACON_FIXED_LEN) {
            n->role = p[6];
            // extension (stage 3): flags bit1 = boot id (2), bit2 = profile (11, rescue BEACON)
            size_t off = BEACON_FIXED_LEN;
            uint8_t bf = p[7];
            bool has_boot = (bf & 0x02) && plen >= off + 2;
            uint16_t boot = has_boot ? get_u16(p + off) : 0;
            off += has_boot ? 2 : 0;
            bool has_params = (bf & 0x04) && plen >= off + 11;
            lora_params_t lp;
            uint8_t prof = 0;
            if (has_params) {
                lora_params_t cur;
                radio_ctl_get_applied(&cur);
                lp = cur;
                prof = p[off];
                lp.freq_hz = ((uint32_t)p[off + 1] << 24) | ((uint32_t)p[off + 2] << 16) |
                             ((uint32_t)p[off + 3] << 8) | p[off + 4];
                lp.sf = p[off + 5];
                lp.bw = p[off + 6];
                lp.cr = p[off + 7];
                lp.preamble = get_u16(p + off + 8);
                lp.sync_word = p[off + 10];
                has_params = lora_params_validate(&lp) == NULL && prof < LORA_PROFILE_COUNT;
                off += 11;
            }
            if (n->role == ROLE_SERVER) {
                mac_on_server_beacon(p, has_boot, boot, has_params, &lp, prof, now);
            }
            size_t nl = plen > off ? plen - off : 0;
            if (nl > CFG_NAME_MAX) {
                nl = CFG_NAME_MAX;
            }
            if (nl) {
                memcpy(n->name, p + off, nl);
                n->name[nl] = '\0';
                for (size_t i = 0; i < nl; i++) {   // never trust names from the air
                    if (n->name[i] < 0x20 || n->name[i] > 0x7E) {
                        n->name[i] = '?';
                    }
                }
            }
        } else {
            s_cnt.rx_short++;
        }
        break;
    case FT_PING:
        on_ping(&h, p, plen, len, n, rssi, snr_q4);
        break;
    case FT_PONG:
        on_pong(&h, p, plen, n, rssi, snr_q4, now);
        break;
    }
    xSemaphoreGive(s_lock);
}

// ---------------------------------------------------------------- link task

static void expire_outstanding(int64_t now)
{
    for (int i = 0; i < OUTSTANDING_MAX; i++) {
        outstanding_t *o = &s_out[i];
        if (!o->used || now < o->deadline_us) {
            continue;
        }
        o->used = false;
        s_cnt.pings_lost++;
        ESP_LOGW(TAG, "PING seq %u to %02X%02X: no PONG%s", o->seq, o->mac[4], o->mac[5],
                 o->test ? " (link test)" : " (keepalive)");
        neigh_t *n = find_neigh(o->mac);
        if (n) {
            loss_push(n, false);
        }
        if (o->survey && s_hooks.lost) {
            s_hooks.lost(o->mac);
        }
        if (o->test && s_test.running) {
            s_test_waiting = false;
            s_test_next_us = now + TEST_GAP_MS * 1000LL;
        }
    }
}

static uint32_t radio_drops(void)
{
    radio_status_t r;
    radio_ctl_get_status(&r);
    return r.stats.tx_drop_duty + r.stats.tx_drop_queue + r.stats.tx_drop_antenna;
}

static void finish_test(int64_t now, int64_t started_us)
{
    uint32_t d = radio_drops() - s_test_drops_start;
    s_test.tx_dropped = d > 0xFFFF ? 0xFFFF : (uint16_t)d;
    if (s_test.tx_dropped && !s_test.error[0]) {
        snprintf(s_test.error, sizeof(s_test.error), "%u PING(s) not sent (duty limit)",
                 s_test.tx_dropped);
    }
    s_test.running = false;
    s_test.done = true;
    s_test.duration_ms = (uint32_t)((now - started_us) / 1000);
    ESP_LOGI(TAG, "link test: %u/%u answered, RTT avg %.0f ms (min %ld, max %ld), RSSI %.0f/%.0f dBm, SNR %.1f/%.1f dB",
             s_test.received, s_test.sent, s_test.rtt_avg_ms, (long)s_test.rtt_min_ms, (long)s_test.rtt_max_ms,
             s_test.rssi_avg, s_test.remote_rssi_avg, s_test.snr_avg, s_test.remote_snr_avg);
}

// MAC actions that need the radio task: executed without the link lock (the radio task takes
// the link lock in its receive callback, so waiting for it while holding the lock would deadlock).
static void run_action(const mac_out_t *mo, int64_t now)
{
    bool ok = true;
    switch (mo->action) {
    case MAC_ACT_SWITCH: {
        app_config_t c;
        config_get(&c);
        c.lora.freq_hz = mo->params.freq_hz;
        c.lora.sf = mo->params.sf;
        c.lora.bw = mo->params.bw;
        c.lora.cr = mo->params.cr;
        c.lora.preamble = mo->params.preamble;
        c.lora.sync_word = mo->params.sync_word;
        c.lora_profile = mo->profile;
        ok = config_update(&c) == ESP_OK && radio_ctl_apply(&c) == ESP_OK;
        memset(&c, 0, sizeof(c));
        ESP_LOGW(TAG, "profile switched to %s %.3f MHz SF%u%s", lora_profile_name(mo->profile),
                 mo->params.freq_hz / 1e6, mo->params.sf, ok ? "" : " (FAILED)");
        break;
    }
    case MAC_ACT_TUNE_RESCUE: {
        lora_params_t cur, rp;
        radio_ctl_get_applied(&cur);
        mac_rescue_params(&rp, cur.power_dbm);
        ok = radio_ctl_tune(&rp) == ESP_OK;
        ESP_LOGW(TAG, "listening on the rescue channel (%.3f MHz SF%u)", rp.freq_hz / 1e6, rp.sf);
        break;
    }
    case MAC_ACT_TUNE_BACK:
        ok = radio_ctl_tune(NULL) == ESP_OK;
        break;
    case MAC_ACT_RESCUE_BEACON: {
        lora_params_t cur, rp;
        radio_ctl_get_applied(&cur);
        mac_rescue_params(&rp, cur.power_dbm);
        bool same = cur.freq_hz == rp.freq_hz && cur.sf == rp.sf && cur.bw == rp.bw && cur.cr == rp.cr &&
                    cur.sync_word == rp.sync_word && cur.preamble == rp.preamble;
        if (!same) {
            ok = radio_ctl_tune(&rp) == ESP_OK;
        }
        if (ok) {
            send_beacon(true);
            ok = radio_ctl_wait_idle(radio_ctl_airtime_us(64) / 1000 + 500);
        }
        if (!same) {
            radio_ctl_tune(NULL);
        }
        break;
    }
    default:
        break;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    mac_action_done(mo->action, ok, now);
    xSemaphoreGive(s_lock);
}

static void link_task(void *arg)
{
    int64_t next_beacon = now_us() + 2000000 + (esp_random() % 3000) * 1000LL;
    int64_t next_cfg = 0;
    int64_t test_started = 0;
    uint8_t buf[FRAME_MAX_LEN];

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(LINK_TICK_MS));
        int64_t now = now_us();
        if (now >= next_cfg) {
            load_cfg();
            update_intervals();
            next_cfg = now + 1000000;
        }
        size_t out_len = 0;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        expire_outstanding(now);
        for (int i = 0; i < LINK_NEIGH_MAX; i++) {
            if (s_neigh[i].used && now - s_neigh[i].last_seen_us > NEIGH_EXPIRE_S * 1000000LL) {
                s_neigh[i].used = false;
            }
        }

        if (s_test.running) {
            if (test_started == 0) {
                test_started = now;
                s_test_drops_start = radio_drops();
            }
            neigh_t *n = find_neigh(s_test.mac);
            if (!n) {
                strlcpy(s_test.error, "peer disappeared", sizeof(s_test.error));
                finish_test(now, test_started);
                test_started = 0;
            } else if (!s_test_waiting && s_test.sent >= s_test.count) {
                finish_test(now, test_started);
                test_started = 0;
            } else if (!s_test_waiting && now >= s_test_next_us) {
                out_len = build_ping(buf, n, s_test.frame_len, true, false, now);
                s_test.sent++;
                s_test_waiting = true;
            }
        }
        // stage 3: polling / JOIN / transport (the SERVER keepalive PING is replaced by POLL)
        static mac_out_t mo;
        mac_tick(now, &mo);
        // a joined CLIENT is known to the server; while on the rescue channel it never transmits
        bool client_quiet = s_cfg.role != ROLE_SERVER && (mac_joined() || !mac_tx_allowed_unsolicited());
        bool beacon_due = s_beacon_eff_s && s_cfg.antenna_ok && now >= next_beacon && !s_test.running && !client_quiet;
        if (beacon_due && now < s_quiet_until_us) {
            beacon_due = false;   // a PING exchange is in progress: try again shortly
            next_beacon = now + 500000;
        }
        if (beacon_due) {
            // +-20 % jitter so devices do not stay in step
            int64_t iv = s_beacon_eff_s * 1000000LL;
            next_beacon = now + iv * 8 / 10 + (int64_t)(esp_random() % (uint32_t)(iv * 4 / 10 / 1000 + 1)) * 1000;
        }
        xSemaphoreGive(s_lock);

        if (out_len) {
            send_frame(buf, out_len, 0);
        }
        for (int i = 0; i < mo.n; i++) {
            send_frame(mo.buf[i], mo.len[i], mo.not_before_us);
        }
        if (mo.action != MAC_ACT_NONE) {
            run_action(&mo, now);
        }
        if (beacon_due) {
            send_beacon(false);
        }
    }
}

// ---------------------------------------------------------------- API

void link_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    config_mac(s_mac);
    s_seq = (uint16_t)esp_random();
    s_ctr = 0;
    s_test.rtt_min_ms = s_test.rtt_max_ms = -1;
    load_cfg();
    mac_init(s_mac, s_cfg.role);
    radio_ctl_set_rx_cb(on_rx);
    xTaskCreatePinnedToCore(link_task, "link", LINK_TASK_STACK, NULL, LINK_TASK_PRIO, NULL, 1);
}

int link_neighbours(link_neigh_t *out, int max)
{
    int64_t now = now_us();
    int count = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    // newest first: selection by last_seen
    bool taken[LINK_NEIGH_MAX] = { 0 };
    while (count < max) {
        int best = -1;
        for (int i = 0; i < LINK_NEIGH_MAX; i++) {
            if (s_neigh[i].used && !taken[i] && (best < 0 || s_neigh[i].last_seen_us > s_neigh[best].last_seen_us)) {
                best = i;
            }
        }
        if (best < 0) {
            break;
        }
        taken[best] = true;
        to_public(&s_neigh[best], &out[count++], now);
    }
    xSemaphoreGive(s_lock);
    return count;
}

bool link_peer(link_neigh_t *out)
{
    int64_t now = now_us();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    neigh_t *n = peer_locked(now);
    if (n) {
        to_public(n, out, now);
    }
    xSemaphoreGive(s_lock);
    return n != NULL;
}

esp_err_t link_test_start(uint16_t count, uint16_t frame_len, const char **why)
{
    if (count < 1 || count > LINK_TEST_MAX_COUNT) {
        *why = "count must be 1..500";
        return ESP_ERR_INVALID_ARG;
    }
    if (frame_len < LINK_PING_MIN_FRAME || frame_len > LINK_PING_MAX_FRAME) {
        *why = "frame size must be " STR_PING_MIN "..255 bytes";
        return ESP_ERR_INVALID_ARG;
    }
    int64_t now = now_us();
    esp_err_t err = ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    neigh_t *n = peer_locked(now);
    if (!s_cfg.antenna_ok) {
        *why = "TX disabled: antenna not confirmed";
        err = ESP_ERR_INVALID_STATE;
    } else if (s_test.running) {
        *why = "a link test is already running";
        err = ESP_ERR_INVALID_STATE;
    } else if (!n) {
        *why = "no peer heard yet (wait for its BEACON)";
        err = ESP_ERR_NOT_FOUND;
    } else {
        memset(&s_test, 0, sizeof(s_test));
        s_test.running = true;
        memcpy(s_test.mac, n->mac, 6);
        s_test.count = count;
        s_test.frame_len = frame_len;
        s_test.rtt_min_ms = s_test.rtt_max_ms = -1;
        s_test_waiting = false;
        s_test_next_us = now;
    }
    xSemaphoreGive(s_lock);
    if (err == ESP_OK) {
        // two directions: PING and PONG of the same size
        uint32_t air = radio_ctl_airtime_us((uint8_t)frame_len);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_test.airtime_ms = 2 * air / 1000;
        xSemaphoreGive(s_lock);
    }
    return err;
}

esp_err_t link_survey_ping(bool *to_peer)
{
    int64_t now = now_us();
    uint8_t buf[FRAME_MAX_LEN];
    size_t len = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_cfg.antenna_ok) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_test.running || !mac_tx_allowed_unsolicited()) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    neigh_t *n = peer_locked(now);
    neigh_t anyone;
    if (!n) {   // peer not heard recently: ask anyone (the server answers)
        memset(&anyone, 0, sizeof(anyone));
        anyone.rtt_ms = -1;
        n = &anyone;
    }
    *to_peer = n != &anyone;
    len = build_ping(buf, n, LINK_PING_MIN_FRAME, false, true, now);
    xSemaphoreGive(s_lock);
    send_frame(buf, len, 0);
    return ESP_OK;
}

void link_set_survey_hooks(const link_survey_hooks_t *h)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_hooks = *h;
    xSemaphoreGive(s_lock);
}

void link_test_get(link_test_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_test;
    xSemaphoreGive(s_lock);
}

void link_get_counters(link_counters_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cnt;
    out->beacon_eff_s = s_beacon_eff_s;
    out->ping_eff_s = s_ping_eff_s;
    xSemaphoreGive(s_lock);
}

const char *link_state(void)
{
    int64_t now = now_us();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool antenna = s_cfg.antenna_ok;
    neigh_t *p = peer_locked(now);
    bool any = false;
    for (int i = 0; i < LINK_NEIGH_MAX; i++) {
        any |= s_neigh[i].used;
    }
    xSemaphoreGive(s_lock);
    if (p) {
        return antenna ? "up" : "rx only (TX off: antenna not confirmed)";
    }
    if (!antenna) {
        return "TX off: antenna not confirmed";
    }
    return any ? "down" : "no peer";
}

// ---------------------------------------------------------------- internal interface (mac.c)

void link_int_lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

void link_int_unlock(void)
{
    xSemaphoreGive(s_lock);
}

size_t link_int_hdr(uint8_t *buf, uint8_t version, uint8_t type, uint8_t flags, uint8_t dst, uint8_t src, uint16_t seq,
                    uint8_t frag, uint16_t ack_base, uint16_t ack_bits)
{
    frame_hdr_t h = {
        .version = version, .flags = flags, .net_id = s_cfg.net_id, .dst = dst, .src = src, .type = type, .seq = seq, .frag = frag,
        .ctr = s_ctr++, .hop_limit = 0, .hops = 0, .last_hop = src,
        .ack_base = ack_base, .ack_bitmap = ack_bits,
    };
    return frame_encode_hdr(&h, buf);
}

void link_int_seen(const uint8_t mac[6], uint8_t role, uint32_t ctr, int16_t rssi, int8_t snr_q4, int64_t now)
{
    neigh_t *n = get_neigh(mac, now);
    neigh_rx_signal(n, rssi, snr_q4, now);
    neigh_count_rx(n, ctr);
    if (n->role != ROLE_RELAY) {
        n->role = role;
    }
}

void link_int_exchange(const uint8_t mac[6], bool answered, int32_t rtt_ms, bool remote_valid,
                       int16_t r_rssi, int8_t r_snr_q4)
{
    neigh_t *n = find_neigh(mac);
    if (!n) {
        return;
    }
    if (rtt_ms >= 0 || !answered) {   // the client side does not measure RTT of POLLs
        n->pings++;
        loss_push(n, answered);
    }
    if (answered && rtt_ms >= 0) {
        n->pongs++;
        n->rtt_ms = rtt_ms;
        n->rtt_min_ms = (n->rtt_min_ms < 0 || rtt_ms < n->rtt_min_ms) ? rtt_ms : n->rtt_min_ms;
        n->rtt_max_ms = rtt_ms > n->rtt_max_ms ? rtt_ms : n->rtt_max_ms;
        n->rtt_avg_ms = n->pongs == 1 ? rtt_ms : n->rtt_avg_ms + EWMA_ALPHA * (rtt_ms - n->rtt_avg_ms);
    }
    if (remote_valid) {
        n->remote_valid = true;
        n->remote_rssi = r_rssi;
        n->remote_snr_q4 = r_snr_q4;
    }
}

bool link_int_busy(int64_t now)
{
    return s_test.running || now < s_quiet_until_us;
}

bool link_int_version_seen(uint8_t *version, uint32_t *age_s)
{
    if (!s_ver_seen_us) {
        return false;
    }
    *version = s_ver_seen;
    *age_s = (uint32_t)((now_us() - s_ver_seen_us) / 1000000);
    return true;
}

uint32_t link_int_beacon_s(void)
{
    return s_beacon_eff_s;
}

const char *link_int_name(void)
{
    return s_cfg.name;
}

bool link_int_antenna(void)
{
    return s_cfg.antenna_ok;
}

void link_int_send(const uint8_t *buf, size_t len, int64_t not_before_us)
{
    send_frame(buf, len, not_before_us);
}

esp_err_t link_radio_apply(const app_config_t *cand)
{
    lora_params_t cur;
    radio_ctl_get_applied(&cur);
    const lora_params_t *n = &cand->lora;
    bool shared = cur.freq_hz != n->freq_hz || cur.sf != n->sf || cur.bw != n->bw || cur.cr != n->cr ||
                  cur.preamble != n->preamble || cur.sync_word != n->sync_word;
    if (cand->role == ROLE_SERVER && shared && mac_profile_propose(n, cand->lora_profile) == ESP_OK) {
        return ESP_OK;   // applied at the agreed switch time (link task)
    }
    return radio_ctl_apply(cand);
}

void link_sim_drop(uint8_t pct)
{
    s_sim_drop_pct = pct > 90 ? 90 : pct;
    ESP_LOGW(TAG, "TEST: dropping %u %% of received frames", s_sim_drop_pct);
}
