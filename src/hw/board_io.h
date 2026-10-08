#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t board_io_init(void);
void      board_led_set(bool on);
// Battery voltage in mV (divider compensated), 0 if ADC unavailable.
// Without a battery the charger output (~4.2 V) is measured.
uint32_t  board_battery_mv(void);
// Li-ion state of charge estimate from the open-circuit-ish voltage; 255 = unknown / no battery.
uint8_t   board_battery_pct(uint32_t mv);
// Non-blocking flash pattern: n short flashes (survey: 1 good, 2 medium, 3 poor).
void      board_led_flash(uint8_t n);
// While a flash pattern runs the heartbeat must not touch the LED.
bool      board_led_busy(void);
