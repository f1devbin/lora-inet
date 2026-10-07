#include "wifi_mgr.h"

#include <stdlib.h>
#include <string.h>

#include "dhcpserver/dhcpserver.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "net/dns_server.h"
#include "net/net_plan.h"

static const char *TAG = "wifi";

static esp_netif_t        *s_ap_netif;
static esp_netif_t        *s_sta_netif;
static SemaphoreHandle_t   s_lock;
static SemaphoreHandle_t   s_op_lock;        // serialises scan / STA test
static EventGroupHandle_t  s_test_events;
static wifi_status_t       s_st;
static bool                s_sta_enabled;    // configured uplink in use
static bool                s_ap_on;
static volatile bool       s_busy;           // scan or STA test in progress: no auto-reconnect
static volatile uint8_t    s_test_reason;
static esp_timer_handle_t  s_retry_timer;
static uint32_t            s_retry_delay_ms;
static wifi_config_t       s_sta_cfg;        // configured uplink (restored after a test)

#define RETRY_MIN_MS 1000
#define RETRY_MAX_MS 30000

#define EV_GOT_IP   BIT0
#define EV_FAIL     BIT1

// Captive-portal API (RFC 8908) announced via DHCP option 114 (RFC 8910).
static const char s_portal_api_uri[] = "http://" NET_MGMT_IP_STR "/captive-portal/api";

static void set_sta_state(sta_state_t st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.sta_state = st;
    if (st != STA_CONNECTED) {
        s_st.sta_ip = s_st.sta_gw = s_st.sta_dns = 0;
        s_st.sta_rssi = 0;
        s_st.uplink_subnet_conflict = false;
    }
    xSemaphoreGive(s_lock);
}

static void retry_cb(void *arg)
{
    if (s_busy) {
        esp_timer_start_once(s_retry_timer, (uint64_t)RETRY_MIN_MS * 1000);
        return;
    }
    set_sta_state(STA_CONNECTING);
    esp_wifi_connect();
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_STA_START:
        if (s_sta_enabled && !s_busy) {
            set_sta_state(STA_CONNECTING);
            esp_wifi_connect();
        }
        break;
    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *ev = data;
        if (s_busy) {
            s_test_reason = ev->reason;
            xEventGroupSetBits(s_test_events, EV_FAIL);
            break;
        }
        if (!s_sta_enabled) {
            break;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.sta_disconnect_reason = ev->reason;
        xSemaphoreGive(s_lock);
        set_sta_state(STA_FAILED);
        ESP_LOGW(TAG, "uplink disconnected (reason %u), retry in %lu ms", ev->reason,
                 (unsigned long)s_retry_delay_ms);
        esp_timer_stop(s_retry_timer);
        esp_timer_start_once(s_retry_timer, (uint64_t)s_retry_delay_ms * 1000);
        s_retry_delay_ms = s_retry_delay_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : s_retry_delay_ms * 2;
        break;
    }
    case WIFI_EVENT_AP_STACONNECTED: {
        const wifi_event_ap_staconnected_t *ev = data;
        ESP_LOGI(TAG, "AP: station " MACSTR " joined", MAC2STR(ev->mac));
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        const wifi_event_ap_stadisconnected_t *ev = data;
        ESP_LOGI(TAG, "AP: station " MACSTR " left", MAC2STR(ev->mac));
        break;
    }
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id != IP_EVENT_STA_GOT_IP) {
        return;
    }
    const ip_event_got_ip_t *ev = data;
    if (s_busy) {
        xEventGroupSetBits(s_test_events, EV_GOT_IP);
        return;
    }
    esp_netif_dns_info_t dns = { 0 };
    esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns);
    bool conflict = net_in_mgmt_subnet(ev->ip_info.ip.addr);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.sta_state = STA_CONNECTED;
    s_st.sta_ip = ev->ip_info.ip.addr;
    s_st.sta_gw = ev->ip_info.gw.addr;
    s_st.sta_dns = dns.ip.u_addr.ip4.addr;
    s_st.uplink_subnet_conflict = conflict;
    xSemaphoreGive(s_lock);
    s_retry_delay_ms = RETRY_MIN_MS;
    ESP_LOGI(TAG, "uplink connected, IP " IPSTR " gw " IPSTR, IP2STR(&ev->ip_info.ip),
             IP2STR(&ev->ip_info.gw));
    if (conflict) {
        ESP_LOGE(TAG, "router LAN overlaps the management subnet 10.10.10.0/24: uplink cannot be routed. "
                      "Change the router's LAN subnet.");
    }
}

