#pragma once
// Radio owner: one task drives the SX127x (SPI is never touched by other tasks once it runs).
// Frames to send are queued with radio_ctl_send(); received frames are delivered to the
// registered callback in the radio task context (keep it short, never block).
//
// Transmit gates, checked for every frame:
//   - antenna not confirmed in the settings  -> dropped (tx_drop_antenna)
//   - duty-cycle budget of the last hour used -> dropped (tx_drop_duty)
// Listen before talk: a frame waits while another transmission is being received (max ~1 s).

#include <stdbool.h>
#include <stdint.h>

#include "app/config.h"
#include "esp_err.h"
#include "radio/sx127x.h"

typedef struct {
    uint32_t tx_frames;
    uint32_t tx_bytes;
    uint64_t tx_airtime_us;     // total since boot
    uint32_t tx_drop_antenna;
    uint32_t tx_drop_duty;
    uint32_t tx_drop_queue;     // queue full
    uint32_t tx_timeout;        // TxDone never came
    uint32_t lbt_defer;         // transmissions delayed by listen before talk
    uint32_t rx_frames;
    uint32_t rx_bytes;
    uint32_t rx_crc_err;
    uint32_t rx_no_crc;         // sender did not use a payload CRC: dropped
    uint32_t duty_used_ms;      // airtime in the last hour
    uint32_t duty_budget_ms;    // UINT32_MAX = unlimited
} radio_stats_t;

typedef struct {
    sx127x_info_t chip;
    uint8_t       profile;       // lora_profile_t
    lora_params_t params;        // currently programmed
    uint8_t       duty_limit;    // effective (high power forces 1 %)
    bool          tx_enabled;    // antenna confirmed
    esp_err_t     last_err;
    radio_stats_t stats;
} radio_status_t;

typedef void (*radio_rx_cb_t)(const uint8_t *data, uint8_t len, int16_t rssi_dbm, int8_t snr_q4);

esp_err_t radio_ctl_init(const app_config_t *cfg);
esp_err_t radio_ctl_apply(const app_config_t *cfg);   // reprogram radio and TX gates from config
void      radio_ctl_get_status(radio_status_t *out);
void      radio_ctl_set_rx_cb(radio_rx_cb_t cb);

// Queues a frame. not_before_us (esp_timer time, 0 = now) delays the start, e.g. to give the
// peer time to switch from TX to RX. ESP_ERR_INVALID_STATE: TX disabled (antenna) or no radio.
esp_err_t radio_ctl_send(const uint8_t *data, uint8_t len, int64_t not_before_us);
uint32_t  radio_ctl_airtime_us(uint8_t len);          // with the current parameters
// True if a frame of len bytes fits the duty-cycle budget right now (estimate from the last
// accounting update, at most 1 s old).
bool      radio_ctl_duty_ok(uint8_t len);
uint32_t  radio_ctl_duty_budget_ms(void);   // airtime per hour, UINT32_MAX = no limit
uint32_t  radio_ctl_duty_left_ms(void);     // remaining in the sliding hour, UINT32_MAX = no limit
// Temporary parameters (rescue channel) without touching the config; NULL = back to the
// parameters of the last radio_ctl_apply().
esp_err_t radio_ctl_tune(const lora_params_t *p);
// Waits until the TX queue is empty and no frame is on air.
bool      radio_ctl_wait_idle(uint32_t timeout_ms);
bool      radio_ctl_tx_idle(void);
bool      radio_ctl_rx_signal(void);             // a LoRa preamble/header is being received now               // nothing queued, waiting or on air
int64_t   radio_ctl_last_tx_end_us(void);        // esp_timer time the last transmission ended
void      radio_ctl_get_applied(lora_params_t *out);
