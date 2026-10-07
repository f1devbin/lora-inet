#include <stdio.h>
#include <string.h>

#include "app/boot_guard.h"
#include "app/config.h"
#include "app/console.h"
#include "app/health.h"
#include "app/status.h"
#include "app/version.h"
#include "crypto/hash.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hw/board_io.h"
#include "hw/oled.h"
#include "net/wifi_mgr.h"
#include "radio/radio_ctl.h"
#include "web/web.h"

static const char *TAG = "main";

static void log_startup(const app_config_t *cfg)
{
    dev_status_t st;
    status_collect(&st);
    esp_ip4_addr_t ap_ip = { .addr = st.wifi.ap_ip };
    const radio_status_t *r = &st.radio;

    ESP_LOGI(TAG, "==================== %s %s ====================", FW_NAME, FW_VERSION);
    ESP_LOGI(TAG, "Device ID : %s (base eFuse MAC)", config_device_id());
    ESP_LOGI(TAG, "Role      : %s", cfg->role == ROLE_SERVER ? "SERVER" : "CLIENT");
    ESP_LOGI(TAG, "Reset     : %s", status_reset_reason());
    ESP_LOGI(TAG, "Config    : %s", config_load_note());
    ESP_LOGI(TAG, "AP        : %s  web http://" IPSTR "/", cfg->ap_ssid, IP2STR(&ap_ip));
    if (cfg->role == ROLE_SERVER) {
        ESP_LOGI(TAG, "STA       : %s", cfg->sta_ssid[0] ? cfg->sta_ssid : "(uplink not configured)");
    } else {
        ESP_LOGI(TAG, "STA       : off (CLIENT)");
    }
    if (r->chip.present) {
        ESP_LOGI(TAG, "Radio     : SX127x v0x%02X, %s, %.3f MHz SF%u BW%lu CR4/%u %d dBm, %s",
                 r->chip.version, lora_profile_name(r->profile), r->params.freq_hz / 1e6, r->params.sf,
                 (unsigned long)lora_bw_hz(r->params.bw), r->params.cr, r->params.power_dbm,
                 r->chip.configured ? "configured" : "CONFIG FAILED");
    } else {
        ESP_LOGE(TAG, "Radio     : NOT FOUND (RegVersion 0x%02X)", r->chip.version);
    }
    ESP_LOGI(TAG, "Peer      : none (link layer: stage 2)");
    ESP_LOGI(TAG, "Tunnel    : not implemented (stage 6)");
    ESP_LOGI(TAG, "Web pass  : %s", cfg->web_pass_is_default ? "generated (shown on OLED; serial: 'pass show')" : "set by user");
    ESP_LOGI(TAG, "Heap      : free %lu, largest block %lu", (unsigned long)st.heap_free,
             (unsigned long)st.heap_largest);
}

static void oled_render(const dev_status_t *st, const app_config_t *cfg, uint32_t tick)
{
    char line[OLED_COLS + 1];
    oled_clear();

    snprintf(line, sizeof(line), "%s %s", st->role == ROLE_SERVER ? "SRV" : "CLI", config_short_id());
    oled_text(0, 0, line, 2);

    esp_ip4_addr_t ip = { .addr = st->wifi.ap_ip };
    snprintf(line, sizeof(line), IPSTR, IP2STR(&ip));
    oled_text(2, 0, line, 1);

    const radio_status_t *r = &st->radio;
    if (!r->chip.present) {
        oled_text(3, 0, "LoRa: NOT FOUND", 1);
    } else {
        snprintf(line, sizeof(line), "%.4s %.2f %ddBm", lora_profile_name(r->profile),
                 r->params.freq_hz / 1e6, r->params.power_dbm);
        oled_text(3, 0, line, 1);
    }
    oled_text(4, 0, "Peer: --", 1);

    if (st->role == ROLE_SERVER) {
        static const char *const names[] = { "off", "conn..", "ok", "fail" };
        if (st->wifi.sta_state == STA_CONNECTED) {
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
        // Up to 21 characters fit one line; longer own passwords are shown truncated.
        oled_text(6, 0, "Password:", 1);
        snprintf(line, sizeof(line), "%.21s", cfg->default_pass);
        oled_text(7, 0, line, 1);
        oled_invert_row(7);
    } else {
        if (st->bat_mv >= 2500 && st->bat_mv < 4300) {
            snprintf(line, sizeof(line), "Bat %.2fV  %lus", st->bat_mv / 1000.0, (unsigned long)(tick % 100000));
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

        board_led_set(tick % 2 == 0);   // 0.5 Hz heartbeat
        if (oled_present()) {
            oled_render(&st, &cfg, (uint32_t)st.uptime_s);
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
    bool reset_done = boot_guard_check();
    ESP_ERROR_CHECK(config_load());
    health_set(HEALTH_CONFIG, true);
    if (reset_done) {
        ESP_LOGW(TAG, "factory defaults loaded after quick-reset sequence");
    }

    ESP_ERROR_CHECK(board_io_init());
    if (oled_init() == ESP_OK) {
        oled_text(0, 0, "LoRaGW", 2);
        oled_text(3, 0, reset_done ? "FACTORY RESET" : "booting...", 1);
        oled_flush();
    }

    app_config_t cfg;
    config_get(&cfg);

    // Radio failure must not block the management AP (failsafe).
    health_set(HEALTH_RADIO, radio_ctl_init(&cfg) == ESP_OK);

    ESP_ERROR_CHECK(wifi_mgr_start(&cfg));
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
