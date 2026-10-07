#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t board_io_init(void);
void      board_led_set(bool on);
// Battery voltage in mV (divider compensated), 0 if ADC unavailable.
// Without a battery the charger output (~4.2 V) is measured.
uint32_t  board_battery_mv(void);
