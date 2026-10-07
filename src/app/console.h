#pragma once

#include "esp_err.h"

// Line-based serial console on UART0 (115200 baud) — access recovery without the web UI.
//   help                         list commands
//   id                           device ID, role, firmware, mode
//   role show | role set <server|client>        (role set reboots; management AP stays on)
//   ap show                      AP SSID, address, channel, on/off (no password)
//   appass show                  current AP password (recovery password while in recovery)
//   appass set <new>             AP password (8..63), applied after reboot
//   pass show                    generated first-boot password, while still in use
//   pass set <new>               web UI password (8..64), logs out all web sessions
//   config show                  settings without secrets
//   config confirm               confirm pending changes
//   config rollback              restore last known good settings and reboot
//   factory-reset confirm        erase settings and reboot
//   reboot
// USB serial access = physical access (same trust as the OLED). Passwords are printed only
// by the explicit "show" commands, never in the log. Replies start with "OK " or "ERROR ".
esp_err_t console_start(void);
