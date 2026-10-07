#pragma once
// Post-OTA self-check. With CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE a freshly updated image
// boots in state "pending verify". It is marked valid only after it has run for
// HEALTH_STABLE_MS and every required check passed; otherwise it is marked invalid and
// the bootloader returns to the previous image.

#include <stdbool.h>

#include "esp_err.h"

#define HEALTH_STABLE_MS  30000

typedef enum {
    HEALTH_CONFIG = 0,   // configuration loaded
    HEALTH_CRYPTO,       // crypto self-test passed
    HEALTH_RADIO,        // SX127x present and configured
    HEALTH_WIFI_AP,      // management AP started
    HEALTH_WEB,          // web server started
    HEALTH_COUNT
} health_item_t;

void        health_set(health_item_t item, bool ok);
// Starts the check. If the running image is not pending verification it only logs.
void        health_start(void);
// "valid", "pending (Ns left)", "rolled back" etc. for UI/log.
const char *health_state(void);
