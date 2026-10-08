#include "survey.h"

#include <string.h>

#include "app/survey_log.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hw/board_io.h"
#include "link/frame.h"
#include "link/link.h"
#include "radio/radio_ctl.h"

static const char *TAG = "survey";

#define TICK_MS          100
#define NO_LINK_FACTOR   3

static SemaphoreHandle_t s_lock;
static survey_state_t    s_st;
static uint32_t          s_win_bits;    // 1 = answered, newest in bit 0
static uint8_t           s_win_n;
static int64_t           s_last_reply_us;
static uint8_t           s_sf = 7;
static int8_t            s_power;
static uint8_t           s_profile;
static uint8_t           s_bat = 0xFF;   // cached: the ADC is too slow for the radio callbacks

uint8_t survey_level(float snr_db, uint8_t sf)
{
    // Demodulator floor: SF7 -7.5 dB ... SF12 -20 dB (2.5 dB per SF step).
    float floor_db = -7.5f - 2.5f * (float)(sf > 7 ? sf - 7 : 0);
    float m = snr_db - floor_db;
    return m >= 15 ? 5 : m >= 10 ? 4 : m >= 6 ? 3 : m >= 3 ? 2 : m >= 0 ? 1 : 0;
}

static void win_push(bool ok)
{
    s_win_bits = (s_win_bits << 1) | (ok ? 1u : 0u);
    if (s_win_n < SURVEY_LOSS_WINDOW) {
        s_win_n++;
    }
    uint32_t mask = (1u << s_win_n) - 1u;
    int got = __builtin_popcount(s_win_bits & mask);
    s_st.loss_pct = (int)((s_win_n - got) * 100 / s_win_n);
}

static uint8_t battery(void)
{
    return s_bat;
}

static void base_rec(survey_rec_t *r, uint8_t kind, const uint8_t mac[6])
{
    memset(r, 0, sizeof(*r));
    r->kind = kind;
    r->profile = s_profile;
    r->power_dbm = s_power;
    r->bat_pct = battery();
    r->rssi_up = 0x7FFF;
    if (mac) {
        r->peer[0] = mac[4];
        r->peer[1] = mac[5];
    }
}

// ---------------------------------------------------------------- link hooks

static void on_pong(const uint8_t mac[6], int16_t rssi, int8_t snr_q4, int16_t r_rssi, int8_t r_snr_q4, uint32_t rtt)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.have_reply = true;
    s_last_reply_us = esp_timer_get_time();
    s_st.rssi_down = rssi;
    s_st.snr_down = snr_q4 / 4.0f;
    s_st.up_valid = r_rssi != 0x7FFF;
    s_st.rssi_up = r_rssi;
    s_st.snr_up = r_snr_q4 / 4.0f;
    s_st.rtt_ms = rtt;
    uint8_t lvl = survey_level(s_st.snr_down, s_sf);
    if (s_st.up_valid) {
        uint8_t up = survey_level(s_st.snr_up, s_sf);
        lvl = up < lvl ? up : lvl;   // the weaker direction limits the link
    }
    s_st.level = lvl;
    s_st.replies++;
    win_push(true);
    xSemaphoreGive(s_lock);

    board_led_flash(lvl >= 4 ? 1 : lvl >= 2 ? 2 : 3);
    survey_rec_t r;
    base_rec(&r, SREC_PING, mac);
    r.rssi_down = rssi;
    r.snr_down_q4 = snr_q4;
    r.rssi_up = r_rssi;
    r.snr_up_q4 = r_snr_q4;
    r.rtt_ms = rtt > 0xFFFF ? 0xFFFF : (uint16_t)rtt;
    r.level = lvl;
    survey_log_add(&r);
}

static void on_lost(const uint8_t mac[6])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.lost++;
    win_push(false);
    xSemaphoreGive(s_lock);
    survey_rec_t r;
    base_rec(&r, SREC_LOST, mac);
    survey_log_add(&r);
}

static void on_ping_rx(const uint8_t mac[6], int16_t rssi, int8_t snr_q4, int16_t r_rssi, int8_t r_snr_q4)
{
    if (!s_st.on || s_st.role != ROLE_SERVER) {
        return;
    }
    survey_rec_t r;
    base_rec(&r, SREC_RX, mac);
    r.rssi_down = rssi;            // how the server heard the client
    r.snr_down_q4 = snr_q4;
    r.rssi_up = r_rssi;            // how the client hears the server (from its PING), may be n/a
    r.snr_up_q4 = r_snr_q4;
    r.level = survey_level(snr_q4 / 4.0f, s_sf);
    survey_log_add(&r);
    board_led_flash(r.level >= 4 ? 1 : r.level >= 2 ? 2 : 3);
}

