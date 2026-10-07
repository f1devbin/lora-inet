#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app/config.h"
#include "esp_err.h"

typedef enum {
    STA_OFF = 0,        // CLIENT role or no uplink configured
    STA_CONNECTING,
    STA_CONNECTED,      // has IP
    STA_FAILED,         // last attempt failed, retrying with backoff
} sta_state_t;

typedef struct {
    char        ap_ssid[CFG_SSID_MAX + 1];
    uint32_t    ap_ip;          // network byte order (esp_ip4_addr_t.addr)
    uint8_t     ap_channel;
    uint8_t     ap_clients;
    sta_state_t sta_state;
    char        sta_ssid[CFG_SSID_MAX + 1];
    uint32_t    sta_ip;
    uint32_t    sta_gw;
    uint32_t    sta_dns;
    int8_t      sta_rssi;
    uint8_t     sta_disconnect_reason;
} wifi_status_t;

typedef struct {
    char    ssid[CFG_SSID_MAX + 1];
    int8_t  rssi;
    uint8_t channel;
    bool    secure;
} wifi_scan_entry_t;

// Starts the management AP (always, failsafe) and, for SERVER with an uplink set, the STA.
esp_err_t wifi_mgr_start(const app_config_t *cfg);
void      wifi_mgr_get_status(wifi_status_t *out);
// Blocking scan (~2–3 s). SERVER only: CLIENT runs AP-only mode.
esp_err_t wifi_mgr_scan(wifi_scan_entry_t *out, uint16_t max, uint16_t *found);
