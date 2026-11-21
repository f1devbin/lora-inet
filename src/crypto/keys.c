#include "keys.h"

#include <string.h>

#include "crypto/hash.h"
#include "esp_random.h"
#include "psa/crypto.h"

static esp_err_t import_aes(psa_key_id_t *id, const uint8_t key[CRYPTO_AES_KEY_LEN],
                            psa_key_usage_t usage, psa_algorithm_t alg)
{
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, 8 * CRYPTO_AES_KEY_LEN);
    psa_set_key_usage_flags(&attr, usage);
    psa_set_key_algorithm(&attr, alg);
    psa_status_t st = psa_import_key(&attr, key, CRYPTO_AES_KEY_LEN, id);
    psa_reset_key_attributes(&attr);
    return st == PSA_SUCCESS ? ESP_OK : ESP_FAIL;
}

esp_err_t crypto_hkdf_sha256(const uint8_t *salt, size_t salt_len,
                             const uint8_t *ikm, size_t ikm_len,
                             const uint8_t *info, size_t info_len,
                             uint8_t *out, size_t out_len)
{
    if (!ikm || !out || out_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    psa_status_t st = psa_key_derivation_setup(&op, PSA_ALG_HKDF(PSA_ALG_SHA_256));
    if (st == PSA_SUCCESS && salt && salt_len) {
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, salt_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SECRET, ikm, ikm_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_INFO, info, info_len);
    }
    if (st == PSA_SUCCESS) {
        st = psa_key_derivation_output_bytes(&op, out, out_len);
    }
    psa_key_derivation_abort(&op);
    return st == PSA_SUCCESS ? ESP_OK : ESP_FAIL;
}

esp_err_t crypto_cmac(const uint8_t key[CRYPTO_AES_KEY_LEN], const uint8_t *data, size_t len,
                      uint8_t out[CRYPTO_CMAC_LEN])
{
    psa_key_id_t kid;
    if (import_aes(&kid, key, PSA_KEY_USAGE_SIGN_MESSAGE, PSA_ALG_CMAC) != ESP_OK) {
        return ESP_FAIL;
    }
    size_t got = 0;
    psa_status_t st = psa_mac_compute(kid, PSA_ALG_CMAC, data, len, out, CRYPTO_CMAC_LEN, &got);
    psa_destroy_key(kid);
    return st == PSA_SUCCESS && got == CRYPTO_CMAC_LEN ? ESP_OK : ESP_FAIL;
}

esp_err_t crypto_ccm_encrypt(const uint8_t key[CRYPTO_AES_KEY_LEN], const uint8_t nonce[CRYPTO_NONCE_LEN],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *in, size_t in_len,
                             uint8_t *out, size_t out_size, size_t *out_len)
{
    const psa_algorithm_t alg = PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, CRYPTO_CCM_TAG_LEN);
    psa_key_id_t kid;
    if (import_aes(&kid, key, PSA_KEY_USAGE_ENCRYPT, alg) != ESP_OK) {
        return ESP_FAIL;
    }
    size_t got = 0;
    psa_status_t st = psa_aead_encrypt(kid, alg, nonce, CRYPTO_NONCE_LEN, aad, aad_len,
                                       in, in_len, out, out_size, &got);
    psa_destroy_key(kid);
    if (st != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    if (out_len) {
        *out_len = got;
    }
    return ESP_OK;
}

esp_err_t crypto_ccm_decrypt(const uint8_t key[CRYPTO_AES_KEY_LEN], const uint8_t nonce[CRYPTO_NONCE_LEN],
                             const uint8_t *aad, size_t aad_len,
                             const uint8_t *in, size_t in_len,
                             uint8_t *out, size_t out_size, size_t *out_len)
{
    if (in_len < CRYPTO_CCM_TAG_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    const psa_algorithm_t alg = PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, CRYPTO_CCM_TAG_LEN);
    psa_key_id_t kid;
    if (import_aes(&kid, key, PSA_KEY_USAGE_DECRYPT, alg) != ESP_OK) {
        return ESP_FAIL;
    }
    size_t got = 0;
    psa_status_t st = psa_aead_decrypt(kid, alg, nonce, CRYPTO_NONCE_LEN, aad, aad_len,
                                       in, in_len, out, out_size, &got);
    psa_destroy_key(kid);
    if (st != PSA_SUCCESS) {
        return ESP_FAIL;   // includes PSA_ERROR_INVALID_SIGNATURE
    }
    if (out_len) {
        *out_len = got;
    }
    return ESP_OK;
}

