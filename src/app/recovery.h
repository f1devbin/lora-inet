#pragma once
// Recovery mode (3 quick RESET presses): for RECOVERY_DURATION_S the management AP is forced
// on and uses this board's own recovery password (also accepted by the web login). Nothing
// else in the configuration is changed. The board reboots into normal mode afterwards.
//
// The recovery password is generated per board (first boot / after a factory reset) and
// stored separately from the configuration, so it is never shared between devices or builds.
// It is shown on the OLED during recovery and by the serial command "appass show".

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define RECOVERY_DURATION_S  600
#define RECOVERY_PASS_LEN    10

esp_err_t   recovery_init(void);           // after nvs init: load or generate the password
void        recovery_start(void);          // enter recovery for RECOVERY_DURATION_S, then reboot
bool        recovery_active(void);
uint32_t    recovery_remaining_s(void);
const char *recovery_password(void);
