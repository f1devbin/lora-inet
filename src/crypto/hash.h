#pragma once
// SHA-256 based primitives on top of the PSA Crypto API (ESP-IDF 6 / Mbed TLS 4).
// HMAC and PBKDF2 are built from psa_hash_*: they need only SHA-256 to be enabled
// in the crypto configuration, nothing else.

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define CRYPTO_SHA256_LEN 32

esp_err_t crypto_sha256(const void *data, size_t len, uint8_t out[CRYPTO_SHA256_LEN]);

esp_err_t crypto_hmac_sha256(const uint8_t *key, size_t key_len,
                             const uint8_t *data, size_t data_len,
                             uint8_t out[CRYPTO_SHA256_LEN]);

// Known-answer test (PBKDF2 vectors incl. multi-block and multi-iteration). ESP_OK if all match.
esp_err_t crypto_selftest(void);

// PBKDF2-HMAC-SHA256 (RFC 8018), any output length.
esp_err_t crypto_pbkdf2_sha256(const uint8_t *password, size_t password_len,
                               const uint8_t *salt, size_t salt_len,
                               uint32_t iterations, uint8_t *out, size_t out_len);