static esp_err_t configure_ap_ip(void)
{
    esp_netif_ip_info_t ip = { 0 };
    ip.ip.addr = NET_MGMT_IP;
    ip.gw.addr = NET_MGMT_IP;
    ip.netmask.addr = NET_MGMT_MASK;

    esp_err_t err = esp_netif_dhcps_stop(s_ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return err;
    }
    err = esp_netif_set_ip_info(s_ap_netif, &ip);
    if (err != ESP_OK) {
        return err;
    }
    // Lease pool away from the device address.
    dhcps_lease_t lease = { .enable = true };
    lease.start_ip.addr = NET_DHCP_FIRST;
    lease.end_ip.addr = NET_DHCP_LAST;
    esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_REQUESTED_IP_ADDRESS, &lease, sizeof(lease));

    // DNS = the device itself (captive DNS responder).
    esp_netif_dns_info_t dns = { 0 };
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = NET_MGMT_IP;
    esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns);
    dhcps_offer_t offer_dns = OFFER_DNS;
    esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns,
                           sizeof(offer_dns));
    // Captive portal API URI (DHCP option 114). The string must stay valid: it is static.
    esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI,
                           (void *)s_portal_api_uri, strlen(s_portal_api_uri));
    return esp_netif_dhcps_start(s_ap_netif);
}

esp_err_t wifi_mgr_start(const app_config_t *cfg, const char *ap_pass_override, bool force_ap)
{
    s_lock = xSemaphoreCreateMutex();
    s_op_lock = xSemaphoreCreateMutex();
    s_test_events = xEventGroupCreate();
    if (!s_lock || !s_op_lock || !s_test_events) {
        return ESP_ERR_NO_MEM;
    }
    const bool server = cfg->role == ROLE_SERVER;
    s_sta_enabled = server && cfg->sta_ssid[0] != '\0';
    // The management AP is on in every role. Only an explicit setting turns it off, and only
    // for a SERVER with a configured uplink; recovery mode always turns it on.
    s_ap_on = force_ap || !(server && cfg->ap_mgmt_off && s_sta_enabled);
    s_retry_delay_ms = RETRY_MIN_MS;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();   // also used for scans and uplink tests

    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));   // credentials live in our config
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL));

    const esp_timer_create_args_t targs = { .callback = retry_cb, .name = "sta_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    ESP_ERROR_CHECK(configure_ap_ip());

    wifi_config_t ap = { 0 };
    const char *ap_pass = ap_pass_override ? ap_pass_override : cfg->ap_pass;
    strlcpy((char *)ap.ap.ssid, cfg->ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(cfg->ap_ssid);
    strlcpy((char *)ap.ap.password, ap_pass, sizeof(ap.ap.password));
    ap.ap.channel = cfg->ap_channel;
    ap.ap.max_connection = cfg->ap_max_conn;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.pmf_cfg.required = false;

    wifi_mode_t mode = s_ap_on ? (s_sta_enabled ? WIFI_MODE_APSTA : WIFI_MODE_AP) : WIFI_MODE_STA;
    ESP_ERROR_CHECK(esp_wifi_set_mode(mode));
    if (s_ap_on) {
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    }
    memset(&s_sta_cfg, 0, sizeof(s_sta_cfg));
    if (s_sta_enabled) {
        strlcpy((char *)s_sta_cfg.sta.ssid, cfg->sta_ssid, sizeof(s_sta_cfg.sta.ssid));
        strlcpy((char *)s_sta_cfg.sta.password, cfg->sta_pass, sizeof(s_sta_cfg.sta.password));
        s_sta_cfg.sta.threshold.authmode = cfg->sta_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        s_sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        s_sta_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &s_sta_cfg));
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.ap_on = s_ap_on;
    strlcpy(s_st.ap_ssid, cfg->ap_ssid, sizeof(s_st.ap_ssid));
    strlcpy(s_st.sta_ssid, s_sta_enabled ? cfg->sta_ssid : "", sizeof(s_st.sta_ssid));
    s_st.ap_ip = s_ap_on ? NET_MGMT_IP : 0;
    s_st.sta_state = s_sta_enabled ? STA_CONNECTING : STA_OFF;
    xSemaphoreGive(s_lock);
    memset(&ap, 0, sizeof(ap));

    ESP_ERROR_CHECK(esp_wifi_start());
    if (s_ap_on) {
        dns_server_start(NET_MGMT_IP);
    } else {
        ESP_LOGW(TAG, "management AP turned OFF by configuration (recovery: 3 quick resets)");
    }
    return ESP_OK;
}

void wifi_mgr_get_status(wifi_status_t *out)
{
    wifi_sta_list_t list;
    uint8_t clients = s_ap_on && esp_wifi_ap_get_sta_list(&list) == ESP_OK ? (uint8_t)list.num : 0;

    uint8_t primary = 0;
    wifi_second_chan_t second;
    esp_wifi_get_channel(&primary, &second);

    int8_t rssi = 0;
    wifi_ap_record_t ap_info;
    if (s_sta_enabled && esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        rssi = ap_info.rssi;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.ap_clients = clients;
    s_st.ap_channel = primary;
    if (s_st.sta_state == STA_CONNECTED) {
        s_st.sta_rssi = rssi;
    }
    *out = s_st;
    xSemaphoreGive(s_lock);
}

// Puts the radio into a mode with STA for a scan/test. Returns the mode to restore.
static wifi_mode_t enter_sta_capable_mode(void)
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
    }
    return mode;
}

