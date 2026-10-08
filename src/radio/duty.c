#include "duty.h"

#include <string.h>

#include "radio/lora_params.h"

void duty_reset(duty_window_t *w)
{
    memset(w, 0, sizeof(*w));
}

uint32_t duty_budget_us(uint8_t limit)
{
    switch (limit) {
    case DUTY_LIMIT_10: return DUTY_WINDOW_S / 10 * 1000000u;    // 360 s per hour
    case DUTY_LIMIT_1:  return DUTY_WINDOW_S / 100 * 1000000u;   // 36 s per hour
    default:            return UINT32_MAX;
    }
}

// Moves the window to now_s, clearing minutes that passed without traffic.
static void advance(duty_window_t *w, uint32_t now_s)
{
    uint32_t now_min = now_s / 60u;
    if (!w->started) {
        w->started = true;
        w->last_min = now_min;
        return;
    }
    if (now_min <= w->last_min) {
        return;
    }
    uint32_t gap = now_min - w->last_min;
    if (gap >= DUTY_BUCKETS) {
        memset(w->bucket_us, 0, sizeof(w->bucket_us));
    } else {
        for (uint32_t m = w->last_min + 1; m <= now_min; m++) {
            w->bucket_us[m % DUTY_BUCKETS] = 0;
        }
    }
    w->last_min = now_min;
}

void duty_add(duty_window_t *w, uint32_t now_s, uint32_t airtime_us)
{
    advance(w, now_s);
    uint32_t *b = &w->bucket_us[w->last_min % DUTY_BUCKETS];
    *b = (UINT32_MAX - *b < airtime_us) ? UINT32_MAX : *b + airtime_us;
}

uint32_t duty_used_us(duty_window_t *w, uint32_t now_s)
{
    advance(w, now_s);
    uint64_t sum = 0;
    for (uint32_t i = 0; i < DUTY_BUCKETS; i++) {
        sum += w->bucket_us[i];
    }
    return sum > UINT32_MAX ? UINT32_MAX : (uint32_t)sum;
}

bool duty_allows(duty_window_t *w, uint32_t now_s, uint32_t airtime_us, uint8_t limit)
{
    uint32_t budget = duty_budget_us(limit);
    if (budget == UINT32_MAX) {
        return true;
    }
    uint64_t used = duty_used_us(w, now_s);
    return used + airtime_us <= budget;
}
