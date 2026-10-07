#include "radio_ctl.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "radio";

static SemaphoreHandle_t s_lock;
static radio_status_t    s_st;

esp_err_t radio_ctl_init(const app_config_t *cfg)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = sx127x_init();
    if (err != ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        sx127x_get_info(&s_st.chip);
        s_st.last_err = err;
        xSemaphoreGive(s_lock);
        return err;
    }
    return radio_ctl_apply(cfg);
}

esp_err_t radio_ctl_apply(const app_config_t *cfg)
{
    esp_err_t err = sx127x_configure(&cfg->lora);
    uint8_t duty;
    config_effective_duty(cfg, &duty);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    sx127x_get_info(&s_st.chip);
    s_st.last_err = err;
    if (err == ESP_OK) {
        s_st.profile = cfg->lora_profile;
        s_st.params = cfg->lora;
        s_st.duty_limit = duty;
    }
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "profile %s: %.3f MHz SF%u BW%lu CR4/%u pre %u sync 0x%02X %d dBm%s, raw %lu bit/s",
                 lora_profile_name(cfg->lora_profile), cfg->lora.freq_hz / 1e6, cfg->lora.sf,
                 (unsigned long)lora_bw_hz(cfg->lora.bw), cfg->lora.cr, cfg->lora.preamble,
                 cfg->lora.sync_word, cfg->lora.power_dbm, cfg->lora.high_power ? " HIGH" : "",
                 (unsigned long)lora_raw_bitrate_bps(&cfg->lora));
    } else {
        ESP_LOGE(TAG, "radio configure failed: %s", esp_err_to_name(err));
    }
    return err;
}

void radio_ctl_get_status(radio_status_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
}
