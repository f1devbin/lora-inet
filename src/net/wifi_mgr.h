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
    bool        ap_on;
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
    bool        uplink_subnet_conflict;   // router LAN overlaps the management subnet
} wifi_status_t;

typedef struct {
    char    ssid[CFG_SSID_MAX + 1];
    int8_t  rssi;
    uint8_t channel;
    bool    secure;
} wifi_scan_entry_t;

typedef enum {
    STA_TEST_OK = 0,
    STA_TEST_WRONG_PASSWORD,
    STA_TEST_NOT_FOUND,
    STA_TEST_TIMEOUT,
    STA_TEST_FAILED,
} sta_test_result_t;

// Starts the management AP (on in every role unless explicitly turned off for SERVER;
// always on in recovery) and, for SERVER with an uplink set, the STA.
// ap_pass_override: recovery password, or NULL for the configured one.
esp_err_t wifi_mgr_start(const app_config_t *cfg, const char *ap_pass_override, bool force_ap);
void      wifi_mgr_get_status(wifi_status_t *out);
// Blocking scan (~2–3 s). Works in every role (STA is enabled temporarily if needed).
esp_err_t wifi_mgr_scan(wifi_scan_entry_t *out, uint16_t max, uint16_t *found);
// Tries to connect to the router with the given credentials (blocking, up to timeout_ms) and
// restores the previous uplink state afterwards. Nothing is saved.
sta_test_result_t wifi_mgr_test_sta(const char *ssid, const char *pass, uint32_t timeout_ms,
                                    uint8_t *reason_out);
const char *wifi_mgr_test_result_name(sta_test_result_t r);
