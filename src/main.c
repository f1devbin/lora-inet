#include <stdio.h>
#include <string.h>

#include "app/boot_guard.h"
#include "app/config.h"
#include "app/console.h"
#include "app/health.h"
#include "app/recovery.h"
#include "app/safe_apply.h"
#include "app/status.h"
#include "app/version.h"
#include "crypto/hash.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hw/board_io.h"
#include "hw/oled.h"
#include "link/link.h"
#include "net/net_plan.h"
#include "net/wifi_mgr.h"
#include "radio/radio_ctl.h"
#include "web/web.h"

static const char *TAG = "main";

static const char *role_name(uint8_t role)
{
    switch (role) {
    case ROLE_SERVER: return "SERVER";
    case ROLE_RELAY:  return "RELAY";
    default:          return "CLIENT";
    }
}

static void log_startup(const app_config_t *cfg)
{
    dev_status_t st;
    status_collect(&st);
    const radio_status_t *r = &st.radio;

    ESP_LOGI(TAG, "==================== %s %s ====================", FW_NAME, FW_VERSION);
    ESP_LOGI(TAG, "Device ID : %s (base eFuse MAC)%s%s", config_device_id(),
             cfg->name[0] ? "  name " : "", cfg->name);
    ESP_LOGI(TAG, "Role      : %s%s", role_name(cfg->role), cfg->setup_done ? "" : "  (setup wizard pending)");
    ESP_LOGI(TAG, "Reset     : %s", status_reset_reason());
    ESP_LOGI(TAG, "Config    : %s", config_load_note());
    if (st.wifi.ap_on) {
        ESP_LOGI(TAG, "AP        : %s  web http://" NET_MGMT_IP_STR "/  (captive portal)", st.wifi.ap_ssid);
    } else {
        ESP_LOGW(TAG, "AP        : management AP OFF (setting); web only via uplink IP");
    }
    if (cfg->role == ROLE_SERVER) {
        ESP_LOGI(TAG, "STA       : %s", cfg->sta_ssid[0] ? cfg->sta_ssid : "(uplink not configured)");
    } else {
        ESP_LOGI(TAG, "STA       : off (%s)", role_name(cfg->role));
    }
    if (r->chip.present) {
        ESP_LOGI(TAG, "Radio     : SX127x v0x%02X, %s, %.3f MHz SF%u BW%lu CR4/%u %d dBm, %s",
                 r->chip.version, lora_profile_name(r->profile), r->params.freq_hz / 1e6, r->params.sf,
                 (unsigned long)lora_bw_hz(r->params.bw), r->params.cr, r->params.power_dbm,
                 r->chip.configured ? "configured" : "CONFIG FAILED");
    } else {
        ESP_LOGE(TAG, "Radio     : NOT FOUND (RegVersion 0x%02X)", r->chip.version);
    }
    ESP_LOGI(TAG, "LoRa TX   : %s; BEACON every %u s, keepalive PING every %u s (SERVER)",
             cfg->antenna_ok ? "enabled" : "DISABLED until the antenna is confirmed (web LoRa page / 'antenna yes')",
             cfg->beacon_interval_s, cfg->ping_interval_s);
    ESP_LOGI(TAG, "Tunnel    : not implemented (stage 8)");
    ESP_LOGI(TAG, "Web pass  : %s", cfg->web_pass_is_default ? "generated (shown on OLED; serial: 'pass show')" : "set by user");
    if (st.recovery) {
        ESP_LOGW(TAG, "RECOVERY  : %lus left; AP/web password = recovery password (serial: 'appass show')",
                 (unsigned long)st.recovery_remaining_s);
    }
    if (st.apply_pending) {
        ESP_LOGW(TAG, "Pending   : unconfirmed change, rollback in %lus ('config confirm' / 'config rollback')",
                 (unsigned long)st.apply_remaining_s);
    }
    ESP_LOGI(TAG, "Heap      : free %lu, largest block %lu", (unsigned long)st.heap_free,
             (unsigned long)st.heap_largest);
}

