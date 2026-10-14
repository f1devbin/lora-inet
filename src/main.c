#include <stdio.h>
#include <string.h>

#include "app/boot_guard.h"
#include "app/config.h"
#include "app/coredump.h"
#include "app/console.h"
#include "app/health.h"
#include "app/recovery.h"
#include "app/safe_apply.h"
#include "app/status.h"
#include "app/survey.h"
#include "app/survey_log.h"
#include "app/version.h"
#include "crypto/hash.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hw/board_io.h"
#include "hw/oled.h"
#include "hw/sdcard.h"
#include "link/link.h"
#include "link/mac.h"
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
    char bak[96];
    if (config_backup_info(bak, sizeof(bak))) {
        ESP_LOGW(TAG, "Backup    : settings from before a reset are kept (%s); restore in the setup wizard", bak);
    }
    if (config_nvs_rescued()) {
        ESP_LOGW(TAG, "Storage   : raw copy of an unreadable settings storage kept in the survey partition");
    }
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
    ESP_LOGI(TAG, "Survey    : %s, SD card %s", cfg->survey_on ? "ON" : "off", sdcard_mounted() ? "mounted" : "not present");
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

// ---------------------------------------------------------------- survey screens

static void draw_level_bar(int x, int y, uint8_t level)
{
    for (int i = 0; i < 5; i++) {
        int h = 4 + i * 3;   // rising bars
        if (i < level) {
            oled_fill_rect(x + i * 11, y + 16 - h, 9, h, true);
        } else {
            oled_rect(x + i * 11, y + 16 - h, 9, h);
        }
    }
}

static void storage_label(char *out, size_t n)
{
    slog_status_t ls;
    survey_log_get_status(&ls);
    if (ls.backend == SLOG_SD) {
        snprintf(out, n, "SD");
    } else {
        snprintf(out, n, "F%lu", (unsigned long)ls.flash_records);
    }
}

// CLIENT: big numbers of the last answer; first line server->me, second line me->server.
static void oled_survey_client(const dev_status_t *st)
{
    survey_state_t s;
    survey_get(&s);
    char line[48], store[12];
    oled_clear();
    storage_label(store, sizeof(store));
    if (s.tx_off) {
        oled_big(0, 0, "TX OFF", 3);
        oled_text(4, 0, "antenna not confirmed", 1);
    } else if (s.no_link || !s.have_reply) {
        oled_big(0, 0, s.have_reply ? "NO LINK" : "WAIT..", 3);
        if (s.have_reply) {
            snprintf(line, sizeof(line), "last %lus ago", (unsigned long)s.reply_age_s);
            oled_big(0, 28, line, 1);
        }
        snprintf(line, sizeof(line), "loss %d%%", s.loss_pct < 0 ? 0 : s.loss_pct);
        oled_big(0, 40, line, 2);
    } else {
        snprintf(line, sizeof(line), "%c%d %+.0f", OLED_GLYPH_DOWN, s.rssi_down, s.snr_down);
        oled_big(0, 0, line, 3);
        if (s.up_valid) {
            snprintf(line, sizeof(line), "%c%d %+.0f %d%%", OLED_GLYPH_UP, s.rssi_up, s.snr_up,
                     s.loss_pct < 0 ? 0 : s.loss_pct);
        } else {
            snprintf(line, sizeof(line), "%c--  %d%%", OLED_GLYPH_UP, s.loss_pct < 0 ? 0 : s.loss_pct);
        }
        oled_big(0, 26, line, 2);
        draw_level_bar(0, 44, s.level);
        snprintf(line, sizeof(line), "%lus", (unsigned long)s.reply_age_s);
        oled_big(70, 46, line, 2);
    }
    uint8_t bat = board_battery_pct(st->bat_mv);
    const radio_status_t *r = &st->radio;
    if (s.duty_skip) {
        snprintf(line, sizeof(line), "DUTY LIMIT: skip  %s", store);
    } else if (bat != 255) {
        snprintf(line, sizeof(line), "%.4s %ddBm B%u%% %s", lora_profile_name(r->profile), r->params.power_dbm, bat, store);
    } else {
        snprintf(line, sizeof(line), "%.4s %ddBm USB %s", lora_profile_name(r->profile), r->params.power_dbm, store);
    }
    oled_text(7, 0, line, 1);
    oled_flush();
}

