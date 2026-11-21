#pragma once
// Stage 4 key material: network key derivation, hop tag (AES-CMAC), payload AEAD
// (AES-128-CCM, 8-byte tag) and X25519 for the JOIN handshake. See docs/PROTOCOL.md
// "Keys and encryption". All functions are backed by PSA Crypto (hardware AES on the ESP32).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define CRYPTO_NET_KEY_LEN  32   // network key stored in the config
#define CRYPTO_AES_KEY_LEN  16   // AES-128 key (K_hop, K_join, session keys)
#define CRYPTO_CMAC_LEN     16
#define CRYPTO_HOPTAG_LEN   4    // truncated CMAC in every frame
#define CRYPTO_JOIN_TAG_LEN 8    // truncated CMAC in JOIN_REQ / JOIN_RESP
#define CRYPTO_CCM_TAG_LEN  8
#define CRYPTO_NONCE_LEN    13
#define CRYPTO_X25519_LEN   32
#define CRYPTO_NET_ID_LEN   2

// Keys derived from the network key once, when the config changes.
typedef struct {
    uint16_t net_id;                          // public filter, same derivation as v2
    uint8_t  k_hop[CRYPTO_AES_KEY_LEN];       // hop tag
    uint8_t  k_join[CRYPTO_AES_KEY_LEN];      // JOIN authentication
} crypto_net_keys_t;

// HKDF-SHA256; salt may be NULL/0 (RFC 5869 default).
esp_err_t crypto_hkdf_sha256(const uint8_t *salt, size_t salt_len,
                             const uint8_t *ikm, size_t ikm_len,
                             const uint8_t *info, size_t info_len,
                             uint8_t *out, size_t out_len);

// AES-CMAC over one buffer (16-byte tag).
esp_err_t crypto_cmac(const uint8_t key[CRYPTO_AES_KEY_LEN], const uint8_t *data, size_t len,
                      uint8_t out[CRYPTO_CMAC_LEN]);

// AES-128-CCM with an 8-byte tag. The tag is appended to the ciphertext by
// crypto_ccm_encrypt() and must be included in `in_len` by crypto_ccm_decrypt().
// `out` needs `in_len + CRYPTO_CCM_TAG_LEN` bytes for encryption and `in_len - CRYPTO_CCM_TAG_LEN`
// for decryption (the plaintext is written only when the tag verifies).
esp_err_t crypto_ccm_encrypt(const uint8_t key[CRYPTO_AES_KEY_LEN], const uint8_t nonce[CRYPTO_NONCE_LEN],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *in, size_t in_len,
                             uint8_t *out, size_t out_size, size_t *out_len);
esp_err_t crypto_ccm_decrypt(const uint8_t key[CRYPTO_AES_KEY_LEN], const uint8_t nonce[CRYPTO_NONCE_LEN],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *in, size_t in_len,
                             uint8_t *out, size_t out_size, size_t *out_len);

// X25519 (Montgomery). Raw 32-byte little-endian keys, as in RFC 7748.
esp_err_t crypto_x25519_keypair(uint8_t pub[CRYPTO_X25519_LEN], uint8_t priv[CRYPTO_X25519_LEN]);
// Shared secret from our private key and the peer's public key (all-zero output is rejected).
esp_err_t crypto_x25519(uint8_t out[CRYPTO_X25519_LEN], const uint8_t priv[CRYPTO_X25519_LEN],
                        const uint8_t peer_pub[CRYPTO_X25519_LEN]);

// Derives net_id, K_hop and K_join from the network key. Wipes the intermediate output.
esp_err_t crypto_net_keys(const uint8_t net_key[CRYPTO_NET_KEY_LEN], crypto_net_keys_t *out);

// Constant-time comparison (length included by the caller).
bool crypto_equal(const void *a, const void *b, size_t len);

// Known-answer tests: HKDF (RFC 5869), CMAC (NIST), CCM round trip and tamper, X25519 (RFC 7748).
esp_err_t crypto_keys_selftest(void);
