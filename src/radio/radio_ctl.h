#pragma once

#include <stdbool.h>

#include "app/config.h"
#include "esp_err.h"
#include "radio/sx127x.h"

typedef struct {
    sx127x_info_t chip;
    uint8_t       profile;       // lora_profile_t
    lora_params_t params;        // currently programmed
    uint8_t       duty_limit;    // effective (high power forces 1 %)
    esp_err_t     last_err;
} radio_status_t;

esp_err_t radio_ctl_init(const app_config_t *cfg);
esp_err_t radio_ctl_apply(const app_config_t *cfg);   // reprogram radio from config
void      radio_ctl_get_status(radio_status_t *out);
