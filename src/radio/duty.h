#pragma once
// Transmit duty-cycle accounting over a sliding one-hour window (60 one-minute buckets).
// Pure C, no ESP-IDF dependencies (host unit test: tests/host/test_duty.c).

#include <stdbool.h>
#include <stdint.h>

#define DUTY_WINDOW_S   3600u
#define DUTY_BUCKETS    60u

typedef struct {
    uint32_t bucket_us[DUTY_BUCKETS];   // airtime per minute
    uint32_t last_min;                  // minute index of the newest bucket
    bool     started;
} duty_window_t;

void     duty_reset(duty_window_t *w);
// Airtime budget per window for a duty_limit_t value (UINT32_MAX = unlimited).
uint32_t duty_budget_us(uint8_t limit);
void     duty_add(duty_window_t *w, uint32_t now_s, uint32_t airtime_us);
uint32_t duty_used_us(duty_window_t *w, uint32_t now_s);
bool     duty_allows(duty_window_t *w, uint32_t now_s, uint32_t airtime_us, uint8_t limit);