// SERVER: clients two per page (name + age, RSSI/SNR as heard by the server); pages every 4 s.
static void oled_survey_server(const dev_status_t *st, uint32_t tick)
{
    link_neigh_t nb[LINK_NEIGH_MAX];
    int n = link_neighbours(nb, LINK_NEIGH_MAX);
    link_neigh_t cl[LINK_NEIGH_MAX];
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (nb[i].role != ROLE_SERVER) {
            cl[k++] = nb[i];
        }
    }
    char line[24];
    oled_clear();
    if (k == 0) {
        oled_big(0, 0, "NO", 3);
        oled_big(0, 28, "CLIENTS", 3);
        oled_flush();
        return;
    }
    int pages = (k + 1) / 2;
    int page = (int)((tick / 4) % (uint32_t)pages);
    for (int j = 0; j < 2; j++) {
        int i = page * 2 + j;
        if (i >= k) {
            break;
        }
        int y = j * 32;
        snprintf(line, sizeof(line), "%.6s %lus", cl[i].name, (unsigned long)cl[i].age_s);
        oled_big(0, y, line, 2);
        if (!cl[i].online) {
            oled_big(0, y + 16, "NO LINK", 2);
        } else {
            snprintf(line, sizeof(line), "%d %+.0f", cl[i].rssi, cl[i].snr);
            oled_big(0, y + 16, line, 2);
        }
    }
    if (pages > 1) {
        snprintf(line, sizeof(line), "%d/%d", page + 1, pages);
        oled_text(7, 18, line, 1);
    }
    oled_flush();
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
    mac_proto_problem_t pp;
    if (!st->antenna_ok) {
        oled_text(4, 0, "TX OFF: antenna?", 1);
        oled_invert_row(4);
    } else if (mac_proto_problem(&pp)) {
        // Version mismatch instead of silence: "PROTO S3 C2" = server v3, client v2
        if (pp.kind == MAC_PROTO_HEARD) {
            snprintf(line, sizeof(line), "PROTO heard v%u!=v%u", pp.peer_cur, PROTO_VERSION);
        } else if (pp.kind == MAC_PROTO_SERVER_REFUSED) {
            snprintf(line, sizeof(line), "PROTO S v%u C v%u", pp.peer_cur, PROTO_VERSION);
        } else {
            snprintf(line, sizeof(line), "PROTO S v%u C v%u", PROTO_VERSION, pp.peer_cur);
        }
        oled_text(4, 0, line, 1);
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

        // Heartbeat 0.5 Hz (steady on in recovery / pending confirmation). In survey mode the LED
        // only shows the answers (flash patterns).
        if (!cfg.survey_on && !board_led_busy()) {
            board_led_set((st.recovery || st.apply_pending) ? true : tick % 2 == 0);
        }
        if (oled_present()) {
            if (cfg.survey_on && !st.recovery && cfg.role == ROLE_SERVER) {
                oled_survey_server(&st, tick);
            } else if (cfg.survey_on && !st.recovery) {
                oled_survey_client(&st);
            } else {
                oled_render(&st, &cfg);
            }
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
    ESP_ERROR_CHECK(board_io_init());   // battery voltage for the quick-reset guard
    uint32_t boot_bat_mv = board_battery_mv();
    boot_mode_t mode = boot_guard_check(boot_bat_mv);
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

    if (oled_init() == ESP_OK) {
        oled_text(0, 0, "LoRaGW", 2);
        oled_text(3, 0, mode == BOOT_FACTORY_RESET ? "FACTORY RESET"
                        : mode == BOOT_RECOVERY   ? "RECOVERY" : "booting...", 1);
        oled_flush();
    }

    app_config_t cfg;
    config_get(&cfg);

    coredump_init();   // logs a dump left by an earlier crash

    // Radio failure must not block the management AP (failsafe).
    health_set(HEALTH_RADIO, radio_ctl_init(&cfg) == ESP_OK);
    link_start();
    // SD card first (no error without a card), then the journal and the survey task.
    sdcard_init();
    if (survey_log_init() != ESP_OK) {
        ESP_LOGE(TAG, "survey journal unavailable");
    }
    survey_start_task();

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

    xTaskCreate(status_task, "status", 6144, NULL, 3, NULL);
}
