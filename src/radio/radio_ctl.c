#include "radio_ctl.h"

#include <stdlib.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "radio/duty.h"

static const char *TAG = "radio";

#define EV_DIO0            0x01
#define EV_WAKE            0x02
#define TXQ_LEN            12   // a server turn: up to 8 data frames + POLL + spare
#define LBT_MAX_DEFER_US   1000000     // give up waiting for a free channel after 1 s
#define TX_TIMEOUT_EXTRA_MS 100
#define RADIO_TASK_PRIO    10
#define RADIO_TASK_STACK   4096

typedef struct {
    uint8_t len;
    int64_t not_before_us;
    uint8_t data[LORA_MAX_PAYLOAD];
} tx_item_t;

static SemaphoreHandle_t s_lock;          // protects s_st and the pending reconfiguration
static SemaphoreHandle_t s_reconf_done;
static TaskHandle_t      s_task;
static QueueHandle_t     s_txq;
static radio_status_t    s_st;
static radio_rx_cb_t     s_rx_cb;
// Duty-cycle window in RTC memory: survives software restarts, panics, watchdog resets, OTA
// reboots and rollbacks. A power-on reset (on ESP32 classic also the RESET/EN button) or a
// brownout starts a fresh window. Time continues from the last stored minute, i.e. the time
// the device was rebooting counts as zero (conservative: never under-counts usage).
#define DUTY_RTC_MAGIC 0x44555459u   // "DUTY"
typedef struct {
    uint32_t      magic;
    duty_window_t w;
    uint32_t      crc;
} duty_rtc_t;
static RTC_NOINIT_ATTR duty_rtc_t s_duty_rtc;
#define s_duty (s_duty_rtc.w)          // radio task only
static uint32_t s_time_base_s;         // added to uptime so the window time is continuous
static bool     s_duty_restored;
static bool          s_reconf_req;
static bool          s_reconf_tune;       // temporary parameters (rescue channel), not the config
static app_config_t  s_reconf_cfg;        // lora fields + duty + antenna only are used
static esp_err_t     s_reconf_err;
static app_config_t  s_applied;           // last config applied (secrets cleared)
static volatile bool s_tx_busy;           // a frame is being transmitted
static volatile bool s_tx_pending;        // a frame left the queue and waits (not_before/LBT) or is on air
static volatile int64_t s_tx_end_us;      // end of the last transmission

static tx_item_t        s_item;           // radio task only
static sx127x_packet_t  s_pkt;            // radio task only

static void dio0_isr(void *arg)
{
    BaseType_t woken = pdFALSE;
    if (s_task) {
        xTaskNotifyFromISR(s_task, EV_DIO0, eSetBits, &woken);
    }
    portYIELD_FROM_ISR(woken);
}

static uint32_t now_s(void)
{
    return s_time_base_s + (uint32_t)(esp_timer_get_time() / 1000000);
}

static uint32_t duty_crc(void)
{
    return esp_rom_crc32_le(0, (const uint8_t *)&s_duty_rtc.w, sizeof(s_duty_rtc.w));
}

static void duty_seal(void)
{
    s_duty_rtc.magic = DUTY_RTC_MAGIC;
    s_duty_rtc.crc = duty_crc();
}

static void duty_restore(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    bool warm = r == ESP_RST_SW || r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT ||
                r == ESP_RST_WDT || r == ESP_RST_DEEPSLEEP;
    if (warm && s_duty_rtc.magic == DUTY_RTC_MAGIC && s_duty_rtc.crc == duty_crc() && s_duty_rtc.w.started) {
        s_time_base_s = s_duty_rtc.w.last_min * 60u;
        s_duty_restored = true;
    } else {
        duty_reset(&s_duty_rtc.w);
        s_time_base_s = 0;
        s_duty_restored = false;
    }
    duty_seal();
}