static void mont_attrs(psa_key_attributes_t *attr, psa_key_usage_t usage)
{
    psa_key_attributes_t a = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&a, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
    psa_set_key_bits(&a, 255);
    psa_set_key_usage_flags(&a, usage);
    psa_set_key_algorithm(&a, PSA_ALG_ECDH);
    *attr = a;
}

esp_err_t crypto_x25519_keypair(uint8_t pub[CRYPTO_X25519_LEN], uint8_t priv[CRYPTO_X25519_LEN])
{
    psa_key_attributes_t attr;
    mont_attrs(&attr, PSA_KEY_USAGE_DERIVE | PSA_KEY_USAGE_EXPORT);
    psa_key_id_t kid;
    psa_status_t st = psa_generate_key(&attr, &kid);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    size_t got = 0;
    st = psa_export_public_key(kid, pub, CRYPTO_X25519_LEN, &got);
    size_t gp = 0;
    if (st == PSA_SUCCESS) {
        st = psa_export_key(kid, priv, CRYPTO_X25519_LEN, &gp);
    }
    psa_destroy_key(kid);
    return st == PSA_SUCCESS && got == CRYPTO_X25519_LEN && gp == CRYPTO_X25519_LEN ? ESP_OK : ESP_FAIL;
}

esp_err_t crypto_x25519(uint8_t out[CRYPTO_X25519_LEN], const uint8_t priv[CRYPTO_X25519_LEN],
                        const uint8_t peer_pub[CRYPTO_X25519_LEN])
{
    psa_key_attributes_t attr;
    mont_attrs(&attr, PSA_KEY_USAGE_DERIVE);
    psa_key_id_t kid;
    psa_status_t st = psa_import_key(&attr, priv, CRYPTO_X25519_LEN, &kid);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    size_t got = 0;
    st = psa_raw_key_agreement(PSA_ALG_ECDH, kid, peer_pub, CRYPTO_X25519_LEN,
                               out, CRYPTO_X25519_LEN, &got);
    psa_destroy_key(kid);
    if (st != PSA_SUCCESS || got != CRYPTO_X25519_LEN) {
        return ESP_FAIL;
    }
    // X25519 with a small-order peer key yields all zeros; reject it.
    uint8_t acc = 0;
    for (size_t i = 0; i < CRYPTO_X25519_LEN; i++) {
        acc |= out[i];
    }
    return acc ? ESP_OK : ESP_FAIL;
}

// The public network id uses the stage-3 derivation so that v2 and v3 devices still see
// each other's frames (and can report a version mismatch) while the keys differ.
static uint16_t net_id_of(const uint8_t net_key[CRYPTO_NET_KEY_LEN])
{
    static const char label[] = "lora-inet net-id v2";
    uint8_t d[CRYPTO_SHA256_LEN];
    uint16_t id = 0;
    if (crypto_hmac_sha256(net_key, CRYPTO_NET_KEY_LEN, (const uint8_t *)label, sizeof(label) - 1, d) == ESP_OK) {
        id = (uint16_t)((d[0] << 8) | d[1]);
    }
    memset(d, 0, sizeof(d));
    return id;
}