// ---------------------------------------------------------------- task

static uint32_t effective_interval(uint8_t cfg_s)
{
    uint32_t air = 2 * radio_ctl_airtime_us(32);   // PING + PONG
    uint32_t min_s = (uint32_t)(((uint64_t)air * 100u / SURVEY_AIR_PCT + 999999u) / 1000000u);
    uint32_t s = cfg_s ? cfg_s : CFG_SURVEY_INTERVAL_DEFAULT;
    return s > min_s ? s : min_s;
}

static void survey_task(void *arg)
{
    bool was_on = false;
    int64_t next_ping = 0, next_cfg = 0, next_bat = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        int64_t now = esp_timer_get_time();
        if (now >= next_bat) {
            next_bat = now + 10000000;
            s_bat = board_battery_pct(board_battery_mv());
        }
        if (now >= next_cfg) {
            next_cfg = now + 1000000;
            app_config_t c;
            config_get(&c);
            radio_status_t rs;
            radio_ctl_get_status(&rs);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_st.on = c.survey_on;
            s_st.role = c.role;
            s_st.tx_off = !c.antenna_ok;
            s_st.interval_s = effective_interval(c.survey_interval_s);
            s_sf = rs.params.sf;
            s_power = rs.params.power_dbm;
            s_profile = rs.profile;
            if (s_st.have_reply) {
                s_st.reply_age_s = (uint32_t)((now - s_last_reply_us) / 1000000);
            }
            bool on = s_st.on;
            xSemaphoreGive(s_lock);
            memset(&c, 0, sizeof(c));
            if (on && !was_on) {
                ESP_LOGI(TAG, "survey ON");
                survey_log_start();
                next_ping = now;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_win_bits = 0;
                s_win_n = 0;
                s_st.loss_pct = -1;
                s_st.have_reply = false;
                s_st.pings = s_st.replies = s_st.lost = s_st.skipped = 0;
                xSemaphoreGive(s_lock);
            } else if (!on && was_on) {
                ESP_LOGI(TAG, "survey OFF");
                survey_log_stop();
            }
            was_on = on;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool client = s_st.on && s_st.role == ROLE_CLIENT;
        uint32_t iv = s_st.interval_s;
        s_st.no_link = client && s_st.pings >= NO_LINK_FACTOR &&
                       (!s_st.have_reply || now - s_last_reply_us > (int64_t)NO_LINK_FACTOR * iv * 1000000);
        xSemaphoreGive(s_lock);
        if (!client || now < next_ping) {
            continue;
        }
        next_ping = now + (int64_t)iv * 1000000;

        if (!radio_ctl_duty_ok(32)) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_st.duty_skip = true;
            s_st.skipped++;
            xSemaphoreGive(s_lock);
            survey_rec_t r;
            base_rec(&r, SREC_SKIP, NULL);
            survey_log_add(&r);
            continue;
        }
        bool to_peer = false;
        esp_err_t err = link_survey_ping(&to_peer);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.duty_skip = false;
        if (err == ESP_OK) {
            s_st.pings++;
        }
        xSemaphoreGive(s_lock);
    }
}

void survey_start_task(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_st.loss_pct = -1;
    const link_survey_hooks_t h = { .pong = on_pong, .lost = on_lost, .ping_rx = on_ping_rx };
    link_set_survey_hooks(&h);
    xTaskCreate(survey_task, "survey", 3584, NULL, 4, NULL);
}

void survey_get(survey_state_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    if (s_st.have_reply) {
        out->reply_age_s = (uint32_t)((esp_timer_get_time() - s_last_reply_us) / 1000000);
    }
    xSemaphoreGive(s_lock);
}

bool survey_active(void)
{
    return s_lock && s_st.on;
}

void survey_mark(const char *note)
{
    survey_rec_t r;
    base_rec(&r, SREC_MARK, NULL);
    if (note) {
        strlcpy(r.note, note, sizeof(r.note));
    }
    survey_log_add(&r);
}
