#include "status.h"

#include <stdio.h>
#include <string.h>

#include "app/config.h"
#include "app/health.h"
#include "app/recovery.h"
#include "app/safe_apply.h"
#include "net/dns_server.h"
#include "net/net_plan.h"
#include "app/version.h"
#include "esp_heap_caps.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "hw/board_io.h"

#define BAT_REFRESH_US (10 * 1000000LL)

static uint32_t s_bat_mv;
static int64_t  s_bat_ts = -BAT_REFRESH_US;

static const char *const s_sta_names[] = { "off", "connecting", "connected", "failed" };
static const char *const s_duty_names[] = { "off", "10%", "1%" };

void status_init(void)
{
    s_bat_mv = board_battery_mv();
    s_bat_ts = esp_timer_get_time();
}

const char *status_reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power-on / EN";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    default:                return "other";
    }
}

void status_collect(dev_status_t *out)
{
    memset(out, 0, sizeof(*out));
    int64_t now = esp_timer_get_time();
    if (now - s_bat_ts >= BAT_REFRESH_US) {
        s_bat_mv = board_battery_mv();
        s_bat_ts = now;
    }
    app_config_t cfg;
    config_get(&cfg);

    out->uptime_s = (uint64_t)(now / 1000000);
    out->heap_free = esp_get_free_heap_size();
    out->heap_min = esp_get_minimum_free_heap_size();
    out->heap_largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    out->bat_mv = s_bat_mv;
    out->role = cfg.role;
    out->pass_default = cfg.web_pass_is_default;
    out->setup_done = cfg.setup_done;
    strlcpy(out->name, cfg.name, sizeof(out->name));
    out->apply_pending = safe_apply_pending(&out->apply_remaining_s);
    out->apply_lkg = safe_apply_has_lkg();
    out->recovery = recovery_active();
    out->recovery_remaining_s = recovery_remaining_s();
    out->dns_queries = dns_server_queries();
    wifi_mgr_get_status(&out->wifi);
    radio_ctl_get_status(&out->radio);
    memset(&cfg, 0, sizeof(cfg));
}

static void add_ip(cJSON *obj, const char *key, uint32_t addr)
{
    char buf[16];
    esp_ip4_addr_t ip = { .addr = addr };
    snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip));
    cJSON_AddStringToObject(obj, key, addr ? buf : "");
}

cJSON *status_to_json(const dev_status_t *st)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    uint8_t mac[6];
    char mac_str[18];
    config_mac(mac);
    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    cJSON_AddStringToObject(root, "id", config_device_id());
    cJSON_AddStringToObject(root, "mac", mac_str);
    cJSON_AddStringToObject(root, "role", st->role == ROLE_SERVER ? "SERVER" : "CLIENT");
    cJSON_AddStringToObject(root, "fw", FW_VERSION);
    cJSON_AddNumberToObject(root, "uptime_s", (double)st->uptime_s);
    cJSON_AddNumberToObject(root, "heap_free", st->heap_free);
    cJSON_AddNumberToObject(root, "heap_min", st->heap_min);
    cJSON_AddNumberToObject(root, "heap_largest", st->heap_largest);
    cJSON_AddNumberToObject(root, "bat_mv", st->bat_mv);
    cJSON_AddStringToObject(root, "reset_reason", status_reset_reason());
    cJSON_AddBoolToObject(root, "pass_default", st->pass_default);
    cJSON_AddBoolToObject(root, "setup_done", st->setup_done);
    cJSON_AddStringToObject(root, "name", st->name);
    cJSON_AddStringToObject(root, "mgmt_url", "http://" NET_MGMT_IP_STR "/");
    cJSON_AddStringToObject(root, "health", health_state());
    cJSON *ap = cJSON_AddObjectToObject(root, "apply");
    cJSON_AddBoolToObject(ap, "pending", st->apply_pending);
    cJSON_AddNumberToObject(ap, "remaining_s", st->apply_remaining_s);
    cJSON_AddBoolToObject(ap, "lkg", st->apply_lkg);
    cJSON *rc = cJSON_AddObjectToObject(root, "recovery");
    cJSON_AddBoolToObject(rc, "active", st->recovery);
    cJSON_AddNumberToObject(rc, "remaining_s", st->recovery_remaining_s);

    cJSON *w = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddBoolToObject(w, "ap_on", st->wifi.ap_on);
    cJSON_AddBoolToObject(w, "uplink_conflict", st->wifi.uplink_subnet_conflict);
    cJSON_AddNumberToObject(w, "dns_queries", st->dns_queries);
    cJSON_AddStringToObject(w, "ap_ssid", st->wifi.ap_ssid);
    add_ip(w, "ap_ip", st->wifi.ap_ip);
    cJSON_AddNumberToObject(w, "ap_channel", st->wifi.ap_channel);
    cJSON_AddNumberToObject(w, "ap_clients", st->wifi.ap_clients);
    cJSON_AddStringToObject(w, "sta_state", s_sta_names[st->wifi.sta_state]);
    cJSON_AddStringToObject(w, "sta_ssid", st->wifi.sta_ssid);
    add_ip(w, "sta_ip", st->wifi.sta_ip);
    add_ip(w, "sta_gw", st->wifi.sta_gw);
    add_ip(w, "sta_dns", st->wifi.sta_dns);
    cJSON_AddNumberToObject(w, "sta_rssi", st->wifi.sta_rssi);
    cJSON_AddNumberToObject(w, "sta_reason", st->wifi.sta_disconnect_reason);

    const radio_status_t *r = &st->radio;
    cJSON *l = cJSON_AddObjectToObject(root, "lora");
    cJSON_AddBoolToObject(l, "present", r->chip.present);
    cJSON_AddNumberToObject(l, "version", r->chip.version);
    cJSON_AddBoolToObject(l, "configured", r->chip.configured);
    cJSON_AddStringToObject(l, "error", r->last_err == ESP_OK ? "" : esp_err_to_name(r->last_err));
    cJSON_AddStringToObject(l, "profile", lora_profile_name(r->profile));
    cJSON_AddNumberToObject(l, "freq_hz", r->params.freq_hz);
    cJSON_AddNumberToObject(l, "freq_hz_set", r->chip.freq_hz_set);
    cJSON_AddNumberToObject(l, "sf", r->params.sf);
    cJSON_AddNumberToObject(l, "bw_hz", lora_bw_hz(r->params.bw));
    cJSON_AddNumberToObject(l, "cr", r->params.cr);
    cJSON_AddNumberToObject(l, "sync_word", r->params.sync_word);
    cJSON_AddNumberToObject(l, "preamble", r->params.preamble);
    cJSON_AddNumberToObject(l, "power_dbm", r->params.power_dbm);
    cJSON_AddBoolToObject(l, "high_power", r->params.high_power);
    cJSON_AddStringToObject(l, "duty_limit", s_duty_names[r->duty_limit <= DUTY_LIMIT_1 ? r->duty_limit : 0]);
    if (r->chip.configured) {
        cJSON_AddNumberToObject(l, "raw_bps", lora_raw_bitrate_bps(&r->params));
        cJSON_AddNumberToObject(l, "airtime_255_ms", lora_airtime_us(&r->params, 255) / 1000.0);
    }

    // Link/tunnel state is filled from stage 2 on.
    cJSON *k = cJSON_AddObjectToObject(root, "link");
    cJSON_AddStringToObject(k, "state", "not implemented (stage 2)");
    return root;
}