// Programs the chip and the TX gates. Caller: init (before the task) or the radio task.
static esp_err_t configure(const app_config_t *cfg)
{
    esp_err_t err = sx127x_configure(&cfg->lora);
    uint8_t duty;
    config_effective_duty(cfg, &duty);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    sx127x_get_info(&s_st.chip);
    s_st.last_err = err;
    s_st.tx_enabled = cfg->antenna_ok;
    if (err == ESP_OK) {
        s_st.profile = cfg->lora_profile;
        s_st.params = cfg->lora;
        s_st.duty_limit = duty;
        uint32_t b = duty_budget_us(duty);
        s_st.stats.duty_budget_ms = b == UINT32_MAX ? UINT32_MAX : b / 1000;
    }
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "profile %s: %.3f MHz SF%u BW%lu CR4/%u pre %u sync 0x%02X %d dBm%s, raw %lu bit/s, TX %s",
                 lora_profile_name(cfg->lora_profile), cfg->lora.freq_hz / 1e6, cfg->lora.sf,
                 (unsigned long)lora_bw_hz(cfg->lora.bw), cfg->lora.cr, cfg->lora.preamble,
                 cfg->lora.sync_word, cfg->lora.power_dbm, cfg->lora.high_power ? " HIGH" : "",
                 (unsigned long)lora_raw_bitrate_bps(&cfg->lora),
                 cfg->antenna_ok ? "enabled" : "DISABLED (antenna not confirmed)");
    } else {
        ESP_LOGE(TAG, "radio configure failed: %s", esp_err_to_name(err));
    }
    return err;
}

static void stat_update_duty(void)
{
    uint32_t used = duty_used_us(&s_duty, now_s());
    duty_seal();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_st.stats.duty_used_ms = used / 1000;
    xSemaphoreGive(s_lock);
}

static void handle_irq(void)
{
    uint8_t flags = sx127x_take_irq_flags();
    if (!(flags & SX127X_IRQ_RX_DONE)) {
        return;
    }
    if (flags & SX127X_IRQ_CRC_ERROR) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.stats.rx_crc_err++;
        xSemaphoreGive(s_lock);
        return;
    }
    if (sx127x_read_packet(&s_pkt) != ESP_OK) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_pkt.crc_on) {
        s_st.stats.rx_no_crc++;
    } else {
        s_st.stats.rx_frames++;
        s_st.stats.rx_bytes += s_pkt.len;
    }
    radio_rx_cb_t cb = s_rx_cb;
    xSemaphoreGive(s_lock);
    if (s_pkt.crc_on && cb) {
        cb(s_pkt.data, s_pkt.len, s_pkt.rssi_dbm, s_pkt.snr_q4);
    }
}

static void transmit(const tx_item_t *it, uint32_t airtime_us)
{
    s_tx_busy = true;
    if (sx127x_start_tx(it->data, it->len) != ESP_OK) {
        s_tx_busy = false;
        sx127x_start_rx();
        return;
    }
    const int64_t deadline = esp_timer_get_time() + airtime_us + TX_TIMEOUT_EXTRA_MS * 1000LL;
    bool done = false;
    while (!done && esp_timer_get_time() < deadline) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, EV_DIO0, &bits, pdMS_TO_TICKS(5));
        if ((bits & EV_DIO0) || sx127x_dio0_level()) {
            done = (sx127x_take_irq_flags() & SX127X_IRQ_TX_DONE) != 0;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (done) {
        s_st.stats.tx_frames++;
        s_st.stats.tx_bytes += it->len;
        s_st.stats.tx_airtime_us += airtime_us;
    } else {
        s_st.stats.tx_timeout++;
    }
    xSemaphoreGive(s_lock);
    if (done) {
        duty_add(&s_duty, now_s(), airtime_us);
        duty_seal();
    } else {
        ESP_LOGW(TAG, "TxDone timeout (%u B)", it->len);
    }
    sx127x_start_rx();
    s_tx_end_us = esp_timer_get_time();
    s_tx_busy = false;
    stat_update_duty();
}

