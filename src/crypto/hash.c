#include "hash.h"

#include <string.h>

#include "crypto/keys.h"
#include "psa/crypto.h"

#define SHA256_BLOCK 64

esp_err_t crypto_sha256(const void *data, size_t len, uint8_t out[CRYPTO_SHA256_LEN])
{
    size_t got = 0;
    psa_status_t st = psa_hash_compute(PSA_ALG_SHA_256, data, len, out, CRYPTO_SHA256_LEN, &got);
    return st == PSA_SUCCESS && got == CRYPTO_SHA256_LEN ? ESP_OK : ESP_FAIL;
}

// Precomputed inner/outer pads let PBKDF2 avoid re-deriving them every iteration.
typedef struct {
    uint8_t ipad[SHA256_BLOCK];
    uint8_t opad[SHA256_BLOCK];
} hmac_pads_t;

static esp_err_t hmac_prepare(const uint8_t *key, size_t key_len, hmac_pads_t *p)
{
    uint8_t k[SHA256_BLOCK] = { 0 };
    if (key_len > SHA256_BLOCK) {
        if (crypto_sha256(key, key_len, k) != ESP_OK) {
            return ESP_FAIL;
        }
    } else {
        memcpy(k, key, key_len);
    }
    for (int i = 0; i < SHA256_BLOCK; i++) {
        p->ipad[i] = k[i] ^ 0x36;
        p->opad[i] = k[i] ^ 0x5c;
    }
    memset(k, 0, sizeof(k));
    return ESP_OK;
}

static esp_err_t hash3(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len,
                       const uint8_t *c, size_t c_len, uint8_t out[CRYPTO_SHA256_LEN])
{
    psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
    size_t got = 0;
    psa_status_t st = psa_hash_setup(&op, PSA_ALG_SHA_256);
    if (st == PSA_SUCCESS) st = psa_hash_update(&op, a, a_len);
    if (st == PSA_SUCCESS && b_len) st = psa_hash_update(&op, b, b_len);
    if (st == PSA_SUCCESS && c_len) st = psa_hash_update(&op, c, c_len);
    if (st == PSA_SUCCESS) st = psa_hash_finish(&op, out, CRYPTO_SHA256_LEN, &got);
    if (st != PSA_SUCCESS) {
        psa_hash_abort(&op);
        return ESP_FAIL;
    }
    return ESP_OK;
}

// out may alias d1: the input is fully consumed by the inner hash before out is written.
static esp_err_t hmac_with_pads(const hmac_pads_t *p, const uint8_t *d1, size_t l1,
                                const uint8_t *d2, size_t l2, uint8_t out[CRYPTO_SHA256_LEN])
{
    uint8_t inner[CRYPTO_SHA256_LEN];
    esp_err_t err = hash3(p->ipad, SHA256_BLOCK, d1, l1, d2, l2, inner);
    if (err == ESP_OK) {
        err = hash3(p->opad, SHA256_BLOCK, inner, sizeof(inner), NULL, 0, out);
    }
    memset(inner, 0, sizeof(inner));
    return err;
}

esp_err_t crypto_hmac_sha256(const uint8_t *key, size_t key_len,
                             const uint8_t *data, size_t data_len,
                             uint8_t out[CRYPTO_SHA256_LEN])
{
    hmac_pads_t p;
    esp_err_t err = hmac_prepare(key, key_len, &p);
    if (err == ESP_OK) {
        err = hmac_with_pads(&p, data, data_len, NULL, 0, out);
    }
    memset(&p, 0, sizeof(p));
    return err;
}

esp_err_t crypto_pbkdf2_sha256(const uint8_t *password, size_t password_len,
                               const uint8_t *salt, size_t salt_len,
                               uint32_t iterations, uint8_t *out, size_t out_len)
{
    if (iterations == 0 || out_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    hmac_pads_t p;
    esp_err_t err = hmac_prepare(password, password_len, &p);
    uint8_t u[CRYPTO_SHA256_LEN], t[CRYPTO_SHA256_LEN];

    for (uint32_t block = 1; err == ESP_OK && out_len > 0; block++) {
        const uint8_t be[4] = { (uint8_t)(block >> 24), (uint8_t)(block >> 16), (uint8_t)(block >> 8), (uint8_t)block };
        err = hmac_with_pads(&p, salt, salt_len, be, sizeof(be), u);   // U1 = PRF(P, S || INT(i))
        memcpy(t, u, sizeof(t));
        for (uint32_t i = 1; err == ESP_OK && i < iterations; i++) {
            err = hmac_with_pads(&p, u, sizeof(u), NULL, 0, u);        // Uj = PRF(P, Uj-1)
            for (int k = 0; k < CRYPTO_SHA256_LEN; k++) {
                t[k] ^= u[k];
            }
        }
        size_t n = out_len < sizeof(t) ? out_len : sizeof(t);
        memcpy(out, t, n);
        out += n;
        out_len -= n;
    }
    memset(&p, 0, sizeof(p));
    memset(u, 0, sizeof(u));
    memset(t, 0, sizeof(t));
    return err;
}

esp_err_t crypto_selftest(void)
{
    // RFC 7914 section 11: P="passwd", S="salt", c=1, dkLen=64 (two PBKDF2 blocks)
    static const uint8_t v1[64] = {
        0x55, 0xac, 0x04, 0x6e, 0x56, 0xe3, 0x08, 0x9f, 0xec, 0x16, 0x91, 0xc2, 0x25, 0x44, 0xb6, 0x05,
        0xf9, 0x41, 0x85, 0x21, 0x6d, 0xde, 0x04, 0x65, 0xe6, 0x8b, 0x9d, 0x57, 0xc2, 0x0d, 0xac, 0xbc,
        0x49, 0xca, 0x9c, 0xcc, 0xf1, 0x79, 0xb6, 0x45, 0x99, 0x16, 0x64, 0xb3, 0x9d, 0x77, 0xef, 0x31,
        0x7c, 0x71, 0xb8, 0x45, 0xb1, 0xe3, 0x0b, 0xd5, 0x09, 0x11, 0x20, 0x41, 0xd3, 0xa1, 0x97, 0x83,
    };
    // P="Password", S="NaCl", c=2, dkLen=32 (iteration loop)
    static const uint8_t v2[32] = {
        0x78, 0x97, 0x88, 0x5f, 0x70, 0xbc, 0xe6, 0x3d, 0x18, 0xe0, 0x43, 0xad, 0x11, 0xc3, 0xa4, 0xb7,
        0x1a, 0x32, 0x6b, 0x50, 0xc5, 0xe1, 0x83, 0xd7, 0x40, 0xd8, 0x92, 0x4f, 0x5c, 0x3e, 0xad, 0x46,
    };
    uint8_t out[64];
    if (crypto_pbkdf2_sha256((const uint8_t *)"passwd", 6, (const uint8_t *)"salt", 4, 1, out, 64) != ESP_OK ||
        memcmp(out, v1, 64) != 0) {
        return ESP_FAIL;
    }
    if (crypto_pbkdf2_sha256((const uint8_t *)"Password", 8, (const uint8_t *)"NaCl", 4, 2, out, 32) != ESP_OK ||
        memcmp(out, v2, 32) != 0) {
        return ESP_FAIL;
    }
    // Stage 4 primitives: HKDF, CMAC, AES-CCM, X25519.
    return crypto_keys_selftest();
}
