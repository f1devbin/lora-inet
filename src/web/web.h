#pragma once

#include "esp_err.h"

// HTTP API version (docs/API.md). Fields are only added within a version; removing,
// renaming or changing the meaning of a field bumps it. Clients ignore unknown fields.
#define WEB_API_VERSION 1

esp_err_t web_start(void);
// Pushes a JSON text to every authenticated WebSocket client (copied, async).
void      web_broadcast(const char *json);
// Invalidates every web session (after a password change).
void      web_logout_all(void);