static void radio_task(void *arg)
{
    sx127x_start_rx();
    bool have_item = false;
    s_tx_pending = false;
    int64_t defer_start = 0;
    int64_t last_duty_update = 0;

    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(have_item ? 2 : 20));

        if (s_reconf_req) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            app_config_t c = s_reconf_cfg;
            bool tune = s_reconf_tune;
            s_reconf_req = false;
            xSemaphoreGive(s_lock);
            s_reconf_err = configure(&c);
            if (!tune && s_reconf_err == ESP_OK) {
                s_applied = c;
            }
            if (s_reconf_err == ESP_OK) {
                sx127x_start_rx();
            }
            xSemaphoreGive(s_reconf_done);
        }

        if ((bits & EV_DIO0) || sx127x_dio0_level()) {
            handle_irq();
        }

        if (!have_item && xQueueReceive(s_txq, &s_item, 0) == pdTRUE) {
            have_item = true;
            s_tx_pending = true;
            defer_start = 0;
        }
        if (have_item) {
            const int64_t now = esp_timer_get_time();
            if (now < s_item.not_before_us) {
                continue;
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            bool tx_enabled = s_st.tx_enabled && s_st.chip.configured;
            uint8_t duty = s_st.duty_limit;
            lora_params_t p = s_st.params;
            xSemaphoreGive(s_lock);

            if (!tx_enabled) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_st.stats.tx_drop_antenna++;
                xSemaphoreGive(s_lock);
                have_item = false;
                s_tx_pending = false;
                continue;
            }
            if (sx127x_channel_busy() && (defer_start == 0 || now - defer_start < LBT_MAX_DEFER_US)) {
                if (defer_start == 0) {
                    defer_start = now;
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_st.stats.lbt_defer++;
                    xSemaphoreGive(s_lock);
                }
                continue;
            }
            const uint32_t air = lora_airtime_us(&p, s_item.len);
            bool allowed = duty_allows(&s_duty, now_s(), air, duty);
            duty_seal();
            if (!allowed) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_st.stats.tx_drop_duty++;
                xSemaphoreGive(s_lock);
                have_item = false;
                s_tx_pending = false;
                continue;
            }
            transmit(&s_item, air);
            have_item = false;
            s_tx_pending = false;
        }

        const int64_t now = esp_timer_get_time();
        if (now - last_duty_update > 1000000) {
            last_duty_update = now;
            stat_update_duty();
        }
    }
}