esp_err_t crypto_net_keys(const uint8_t net_key[CRYPTO_NET_KEY_LEN], crypto_net_keys_t *out)
{
    if (!net_key || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    static const uint8_t hop_info[] = "lora-inet hop v3";   // includes NUL? no: sizeof-1
    static const uint8_t join_info[] = "lora-inet join v3";
    uint8_t k[CRYPTO_AES_KEY_LEN];
    memset(out, 0, sizeof(*out));
    if (crypto_hkdf_sha256(NULL, 0, net_key, CRYPTO_NET_KEY_LEN,
                           hop_info, sizeof(hop_info) - 1, k, sizeof(k)) != ESP_OK) {
        return ESP_FAIL;
    }
    memcpy(out->k_hop, k, sizeof(k));
    if (crypto_hkdf_sha256(NULL, 0, net_key, CRYPTO_NET_KEY_LEN,
                           join_info, sizeof(join_info) - 1, k, sizeof(k)) != ESP_OK) {
        memset(out, 0, sizeof(*out));
        return ESP_FAIL;
    }
    memcpy(out->k_join, k, sizeof(k));
    memset(k, 0, sizeof(k));
    out->net_id = net_id_of(net_key);
    return ESP_OK;
}

bool crypto_equal(const void *a, const void *b, size_t len)
{
    const uint8_t *x = a, *y = b;
    uint8_t d = 0;
    for (size_t i = 0; i < len; i++) {
        d |= (uint8_t)(x[i] ^ y[i]);
    }
    return d == 0;
}

// ---------------------------------------------------------------- known-answer tests

static const uint8_t HkdfIk[] = {
    0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
    0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
};
static const uint8_t HkdfSalt[] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c };
static const uint8_t HkdfInfo[] = { 0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9 };
static const uint8_t HkdfOkm[] = {
    0x3c, 0xb2, 0x5f, 0x25, 0xfa, 0xac, 0xd5, 0x7a, 0x90, 0x43, 0x4f, 0x64, 0xd0, 0x36, 0x2f, 0x2a,
    0x2d, 0x2d, 0x0a, 0x90, 0xcf, 0x1a, 0x5a, 0x4c, 0x5d, 0xb0, 0x2d, 0x56, 0xec, 0xc4, 0xc5, 0xbf,
    0x34, 0x00, 0x72, 0x08, 0xd5, 0xb8, 0x87, 0x18, 0x58, 0x65,
};

static int test_hkdf(void)
{
    uint8_t out[sizeof(HkdfOkm)];
    if (crypto_hkdf_sha256(HkdfSalt, sizeof(HkdfSalt), HkdfIk, sizeof(HkdfIk),
                           HkdfInfo, sizeof(HkdfInfo), out, sizeof(out)) != ESP_OK) {
        return -1;
    }
    return memcmp(out, HkdfOkm, sizeof(out)) == 0 ? 0 : -2;
}

static int test_cmac(void)
{
    static const uint8_t key[CRYPTO_AES_KEY_LEN] = {
        0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c,
    };
    static const uint8_t msg[16] = {
        0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
    };
    static const uint8_t tag[CRYPTO_CMAC_LEN] = {
        0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44, 0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c,
    };
    uint8_t out[CRYPTO_CMAC_LEN];
    if (crypto_cmac(key, msg, sizeof(msg), out) != ESP_OK) {
        return -1;
    }
    return crypto_equal(out, tag, sizeof(tag)) ? 0 : -2;
}

static int test_ccm(void)
{
    uint8_t key[CRYPTO_AES_KEY_LEN];
    uint8_t nonce[CRYPTO_NONCE_LEN];
    esp_fill_random(key, sizeof(key));
    esp_fill_random(nonce, sizeof(nonce));
    static const uint8_t aad[] = { 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7 };
    static const uint8_t pt[] = "stage 4 payload test";
    uint8_t ct[sizeof(pt) + CRYPTO_CCM_TAG_LEN];
    uint8_t back[sizeof(pt)];
    size_t ct_len = 0, pt_len = 0;
    if (crypto_ccm_encrypt(key, nonce, aad, sizeof(aad), pt, sizeof(pt), ct, sizeof(ct), &ct_len) != ESP_OK ||
        ct_len != sizeof(pt) + CRYPTO_CCM_TAG_LEN) {
        return -1;
    }
    if (crypto_ccm_decrypt(key, nonce, aad, sizeof(aad), ct, ct_len, back, sizeof(back), &pt_len) != ESP_OK ||
        pt_len != sizeof(pt) || memcmp(back, pt, sizeof(pt)) != 0) {
        return -2;
    }
    ct[0] ^= 0x01;   // any change must be rejected
    if (crypto_ccm_decrypt(key, nonce, aad, sizeof(aad), ct, ct_len, back, sizeof(back), &pt_len) == ESP_OK) {
        return -3;
    }
    return 0;
}

