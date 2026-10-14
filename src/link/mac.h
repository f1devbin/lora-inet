#pragma once
// Stage 3 medium access and transport (docs/PROTOCOL.md "Stage 3").
//
// SERVER is the master: it polls every joined CLIENT in turn. A server turn carries the
// downlink data frames for that client and ends with a POLL (grant: max frames / max time);
// the client answers with its uplink frames (last one EOT) or a bare ACK. Every frame carries
// a SACK for the other direction; retransmission is turn driven (link/arq.c). Packets up to
// 3600 B are fragmented (link/reasm.c). Idle clients are polled at a growing interval capped
// so POLL+ACK use at most 5 % airtime.
//
// JOIN (unauthenticated until stage 4): the client sends JOIN_REQ after hearing the server; the
// server assigns a slot (persistent per device ID) and both sides exchange their first seq.
// A client that is not polled for a while searches again; after MAC_SEARCH_S without the
// server it listens on the fixed rescue channel, where the server periodically sends a BEACON
// with the current profile.
//
// Profile change: the server sends PROFILE_PROP (reliable, priority 3) with the switch time;
// both sides switch at that time; clients that missed it recover through the rescue channel.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "link/frame.h"
#include "radio/lora_params.h"

#define MAC_SESSIONS        8
#define MAC_TURN_FRAMES     8
#define MAC_OUT_MAX         (MAC_TURN_FRAMES + 2)

#define FT_TEST             0x70   // bulk test data (stage 3 throughput test)

typedef enum {
    MAC_ACT_NONE = 0,
    MAC_ACT_SWITCH,          // apply params as the new profile (radio + config)
    MAC_ACT_TUNE_RESCUE,     // client: listen on the rescue channel
    MAC_ACT_TUNE_BACK,       // client: back to the configured profile
    MAC_ACT_RESCUE_BEACON,   // server: send a BEACON with the profile on the rescue channel
    MAC_ACT_SAVE_SLOTS,      // server: persist the slot table
} mac_action_t;

typedef struct {
    int           n;
    uint8_t       len[MAC_OUT_MAX];
    uint8_t       buf[MAC_OUT_MAX][FRAME_MAX_LEN];
    int64_t       not_before_us;
    mac_action_t  action;
    lora_params_t params;
    uint8_t       profile;
} mac_out_t;

typedef struct {
    bool     used;
    uint8_t  slot;
    uint8_t  mac[6];
    bool     online;
    uint8_t  missed;            // consecutive polls without answer
    uint32_t turns;
    uint32_t missed_total;
    uint32_t stale_rx;
    uint32_t probes;            // bare POLLs after an unanswered turn
    uint8_t  proto;             // protocol version of the session
    uint32_t duty_held;         // packets held back for lack of airtime
    uint32_t idle_ms;
    uint32_t queued;            // packets waiting
    uint32_t tx_new, tx_retx, tx_given_up;
    uint32_t rx_delivered, rx_dup, rx_skipped;
    uint32_t reasm_done, reasm_timeouts, reasm_dropped;
    uint32_t test_rx_bytes;
} mac_session_info_t;

typedef enum {
    MAC_PROTO_OK = 0,
    MAC_PROTO_SERVER_REFUSED,   // client: the server has no common protocol version with us
    MAC_PROTO_CLIENT_REFUSED,   // server: a client's JOIN was refused for its version
    MAC_PROTO_HEARD,            // a frame of our protocol with a version we cannot decode
} mac_proto_kind_t;

typedef struct {
    uint8_t  kind;              // mac_proto_kind_t
    uint8_t  peer_cur, peer_min;
    uint8_t  mac[6];            // peer (refusals)
    uint32_t age_s;
} mac_proto_problem_t;

typedef struct {
    bool     running;
    bool     done;
    char     error[48];
    uint32_t bytes;
    uint32_t pkt_size;
    uint32_t queued_bytes;
    uint32_t acked_bytes;
    uint32_t duration_ms;
    uint32_t goodput_bps;
    uint32_t retx;
    uint32_t given_up;
} mac_bulk_t;

typedef struct {
    uint8_t  role;
    const char *state;          // "server", "joined", "searching", "rescue listen", ...
    uint8_t  slot;              // client: own slot
    uint16_t boot_id;
    uint32_t idle_max_ms;
    int32_t  switch_in_ms;      // pending profile switch, -1 = none
    uint32_t rescue_beacons;
    uint32_t duty_waits;        // polls postponed by the duty-cycle limit
    uint8_t  proto_cur, proto_min;   // own protocol versions
    mac_proto_problem_t proto;  // kind MAC_PROTO_OK if none
    uint32_t join_dups;         // repeated JOIN_REQ answered without a session reset
    uint32_t early_misses;      // turns ended early: no answer preamble after the POLL
    uint32_t joins;
    int      n;
    mac_session_info_t s[MAC_SESSIONS];
    mac_bulk_t bulk;
} mac_status_t;

// All functions below except mac_init / mac_get_status / mac_*_start / mac_profile_propose are
// called by link.c with the link lock held.
void   mac_init(const uint8_t own_mac[6], uint8_t role);
// Recent protocol version problem (refused JOIN, undecodable frames). Locks nothing.
bool   mac_proto_problem(mac_proto_problem_t *o);
void   mac_set_role(uint8_t role);
void   mac_on_rx(const frame_hdr_t *h, const uint8_t *p, size_t plen, int16_t rssi, int8_t snr_q4, int64_t now);
// A BEACON from the server (client side): boot id and, on the rescue channel, the profile.
void   mac_on_server_beacon(const uint8_t mac[6], bool has_boot, uint16_t boot_id, bool has_params,
                            const lora_params_t *params, uint8_t profile, int64_t now);
// Fills the BEACON extension (boot id, and the profile for a rescue BEACON). Returns flag bits.
uint8_t mac_beacon_ext(uint8_t *p, size_t *len, bool rescue);
void   mac_tick(int64_t now, mac_out_t *out);
void   mac_action_done(mac_action_t a, bool ok, int64_t now);
bool   mac_joined(void);              // client joined (or server with any session)
bool   mac_tx_allowed_unsolicited(void);  // client: false while listening on the rescue channel
uint32_t mac_idle_max_ms(void);

// Thread-safe API (takes the link lock)
void      mac_get_status(mac_status_t *out);
esp_err_t mac_bulk_start(uint32_t bytes, uint32_t pkt_size, const char **why);
// SERVER: negotiate new radio parameters with the joined clients (switch after a delay).
// Returns ESP_ERR_NOT_FOUND if no client is joined (the caller applies them directly).
esp_err_t mac_profile_propose(const lora_params_t *p, uint8_t profile);
// The fixed rescue channel: RANGE preset on the default frequency and sync word.
void      mac_rescue_params(lora_params_t *out, int8_t power_dbm);
