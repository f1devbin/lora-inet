// Example of local build settings. Copy to src/config_local.h (ignored by git) and edit.
// Never commit real passwords: this file is only a template.
#pragma once

// Fixed first-boot password for your own builds (8..32 characters).
// Used instead of a random one when a device starts with empty config:
// first install with an erased flash, or after a factory reset.
// It is used for both the Wi-Fi AP and the web UI until changed.
// #define LGW_DEFAULT_PASS "change-me-123"
