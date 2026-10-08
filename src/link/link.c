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
#include "link/frame.h"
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
    bool     seq_valid;
    uint16_t last_seq;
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
} cfg_cache_t;

static SemaphoreHandle_t s_lock;
static neigh_t           s_neigh[LINK_NEIGH_MAX];
static outstanding_t     s_out[OUTSTANDING_MAX];
static link_test_t       s_test;
static int64_t           s_test_next_us;
static bool              s_test_waiting;
static link_counters_t   s_cnt;
static cfg_cache_t       s_cfg;
static uint8_t           s_mac[6];
static uint16_t          s_seq;
static uint32_t          s_ctr;
static const uint8_t     s_zero_mac[6];
static int64_t           s_quiet_until_us;   // no own BEACON / keepalive before this time
static uint32_t          s_beacon_eff_s;     // effective intervals after the airtime caps
static uint32_t          s_ping_eff_s;
static link_survey_hooks_t s_hooks;
static uint32_t          s_test_drops_start;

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
    size_t beacon_len = FRAME_HDR_LEN + BEACON_FIXED_LEN + strnlen(s_cfg.name, CFG_NAME_MAX);
    uint32_t b = capped_interval_s(s_cfg.beacon_s, radio_ctl_airtime_us((uint8_t)beacon_len), BEACON_AIR_PCT);
    uint32_t k = capped_interval_s(s_cfg.ping_s, 2 * radio_ctl_airtime_us(LINK_PING_MIN_FRAME), KEEPALIVE_AIR_PCT);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (b != s_beacon_eff_s || k != s_ping_eff_s) {
        ESP_LOGI(TAG, "intervals: BEACON %lu s (set %u), keepalive %lu s (set %u)",
                 (unsigned long)b, s_cfg.beacon_s, (unsigned long)k, s_cfg.ping_s);
    }
    s_beacon_eff_s = b;
    s_ping_eff_s = k;
    xSemaphoreGive(s_lock);
}

static void load_cfg(void)
{
    app_config_t c;
    config_get(&c);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg.role = c.role;
    s_cfg.slot = c.slot;
    strlcpy(s_cfg.name, c.name, sizeof(s_cfg.name));
    s_cfg.relay = c.relay_enabled;
    s_cfg.antenna_ok = c.antenna_ok;
    s_cfg.ping_s = c.ping_interval_s;
    s_cfg.beacon_s = c.beacon_interval_s;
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
    esp_err_t err = radio_ctl_send(buf, (uint8_t)len, not_before);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "send failed: %s", esp_err_to_name(err));
    }
}

static void send_beacon(void)
{
    uint8_t buf[FRAME_HDR_LEN + BEACON_FIXED_LEN + CFG_NAME_MAX];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = build_hdr(buf, FT_BEACON, 2);
    memcpy(&buf[n], s_mac, 6);
    buf[n + 6] = s_cfg.role;
    buf[n + 7] = s_cfg.relay ? 0x01 : 0x00;
    size_t name_len = strnlen(s_cfg.name, CFG_NAME_MAX);
    memcpy(&buf[n + 8], s_cfg.name, name_len);
    n += BEACON_FIXED_LEN + name_len;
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
    for (size_t i = h + PING_FIELDS_LEN; i < frame_len; i++) {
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
    return frame_len;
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
    if (frame_len > len) {   // same size as the PING: both directions carry the test load
        for (size_t i = len; i < frame_len; i++) {
            buf[i] = (uint8_t)i;
        }
        len = frame_len;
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
    frame_hdr_t h;
    int hl = frame_decode_hdr(data, len, &h);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (hl < 0) {
        if (hl == FRAME_ERR_MAGIC) {
            s_cnt.rx_foreign++;
        } else if (hl == FRAME_ERR_VERSION) {
            s_cnt.rx_version++;
        } else {
            s_cnt.rx_short++;
        }
        xSemaphoreGive(s_lock);
        return;
    }
    const uint8_t *p = data + hl;
    const size_t plen = len - (size_t)hl;
    if (h.type != FT_BEACON && h.type != FT_PING && h.type != FT_PONG) {
        s_cnt.rx_unhandled++;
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
    n->rx_frames++;
    if (n->seq_valid) {
        uint16_t d = (uint16_t)(h.seq - n->last_seq);
        if (d >= 2 && d <= SEQ_GAP_MAX) {
            n->rx_lost += d - 1u;
        }
    }
    n->seq_valid = true;
    n->last_seq = h.seq;
    if (h.type != FT_BEACON) {   // role from the source address until a BEACON tells more
        n->role = h.src == ADDR_SERVER ? ROLE_SERVER : (n->role == ROLE_RELAY ? ROLE_RELAY : ROLE_CLIENT);
    }

    switch (h.type) {
    case FT_BEACON:
        if (plen >= BEACON_FIXED_LEN) {
            n->role = p[6];
            size_t nl = plen - BEACON_FIXED_LEN;
            if (nl > CFG_NAME_MAX) {
                nl = CFG_NAME_MAX;
            }
            if (nl) {
                memcpy(n->name, p + BEACON_FIXED_LEN, nl);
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
        } else if (s_cfg.role == ROLE_SERVER && s_ping_eff_s && s_cfg.antenna_ok &&
                   now >= s_quiet_until_us) {
            // (no keepalive while the peer runs its own PING exchange: it would collide with our PONGs)
            // Keepalive: one PING per online CLIENT every ping interval.
            for (int i = 0; i < LINK_NEIGH_MAX && out_len == 0; i++) {
                neigh_t *n = &s_neigh[i];
                if (is_online(n, now) && n->role == ROLE_CLIENT && now >= n->next_ping_us) {
                    n->next_ping_us = now + s_ping_eff_s * 1000000LL;
                    out_len = build_ping(buf, n, LINK_PING_MIN_FRAME, false, false, now);
                }
            }
        }
        bool beacon_due = s_beacon_eff_s && s_cfg.antenna_ok && now >= next_beacon && !s_test.running;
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
        if (beacon_due) {
            send_beacon();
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
        *why = "frame size must be 32..255 bytes";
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
    if (s_test.running) {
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
