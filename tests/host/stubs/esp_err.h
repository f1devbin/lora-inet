#pragma once
// Minimal stand-in for ESP-IDF's esp_err.h for host unit tests.
typedef int esp_err_t;
#define ESP_OK    0
#define ESP_FAIL -1
