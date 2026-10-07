#pragma once

#include <stdbool.h>

// Factory reset without a user button: N quick power-on/EN resets in a row.
// Each power-on or EN reset increments a counter in NVS; it is cleared after
// BOOT_GUARD_STABLE_MS of uptime. RTC memory is not used: on ESP32 the EN pin
// performs a full chip reset (reason POWERON), so RTC_NOINIT data is unreliable.

#define BOOT_GUARD_RESETS     5
#define BOOT_GUARD_STABLE_MS  10000

// Call after nvs_flash_init(). Returns true if a factory reset was requested.
bool boot_guard_check(void);

// Starts a one-shot timer that clears the counter after the stable period.
void boot_guard_arm_clear(void);
