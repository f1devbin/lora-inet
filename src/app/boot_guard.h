#pragma once

#include <stdint.h>

// Recovery without a user button: quick power-on/EN resets in a row.
//   3 quick resets -> recovery mode (10 min, see app/recovery.h)
//   5 quick resets -> factory reset
// Each power-on or EN reset increments a counter in NVS; it is cleared after
// BOOT_GUARD_STABLE_MS of uptime. RTC memory is not used: on ESP32 the EN pin
// performs a full chip reset (reason POWERON), so RTC_NOINIT data is unreliable.

#define BOOT_GUARD_RECOVERY   3
#define BOOT_GUARD_RESETS     5
#define BOOT_GUARD_STABLE_MS  10000

typedef enum {
    BOOT_NORMAL = 0,
    BOOT_RECOVERY,
    BOOT_FACTORY_RESET,   // config already erased when this is returned
} boot_mode_t;

// Call after nvs_flash_init() and before config_load().
// Minimum battery voltage at which quick power-ons count: a dying battery switches the board
// on and off repeatedly and must never trigger recovery or a factory reset.
#define BOOT_GUARD_MIN_MV     3700

// bat_mv: battery voltage measured before Wi-Fi starts (0 = unknown).
boot_mode_t boot_guard_check(uint32_t bat_mv);

// Starts a one-shot timer that clears the counter after the stable period.
void boot_guard_arm_clear(void);
