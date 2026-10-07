#pragma once
// Apply-with-rollback for settings that can cut off access (role, AP SSID/password/channel,
// management AP on/off, radio parameters) — like a router's "confirm within N minutes".
//
// safe_apply_begin() stores the current config as last_known_good (NVS, namespace "apply"),
// writes the new one and marks it pending. The user must confirm within the timeout
// (web "Confirm" or console "config confirm"); otherwise the device restores last_known_good
// and reboots. The pending state survives reboots: the timer restarts after each boot, and
// more than SAFE_APPLY_MAX_BOOTS boots while pending also trigger the rollback.

#include <stdbool.h>
#include <stdint.h>

#include "app/config.h"
#include "esp_err.h"

#define SAFE_APPLY_DEFAULT_S   300
#define SAFE_APPLY_MIN_S       60
#define SAFE_APPLY_MAX_S       1800
#define SAFE_APPLY_MAX_BOOTS   3

// Call once after config_load(). Starts the timer if a change is pending.
void      safe_apply_boot(void);

// Saves the current config as last_known_good, stores `next` and marks it pending.
// Does not reboot; the caller reboots or applies live as needed.
esp_err_t safe_apply_begin(const app_config_t *next, uint32_t timeout_s);

esp_err_t safe_apply_confirm(void);

// Restores last_known_good and reboots. Returns only on error (e.g. nothing stored).
esp_err_t safe_apply_rollback(const char *reason);

bool      safe_apply_pending(uint32_t *remaining_s);
bool      safe_apply_has_lkg(void);
