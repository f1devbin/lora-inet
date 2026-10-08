#pragma once
// Stage 2 link layer: presence BEACONs, PING/PONG link measurements, neighbour table, link test.
// No encryption yet (FF_ENC clear); frames carry full device IDs in the payload because slots
// are assigned only from stage 3/4 (JOIN). See docs/PROTOCOL.md "Stage 2 frames".

#include <stdbool.h>
#include <stdint.h>

#include "app/config.h"
#include "esp_err.h"

#define LINK_NEIGH_MAX        8
#define LINK_TEST_MAX_COUNT   500
#define LINK_PING_MIN_FRAME   38     // header 16 + PING fields 18 + hop tag 4
#define STR_PING_MIN          "38"   // keep in sync with LINK_PING_MIN_FRAME
#define LINK_PING_MAX_FRAME   255

typedef struct {
    uint8_t  mac[6];
    char     name[CFG_NAME_MAX + 1];
    uint8_t  role;              // device_role_t, from BEACON or the header source address
    bool     online;
    uint32_t age_s;             // since the last frame from it
    // local reception of its frames
    int16_t  rssi;
    float    snr;               // dB
    float    rssi_avg;
    float    snr_avg;
    uint32_t rx_frames;
    uint32_t rx_lost;           // gaps in its sequence numbers
    // our PINGs to it
    uint32_t pings;
    uint32_t pongs;
    int      loss_pct;          // last 32 PINGs, -1 = no data
    int32_t  rtt_ms;            // last, -1 = no data
    int32_t  rtt_min_ms;
    int32_t  rtt_max_ms;
    float    rtt_avg_ms;
    // how it hears us (from its PONG, or reported in its PING)
    bool     remote_valid;
    int16_t  remote_rssi;
    float    remote_snr;
    // reported by the peer when it is the one pinging (CLIENT side of a SERVER keepalive)
    int32_t  peer_rtt_ms;       // -1 = none
    int      peer_loss_pct;     // -1 = none
} link_neigh_t;

typedef struct {
    bool     running;
    bool     done;
    char     error[48];
    uint8_t  mac[6];
    uint16_t count;
    uint16_t frame_len;
    uint16_t sent;
    uint16_t received;
    int32_t  rtt_min_ms;
    int32_t  rtt_max_ms;
    float    rtt_avg_ms;
    float    rssi_avg;          // how we hear the PONGs
    float    snr_avg;
    float    remote_rssi_avg;   // how the peer heard our PINGs
    float    remote_snr_avg;
    uint32_t duration_ms;
    uint32_t airtime_ms;        // one PING + one PONG
    uint16_t tx_dropped;        // PINGs not transmitted (duty-cycle limit, queue, antenna)
} link_test_t;

typedef struct {
    uint32_t rx_foreign;        // not our magic (other LoRa users)
    uint32_t rx_other_net;      // our protocol, another network id
    uint32_t rx_version;        // our magic, other protocol version
    uint32_t rx_short;          // malformed
    uint32_t rx_own;            // own frames heard back (should stay 0)
    uint32_t rx_unhandled;      // valid header, type not handled in this stage
    uint32_t beacons_tx;
    uint32_t pings_tx;
    uint32_t pongs_tx;
    uint32_t pongs_rx;
    uint32_t pings_lost;        // no PONG within the timeout
    uint32_t rx_sim_dropped;    // test: frames dropped by 'lora drop'
    uint32_t beacon_eff_s;      // BEACON interval after the 1 % airtime cap (0 = off)
    uint32_t ping_eff_s;        // keepalive interval after the 2 % airtime cap (0 = off)
} link_counters_t;

void      link_start(void);
// Copies the neighbour table (newest first). Returns the number of entries.
int       link_neighbours(link_neigh_t *out, int max);
// Current peer: SERVER -> most recent online CLIENT, CLIENT -> most recent online SERVER.
bool      link_peer(link_neigh_t *out);
// Starts a link test to the current peer: count PINGs with frames of frame_len bytes.
// On failure returns an error and sets *why.
esp_err_t link_test_start(uint16_t count, uint16_t frame_len, const char **why);
void      link_test_get(link_test_t *out);
void      link_get_counters(link_counters_t *out);
const char *link_state(void);   // "up", "down", "no peer", "tx off" ...

// Coverage survey (see app/survey.h). Callbacks run in the radio or link task: keep them short.
typedef struct {
    // PONG for a survey PING: how we heard it and how the peer heard our PING
    void (*pong)(const uint8_t mac[6], int16_t rssi, int8_t snr_q4, int16_t r_rssi, int8_t r_snr_q4, uint32_t rtt_ms);
    void (*lost)(const uint8_t mac[6]);
    // any PING received (SERVER side of a survey); r_* = how the pinger hears us (0x7FFF / 0x7F = n/a)
    void (*ping_rx)(const uint8_t mac[6], int16_t rssi, int8_t snr_q4, int16_t r_rssi, int8_t r_snr_q4);
} link_survey_hooks_t;

void      link_set_survey_hooks(const link_survey_hooks_t *h);
// Sends one 32-byte survey PING to the peer (or to anyone if the peer was not heard recently).
esp_err_t link_survey_ping(bool *to_peer);

// Applies radio settings from the web UI / console. On a SERVER with joined clients a change of
// the shared parameters (frequency, SF, BW, CR, preamble, sync word) is negotiated over the air
// and applied at the agreed time; power and TX gates apply at once.
esp_err_t link_radio_apply(const app_config_t *cand);

// Test only: drop pct % of received frames (0 = off). Not saved, reset at reboot.
void      link_sim_drop(uint8_t pct);