static void oled_render(const dev_status_t *st, const app_config_t *cfg)
{
    char line[OLED_COLS + 1];
    oled_clear();

    if (st->recovery) {
        uint32_t s = st->recovery_remaining_s;
        snprintf(line, sizeof(line), "RECOVERY %02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
        oled_text(0, 0, line, 1);
        oled_invert_row(0);
        snprintf(line, sizeof(line), "%.21s", st->wifi.ap_ssid);
        oled_text(2, 0, line, 1);
        oled_text(3, 0, NET_MGMT_IP_STR, 1);
        oled_text(5, 0, "AP+web password:", 1);
        snprintf(line, sizeof(line), "%.21s", recovery_password());
        oled_text(6, 0, line, 1);
        oled_invert_row(6);
        oled_flush();
        return;
    }

    snprintf(line, sizeof(line), "%s %s", st->role == ROLE_SERVER ? "SRV" : "CLI", config_short_id());
    oled_text(0, 0, line, 2);

    if (st->apply_pending) {
        uint32_t s = st->apply_remaining_s;
        snprintf(line, sizeof(line), "CONFIRM %02lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
        oled_text(2, 0, line, 1);
        oled_invert_row(2);
    } else if (st->wifi.ap_on) {
        oled_text(2, 0, NET_MGMT_IP_STR, 1);
    } else {
        oled_text(2, 0, "AP off", 1);
    }

    const radio_status_t *r = &st->radio;
    if (!r->chip.present) {
        oled_text(3, 0, "LoRa: NOT FOUND", 1);
    } else {
        snprintf(line, sizeof(line), "%.4s %.2f %ddBm", lora_profile_name(r->profile),
                 r->params.freq_hz / 1e6, r->params.power_dbm);
        oled_text(3, 0, line, 1);
    }
    link_neigh_t peer;
    if (!st->antenna_ok) {
        oled_text(4, 0, "TX OFF: antenna?", 1);
        oled_invert_row(4);
    } else if (link_peer(&peer)) {
        snprintf(line, sizeof(line), "%.6s %d %.1f", peer.name, peer.rssi, peer.snr);
        oled_text(4, 0, line, 1);
    } else {
        oled_text(4, 0, "Peer: --", 1);
    }

    if (st->role == ROLE_SERVER) {
        static const char *const names[] = { "off", "conn..", "ok", "fail" };
        if (st->wifi.uplink_subnet_conflict) {
            snprintf(line, sizeof(line), "Up: SUBNET CONFLICT");
        } else if (st->wifi.sta_state == STA_CONNECTED) {
            snprintf(line, sizeof(line), "Up: ok %ddBm", st->wifi.sta_rssi);
        } else {
            snprintf(line, sizeof(line), "Up: %s", names[st->wifi.sta_state]);
        }
    } else {
        snprintf(line, sizeof(line), "WiFi clients: %u", st->wifi.ap_clients);
    }
    oled_text(5, 0, line, 1);

    // Default password: needed for the first login, visible only with physical access.
    bool show_pass = cfg->default_pass[0] &&
                     (cfg->web_pass_is_default || strcmp(cfg->ap_pass, cfg->default_pass) == 0);
    if (show_pass) {
        oled_text(6, 0, "Password:", 1);
        snprintf(line, sizeof(line), "%.21s", cfg->default_pass);
        oled_text(7, 0, line, 1);
        oled_invert_row(7);
    } else {
        if (st->bat_mv >= 2500 && st->bat_mv < 4300) {
            snprintf(line, sizeof(line), "Bat %.2fV  %lus", st->bat_mv / 1000.0, (unsigned long)st->uptime_s);
        } else {
            snprintf(line, sizeof(line), "Up %lus", (unsigned long)st->uptime_s);
        }
        oled_text(7, 0, line, 1);
    }
    oled_flush();
}

static void status_task(void *arg)
{
    uint32_t tick = 0;
    for (;;) {
        dev_status_t st;
        app_config_t cfg;
        status_collect(&st);
        config_get(&cfg);

        // Heartbeat 0.5 Hz; fast blink in recovery or while a change awaits confirmation.
        board_led_set((st.recovery || st.apply_pending) ? true : tick % 2 == 0);
        if (oled_present()) {
            oled_render(&st, &cfg);
        }
        memset(&cfg, 0, sizeof(cfg));

        cJSON *j = status_to_json(&st);
        if (j) {
            char *txt = cJSON_PrintUnformatted(j);
            cJSON_Delete(j);
            if (txt) {
                web_broadcast(txt);
                cJSON_free(txt);
            }
        }
        tick++;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void app_main(void)
{
    bool crypto_ok = crypto_selftest() == ESP_OK;
    if (!crypto_ok) {
        ESP_LOGE(TAG, "crypto self-test FAILED");
    }
    health_set(HEALTH_CRYPTO, crypto_ok);
    ESP_ERROR_CHECK(config_storage_init());
    boot_mode_t mode = boot_guard_check();
    // After boot_guard: a factory reset erases the recovery password, a new one is generated here.
    if (recovery_init() != ESP_OK) {
        ESP_LOGE(TAG, "recovery password unavailable");
    }
    ESP_ERROR_CHECK(config_load());
    health_set(HEALTH_CONFIG, true);
    if (mode == BOOT_FACTORY_RESET) {
        ESP_LOGW(TAG, "factory defaults loaded after quick-reset sequence");
    }
    if (mode == BOOT_RECOVERY) {
        // Recovery changes nothing in the config; a pending change waits until the next normal boot.
        recovery_start();
    } else {
        safe_apply_boot();
    }

    ESP_ERROR_CHECK(board_io_init());
    if (oled_init() == ESP_OK) {
        oled_text(0, 0, "LoRaGW", 2);
        oled_text(3, 0, mode == BOOT_FACTORY_RESET ? "FACTORY RESET"
                        : mode == BOOT_RECOVERY   ? "RECOVERY" : "booting...", 1);
        oled_flush();
    }

    app_config_t cfg;
    config_get(&cfg);

    // Radio failure must not block the management AP (failsafe).
    health_set(HEALTH_RADIO, radio_ctl_init(&cfg) == ESP_OK);
    link_start();

    bool rec = recovery_active();
    ESP_ERROR_CHECK(wifi_mgr_start(&cfg, rec ? recovery_password() : NULL, rec));
    health_set(HEALTH_WIFI_AP, true);
    status_init();
    bool web_ok = web_start() == ESP_OK;
    if (!web_ok) {
        ESP_LOGE(TAG, "web UI failed to start");
    }
    health_set(HEALTH_WEB, web_ok);

    if (console_start() != ESP_OK) {
        ESP_LOGE(TAG, "serial console failed to start");
    }
    log_startup(&cfg);
    memset(&cfg, 0, sizeof(cfg));

    boot_guard_arm_clear();
    // OTA rollback protection: a pending image is confirmed only after a stable self-check.
    health_start();

    xTaskCreate(status_task, "status", 4096, NULL, 3, NULL);
}