static void restore_uplink(wifi_mode_t mode)
{
    if (mode == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_AP);
    }
    if (s_sta_enabled) {
        esp_wifi_set_config(WIFI_IF_STA, &s_sta_cfg);
        esp_timer_stop(s_retry_timer);
        esp_timer_start_once(s_retry_timer, (uint64_t)RETRY_MIN_MS * 1000);
    }
}

esp_err_t wifi_mgr_scan(wifi_scan_entry_t *out, uint16_t max, uint16_t *found)
{
    *found = 0;
    xSemaphoreTake(s_op_lock, portMAX_DELAY);
    s_busy = true;
    bool was_connected = s_st.sta_state == STA_CONNECTED;
    if (!was_connected) {
        esp_timer_stop(s_retry_timer);
        esp_wifi_disconnect();   // a pending connect attempt blocks scanning
    }
    wifi_mode_t prev = enter_sta_capable_mode();
    const wifi_scan_config_t sc = { .show_hidden = false };
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    s_busy = false;

    if (err == ESP_OK) {
        uint16_t n = max;
        wifi_ap_record_t *recs = calloc(max, sizeof(wifi_ap_record_t));
        if (!recs) {
            esp_wifi_clear_ap_list();
            err = ESP_ERR_NO_MEM;
        } else {
            err = esp_wifi_scan_get_ap_records(&n, recs);
            if (err == ESP_OK) {
                for (uint16_t i = 0; i < n; i++) {
                    strlcpy(out[i].ssid, (const char *)recs[i].ssid, sizeof(out[i].ssid));
                    out[i].rssi = recs[i].rssi;
                    out[i].channel = recs[i].primary;
                    out[i].secure = recs[i].authmode != WIFI_AUTH_OPEN;
                }
                *found = n;
            }
            free(recs);
        }
    }
    if (!was_connected) {
        restore_uplink(prev);
    } else if (prev == WIFI_MODE_AP) {
        esp_wifi_set_mode(WIFI_MODE_AP);
    }
    xSemaphoreGive(s_op_lock);
    return err;
}

const char *wifi_mgr_test_result_name(sta_test_result_t r)
{
    switch (r) {
    case STA_TEST_OK:             return "ok";
    case STA_TEST_WRONG_PASSWORD: return "wrong password";
    case STA_TEST_NOT_FOUND:      return "network not found";
    case STA_TEST_TIMEOUT:        return "timeout";
    default:                      return "connection failed";
    }
}

sta_test_result_t wifi_mgr_test_sta(const char *ssid, const char *pass, uint32_t timeout_ms,
                                    uint8_t *reason_out)
{
    xSemaphoreTake(s_op_lock, portMAX_DELAY);
    s_busy = true;
    s_test_reason = 0;
    xEventGroupClearBits(s_test_events, EV_GOT_IP | EV_FAIL);

    esp_timer_stop(s_retry_timer);
    esp_wifi_disconnect();
    wifi_mode_t prev = enter_sta_capable_mode();

    wifi_config_t t = { 0 };
    strlcpy((char *)t.sta.ssid, ssid, sizeof(t.sta.ssid));
    strlcpy((char *)t.sta.password, pass, sizeof(t.sta.password));
    t.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    t.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    esp_wifi_set_config(WIFI_IF_STA, &t);
    memset(&t, 0, sizeof(t));

    sta_test_result_t res = STA_TEST_TIMEOUT;
    // A failed attempt is retried once: the first one can fail while the old link tears down.
    for (int attempt = 0; attempt < 2; attempt++) {
        xEventGroupClearBits(s_test_events, EV_GOT_IP | EV_FAIL);
        esp_wifi_connect();
        EventBits_t bits = xEventGroupWaitBits(s_test_events, EV_GOT_IP | EV_FAIL, pdTRUE, pdFALSE,
                                               pdMS_TO_TICKS(timeout_ms / 2));
        if (bits & EV_GOT_IP) {
            res = STA_TEST_OK;
            break;
        }
        if (bits & EV_FAIL) {
            switch (s_test_reason) {
            case WIFI_REASON_AUTH_FAIL:
            case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
            case WIFI_REASON_HANDSHAKE_TIMEOUT:
            case WIFI_REASON_MIC_FAILURE:
                res = STA_TEST_WRONG_PASSWORD;
                break;
            case WIFI_REASON_NO_AP_FOUND:
            case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
            case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
                res = STA_TEST_NOT_FOUND;
                break;
            default:
                res = STA_TEST_FAILED;
                break;
            }
        }
    }
    if (reason_out) {
        *reason_out = s_test_reason;
    }
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    s_busy = false;
    restore_uplink(prev);
    xSemaphoreGive(s_op_lock);
    ESP_LOGI(TAG, "uplink test: %s (reason %u)", wifi_mgr_test_result_name(res), s_test_reason);
    return res;
}
