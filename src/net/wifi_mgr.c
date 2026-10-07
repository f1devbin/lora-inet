#include "wifi_mgr.h"

#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "net/net_plan.h"

static const char *TAG = "wifi";

static esp_netif_t        *s_ap_netif;
static esp_netif_t        *s_sta_netif;
static SemaphoreHandle_t   s_lock;
static wifi_status_t       s_st;
static bool                s_sta_enabled;
static bool                s_scanning;
static esp_timer_handle_t  s_retry_timer;
static uint32_t            s_retry_delay_ms;

#define RETRY_MIN_MS 1000
#define RETRY_MAX_MS 30000

static void set_sta_state(sta_state_t st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.sta_state = st;
    if (st != STA_CONNECTED) {
        s_st.sta_ip = s_st.sta_gw = s_st.sta_dns = 0;
        s_st.sta_rssi = 0;
    }
    xSemaphoreGive(s_lock);
}

static void retry_cb(void *arg)
{
    if (!s_scanning) {
        set_sta_state(STA_CONNECTING);
        esp_wifi_connect();
    } else {
        esp_timer_start_once(s_retry_timer, (uint64_t)RETRY_MIN_MS * 1000);
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_STA_START:
        if (s_sta_enabled) {
            set_sta_state(STA_CONNECTING);
            esp_wifi_connect();
        }
        break;
    case WIFI_EVENT_STA_DISCONNECTED: {
        if (!s_sta_enabled) {
            break;
        }
        const wifi_event_sta_disconnected_t *ev = data;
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
    esp_netif_dns_info_t dns = { 0 };
    esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &dns);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.sta_state = STA_CONNECTED;
    s_st.sta_ip = ev->ip_info.ip.addr;
    s_st.sta_gw = ev->ip_info.gw.addr;
    s_st.sta_dns = dns.ip.u_addr.ip4.addr;
    xSemaphoreGive(s_lock);
    s_retry_delay_ms = RETRY_MIN_MS;
    ESP_LOGI(TAG, "uplink connected, IP " IPSTR " gw " IPSTR, IP2STR(&ev->ip_info.ip),
             IP2STR(&ev->ip_info.gw));
}

static esp_err_t configure_ap_ip(uint8_t subnet)
{
    esp_netif_ip_info_t ip = { 0 };
    ip.ip.addr = net_plan_ap_ip(subnet);
    ip.gw.addr = ip.ip.addr;
    ip.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);

    esp_err_t err = esp_netif_dhcps_stop(s_ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return err;
    }
    err = esp_netif_set_ip_info(s_ap_netif, &ip);
    if (err != ESP_OK) {
        return err;
    }
    return esp_netif_dhcps_start(s_ap_netif);
}

esp_err_t wifi_mgr_start(const app_config_t *cfg)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    const bool server = cfg->role == ROLE_SERVER;
    s_sta_enabled = server && cfg->sta_ssid[0] != '\0';
    s_retry_delay_ms = RETRY_MIN_MS;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (server) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
    }

    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));   // credentials live in our config
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL));

    const esp_timer_create_args_t targs = { .callback = retry_cb, .name = "sta_retry" };
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    uint8_t subnet = server ? NET_SUBNET_SERVER
                            : (cfg->slot >= NET_SLOT_MIN && cfg->slot <= NET_SLOT_MAX ? cfg->slot
                                                                                       : NET_SUBNET_UNJOINED);
    ESP_ERROR_CHECK(configure_ap_ip(subnet));

    wifi_config_t ap = { 0 };
    strlcpy((char *)ap.ap.ssid, cfg->ap_ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen(cfg->ap_ssid);
    strlcpy((char *)ap.ap.password, cfg->ap_pass, sizeof(ap.ap.password));
    ap.ap.channel = cfg->ap_channel;
    ap.ap.max_connection = cfg->ap_max_conn;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(server ? WIFI_MODE_APSTA : WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));

    if (s_sta_enabled) {
        wifi_config_t sta = { 0 };
        strlcpy((char *)sta.sta.ssid, cfg->sta_ssid, sizeof(sta.sta.ssid));
        strlcpy((char *)sta.sta.password, cfg->sta_pass, sizeof(sta.sta.password));
        sta.sta.threshold.authmode = cfg->sta_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        sta.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        sta.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.ap_ssid, cfg->ap_ssid, sizeof(s_st.ap_ssid));
    strlcpy(s_st.sta_ssid, s_sta_enabled ? cfg->sta_ssid : "", sizeof(s_st.sta_ssid));
    s_st.ap_ip = net_plan_ap_ip(subnet);
    s_st.sta_state = s_sta_enabled ? STA_CONNECTING : STA_OFF;
    xSemaphoreGive(s_lock);

    ESP_ERROR_CHECK(esp_wifi_start());
    return ESP_OK;
}

void wifi_mgr_get_status(wifi_status_t *out)
{
    wifi_sta_list_t list;
    uint8_t clients = esp_wifi_ap_get_sta_list(&list) == ESP_OK ? (uint8_t)list.num : 0;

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

esp_err_t wifi_mgr_scan(wifi_scan_entry_t *out, uint16_t max, uint16_t *found)
{
    *found = 0;
    if (!s_sta_netif) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_scanning = true;
    if (s_st.sta_state != STA_CONNECTED) {
        esp_timer_stop(s_retry_timer);
        esp_wifi_disconnect();   // a pending connect attempt blocks scanning
    }
    const wifi_scan_config_t sc = { .show_hidden = false };
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    s_scanning = false;
    if (s_sta_enabled && s_st.sta_state != STA_CONNECTED) {
        esp_timer_start_once(s_retry_timer, (uint64_t)RETRY_MIN_MS * 1000);
    }
    if (err != ESP_OK) {
        return err;
    }

    uint16_t n = max;
    wifi_ap_record_t *recs = calloc(max, sizeof(wifi_ap_record_t));
    if (!recs) {
        esp_wifi_clear_ap_list();
        return ESP_ERR_NO_MEM;
    }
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
    return err;
}
