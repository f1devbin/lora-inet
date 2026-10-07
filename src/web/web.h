#pragma once

#include "esp_err.h"

esp_err_t web_start(void);
// Pushes a JSON text to every authenticated WebSocket client (copied, async).
void      web_broadcast(const char *json);