static int test_x25519(void)
{
    static const uint8_t a_priv[CRYPTO_X25519_LEN] = {
        0x77, 0x07, 0x6d, 0x0a, 0x73, 0x18, 0xa5, 0x7d, 0x3c, 0x16, 0xc1, 0x72, 0x51, 0xb2, 0x66, 0x45,
        0xdf, 0x4c, 0x2f, 0x87, 0xeb, 0xc0, 0x99, 0x2a, 0xb1, 0x77, 0xfb, 0xa5, 0x1d, 0xb9, 0x2c, 0x2a,
    };
    static const uint8_t a_pub[CRYPTO_X25519_LEN] = {
        0x85, 0x20, 0xf0, 0x09, 0x89, 0x30, 0xa7, 0x54, 0x74, 0x8b, 0x7d, 0xdc, 0xb4, 0x3e, 0xf7, 0x5a,
        0x0d, 0xbf, 0x3a, 0x0d, 0x26, 0x38, 0x1a, 0xf4, 0xeb, 0xa4, 0xa9, 0x8e, 0xaa, 0x9b, 0x4e, 0x6a,
    };
    static const uint8_t b_priv[CRYPTO_X25519_LEN] = {
        0x5d, 0xab, 0x08, 0x7e, 0x62, 0x4a, 0x8a, 0x4b, 0x79, 0xe1, 0x7f, 0x8b, 0x83, 0x80, 0x0e, 0xe6,
        0x6f, 0x3b, 0xb1, 0x29, 0x26, 0x18, 0xb6, 0xfd, 0x1c, 0x2f, 0x8b, 0x27, 0xff, 0x88, 0xe0, 0xeb,
    };
    static const uint8_t b_pub[CRYPTO_X25519_LEN] = {
        0xde, 0x9e, 0xdb, 0x7d, 0x7b, 0x7d, 0xc1, 0xb4, 0xd3, 0x5b, 0x61, 0xc2, 0xec, 0xe4, 0x35, 0x37,
        0x3f, 0x83, 0x43, 0xc8, 0x5b, 0x78, 0x67, 0x4d, 0xad, 0xfc, 0x7e, 0x14, 0x6f, 0x88, 0x2b, 0x4f,
    };
    static const uint8_t shared[CRYPTO_X25519_LEN] = {
        0x4a, 0x5d, 0x9d, 0x5b, 0xa4, 0xce, 0x2d, 0xe1, 0x72, 0x8e, 0x3b, 0xf4, 0x80, 0x35, 0x0f, 0x25,
        0xe0, 0x7e, 0x21, 0xc9, 0x47, 0xd1, 0x9e, 0x33, 0x76, 0xf0, 0x9b, 0x3c, 0x1e, 0x16, 0x17, 0x42,
    };
    uint8_t pub[CRYPTO_X25519_LEN], out[CRYPTO_X25519_LEN];
    if (crypto_x25519(out, a_priv, b_pub) != ESP_OK) {
        return -1;
    }
    if (!crypto_equal(out, shared, sizeof(shared))) {
        return -2;
    }
    if (crypto_x25519(out, b_priv, a_pub) != ESP_OK ||
        !crypto_equal(out, shared, sizeof(shared))) {
        return -3;
    }
    if (crypto_x25519_keypair(pub, out) != ESP_OK) {
        return -4;
    }
    uint8_t acc = 0;
    for (size_t i = 0; i < sizeof(pub); i++) {
        acc |= pub[i];
    }
    return acc ? 0 : -5;
}

esp_err_t crypto_keys_selftest(void)
{
    if (psa_crypto_init() != PSA_SUCCESS) {
        return ESP_FAIL;
    }
    return test_hkdf() == 0 && test_cmac() == 0 && test_ccm() == 0 && test_x25519() == 0 ? ESP_OK : ESP_FAIL;
}
