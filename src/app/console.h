#pragma once

#include "esp_err.h"

// Minimal line-based serial console on UART0 (115200 baud). Commands:
//   help                 list commands
//   pass show            show the generated first-boot password while it is still in use
//   pass set <new>       set the web UI password (8..64 chars), logs out all web sessions
//   appass set <new>     set the Wi-Fi AP password (8..63 chars), applied after reboot
//   id                   device ID, role, firmware
//   reboot               restart the board
// USB serial access means physical access to the board — the same trust level as the OLED,
// so passwords can be shown/set here (boards with a broken display). Nothing is echoed and
// passwords never appear in the log unless explicitly requested with "pass show".
// Replies start with "OK " or "ERROR " so scripts (tools/set_password.py) can check them.
esp_err_t console_start(void);