esp_err_t radio_ctl_init(const app_config_t *cfg)
{
    s_lock = xSemaphoreCreateMutex();
    s_reconf_done = xSemaphoreCreateBinary();
    s_txq = xQueueCreate(TXQ_LEN, sizeof(tx_item_t));
    if (!s_lock || !s_reconf_done || !s_txq) {
        return ESP_ERR_NO_MEM;
    }
    duty_restore();
    if (s_duty_restored) {
        ESP_LOGI(TAG, "duty-cycle window restored after restart: %lu ms used in the last hour",
                 (unsigned long)(duty_used_us(&s_duty, now_s()) / 1000));
        duty_seal();
    }
    esp_err_t err = sx127x_init();
    if (err != ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        sx127x_get_info(&s_st.chip);
        s_st.last_err = err;
        xSemaphoreGive(s_lock);
        return err;
    }
    err = configure(cfg);
    if (err != ESP_OK) {
        return err;
    }
    s_applied = *cfg;
    memset(s_applied.sta_pass, 0, sizeof(s_applied.sta_pass));
    memset(s_applied.ap_pass, 0, sizeof(s_applied.ap_pass));
    memset(s_applied.net_key, 0, sizeof(s_applied.net_key));
    if (xTaskCreatePinnedToCore(radio_task, "radio", RADIO_TASK_STACK, NULL, RADIO_TASK_PRIO, &s_task, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    err = sx127x_set_dio0_isr(dio0_isr, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DIO0 interrupt unavailable (%s), polling only", esp_err_to_name(err));
    }
    return ESP_OK;
}

esp_err_t radio_ctl_apply(const app_config_t *cfg)
{
    if (!s_task) {
        sx127x_info_t info;
        sx127x_get_info(&info);
        return info.present ? configure(cfg) : ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_reconf_cfg = *cfg;
    memset(s_reconf_cfg.sta_pass, 0, sizeof(s_reconf_cfg.sta_pass));   // secrets are not needed here
    memset(s_reconf_cfg.ap_pass, 0, sizeof(s_reconf_cfg.ap_pass));
    memset(s_reconf_cfg.net_key, 0, sizeof(s_reconf_cfg.net_key));
    s_reconf_tune = false;
    s_reconf_req = true;
    xSemaphoreGive(s_lock);
    xTaskNotify(s_task, EV_WAKE, eSetBits);
    if (xSemaphoreTake(s_reconf_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return s_reconf_err;
}

esp_err_t radio_ctl_tune(const lora_params_t *p)
{
    if (!s_task) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_reconf_cfg = s_applied;
    if (p) {
        s_reconf_cfg.lora = *p;
    }
    s_reconf_tune = p != NULL;
    s_reconf_req = true;
    xSemaphoreGive(s_lock);
    xTaskNotify(s_task, EV_WAKE, eSetBits);
    if (xSemaphoreTake(s_reconf_done, pdMS_TO_TICKS(3000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    return s_reconf_err;
}

bool radio_ctl_rx_signal(void)
{
    return !s_tx_busy && sx127x_channel_busy();   // driver lock serialises SPI access
}

bool radio_ctl_tx_idle(void)
{
    return !s_tx_pending && !s_tx_busy && s_txq && uxQueueMessagesWaiting(s_txq) == 0;
}

int64_t radio_ctl_last_tx_end_us(void)
{
    return s_tx_end_us;
}

bool radio_ctl_wait_idle(uint32_t timeout_ms)
{
    int64_t end = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (esp_timer_get_time() < end) {
        if (radio_ctl_tx_idle()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return false;
}

void radio_ctl_get_applied(lora_params_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_applied.lora;
    xSemaphoreGive(s_lock);
}

void radio_ctl_get_status(radio_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
}

void radio_ctl_set_rx_cb(radio_rx_cb_t cb)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_rx_cb = cb;
    xSemaphoreGive(s_lock);
}

esp_err_t radio_ctl_send(const uint8_t *data, uint8_t len, int64_t not_before_us)
{
    if (!s_task || len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool tx_enabled = s_st.tx_enabled;
    if (!tx_enabled) {
        s_st.stats.tx_drop_antenna++;
    }
    xSemaphoreGive(s_lock);
    if (!tx_enabled) {
        return ESP_ERR_INVALID_STATE;
    }
    // Large item: build it on the heap instead of the caller's stack.
    tx_item_t *it = malloc(sizeof(*it));
    if (!it) {
        return ESP_ERR_NO_MEM;
    }
    it->len = len;
    it->not_before_us = not_before_us;
    memcpy(it->data, data, len);
    BaseType_t ok = xQueueSend(s_txq, it, 0);
    free(it);
    if (ok != pdTRUE) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_st.stats.tx_drop_queue++;
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    xTaskNotify(s_task, EV_WAKE, eSetBits);
    return ESP_OK;
}

uint32_t radio_ctl_airtime_us(uint8_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    lora_params_t p = s_st.params;
    xSemaphoreGive(s_lock);
    return lora_airtime_us(&p, len);
}

uint32_t radio_ctl_duty_budget_ms(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t budget = s_st.stats.duty_budget_ms;
    xSemaphoreGive(s_lock);
    return budget;
}

uint32_t radio_ctl_duty_left_ms(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t used = s_st.stats.duty_used_ms, budget = s_st.stats.duty_budget_ms;
    xSemaphoreGive(s_lock);
    if (budget == UINT32_MAX) {
        return UINT32_MAX;
    }
    return used >= budget ? 0 : budget - used;
}

bool radio_ctl_duty_ok(uint8_t len)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    lora_params_t p = s_st.params;
    uint32_t used = s_st.stats.duty_used_ms, budget = s_st.stats.duty_budget_ms;
    xSemaphoreGive(s_lock);
    if (budget == UINT32_MAX) {
        return true;
    }
    return (uint64_t)used + lora_airtime_us(&p, len) / 1000 <= budget;
}
