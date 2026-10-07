#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "radio/lora_params.h"

#define SX127X_EXPECTED_VERSION 0x12   // SX1276/77/78 silicon (RegVersion 0x42)

typedef struct {
    bool     present;      // SPI responds with expected version
    uint8_t  version;
    bool     configured;   // last configure() passed register readback
    uint32_t freq_hz_set;  // frequency actually programmed (after FRF rounding)
} sx127x_info_t;

esp_err_t sx127x_init(void);                          // SPI bus, reset, version check, LoRa standby
esp_err_t sx127x_configure(const lora_params_t *p);   // standby, program + verify by readback
esp_err_t sx127x_standby(void);
esp_err_t sx127x_sleep(void);
void      sx127x_get_info(sx127x_info_t *out);
