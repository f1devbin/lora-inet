#include "board_io.h"

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "hw/board.h"

static const char *TAG = "board_io";

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t         s_cali;
static bool                      s_adc_ok;

#define BAT_ADC_CHANNEL ADC_CHANNEL_7   // GPIO35
#define BAT_SAMPLES     16

esp_err_t board_io_init(void)
{
    const gpio_config_t led = {
        .pin_bit_mask = 1ULL << PIN_LED,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&led));
    gpio_set_level(PIN_LED, 0);

    const adc_oneshot_unit_init_cfg_t unit = { .unit_id = ADC_UNIT_1 };
    esp_err_t err = adc_oneshot_new_unit(&unit, &s_adc);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC unit init failed: %s", esp_err_to_name(err));
        return ESP_OK;   // battery reading is optional
    }
    const adc_oneshot_chan_cfg_t chan = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    err = adc_oneshot_config_channel(s_adc, BAT_ADC_CHANNEL, &chan);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ADC channel config failed: %s", esp_err_to_name(err));
        return ESP_OK;
    }
    const adc_cali_line_fitting_config_t cali = {
        .unit_id = ADC_UNIT_1,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_line_fitting(&cali, &s_cali) != ESP_OK) {
        ESP_LOGW(TAG, "ADC calibration unavailable, battery reading disabled");
        return ESP_OK;
    }
    s_adc_ok = true;
    return ESP_OK;
}

void board_led_set(bool on)
{
    gpio_set_level(PIN_LED, on ? 1 : 0);
}

uint32_t board_battery_mv(void)
{
    if (!s_adc_ok) {
        return 0;
    }
    int sum = 0, n = 0;
    for (int i = 0; i < BAT_SAMPLES; i++) {
        int raw, mv;
        if (adc_oneshot_read(s_adc, BAT_ADC_CHANNEL, &raw) == ESP_OK &&
            adc_cali_raw_to_voltage(s_cali, raw, &mv) == ESP_OK) {
            sum += mv;
            n++;
        }
    }
    return n ? (uint32_t)(sum / n) * BAT_DIVIDER : 0;
}
