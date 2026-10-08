#pragma once
// Coverage survey mode.
//   CLIENT: PINGs the server every survey interval (raised so PING+PONG use <= 10 % airtime;
//           a PING that would break the duty-cycle limit is skipped and shown), measures both
//           directions, keeps the loss of the last 20 PINGs, flashes the LED per answer
//           (1 good, 2 medium, 3 poor) and writes every result to the survey journal.
//   SERVER: logs every PING it receives (journal "rx" records) and shows its clients.
// Enabled in the web UI or with 'survey on'; the setting is kept in the config.

#include <stdbool.h>
#include <stdint.h>

#include "app/config.h"

#define SURVEY_LOSS_WINDOW   20
#define SURVEY_AIR_PCT       10

typedef struct {
    bool     on;
    uint8_t  role;
    uint32_t interval_s;       // effective
    bool     have_reply;
    uint32_t reply_age_s;
    bool     no_link;          // no answer for more than 3 intervals
    int16_t  rssi_down;        // server -> me (how I hear the PONG)
    float    snr_down;
    bool     up_valid;
    int16_t  rssi_up;          // me -> server (how the server heard my PING)
    float    snr_up;
    uint32_t rtt_ms;
    uint8_t  level;            // 0..5
    int      loss_pct;         // last 20 PINGs, -1 = none yet
    bool     duty_skip;        // last PING skipped by the duty-cycle limit
    bool     tx_off;           // antenna not confirmed
    uint32_t pings;
    uint32_t replies;
    uint32_t lost;
    uint32_t skipped;
} survey_state_t;

void    survey_start_task(void);
void    survey_get(survey_state_t *out);
bool    survey_active(void);
// Marks the current position in the journal with an optional note (web button).
void    survey_mark(const char *note);
// Signal level 0..5 from the SNR margin over the demodulation floor of the spreading factor.
uint8_t survey_level(float snr_db, uint8_t sf);
