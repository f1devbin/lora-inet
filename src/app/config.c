#include "config.h"

#include <stdio.h>
#include <string.h>

#include "bootloader_random.h"
#include "crypto/hash.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

// Optional local build settings (git-ignored), see src/config_local.example.h
#if __has_include("config_local.h")
#include "config_local.h"
#endif

static const char *TAG = "config";

#define CFG_NS        "cfg"
#define CFG_KEY       "blob"
#define CFG_MAGIC     0x4C474346u   // "LGCF"
#define CFG_VERSION   2   // 2: default_pass up to 32 chars
#define PBKDF2_ITERS  2048

typedef struct {
    uint32_t     magic;
    uint16_t     version;
    uint16_t     size;
    app_config_t cfg;
} cfg_blob_t;

static app_config_t      s_cfg;
static SemaphoreHandle_t s_lock;
static uint8_t           s_mac[6];
static char              s_device_id[13];
static char              s_short_id[5];

static void random_string(char *out, size_t len)
{
    static const char alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
    const size_t n = sizeof(alphabet) - 1;
    for (size_t i = 0; i < len; i++) {
        uint32_t r;
        do {
            r = esp_random() & 0xFF;
        } while (r >= 256 - (256 % n));   // avoid modulo bias
        out[i] = alphabet[r % n];
    }
    out[len] = '\0';
}

static void hash_password(const char *password, const uint8_t salt[CFG_SALT_LEN], uint8_t out[CFG_HASH_LEN])
{
    esp_err_t err = crypto_pbkdf2_sha256((const uint8_t *)password, strlen(password),
                                         salt, CFG_SALT_LEN, PBKDF2_ITERS, out, CFG_HASH_LEN);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pbkdf2 failed");
        memset(out, 0, CFG_HASH_LEN);
    }
}

static void set_defaults(app_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->role = ROLE_CLIENT;

    snprintf(c->ap_ssid, sizeof(c->ap_ssid), "LoRaGW-%s", s_short_id);
    c->ap_channel  = 6;
    c->ap_max_conn = 4;

    // Called before Wi-Fi starts: enable the RF-noise entropy source explicitly.
    bootloader_random_enable();
#ifdef LGW_DEFAULT_PASS
    // Own builds only: src/config_local.h or platformio_override.ini (both git-ignored).
    _Static_assert(sizeof(LGW_DEFAULT_PASS) - 1 >= CFG_PASS_MIN &&
                   sizeof(LGW_DEFAULT_PASS) - 1 <= CFG_DEFPASS_LEN,
                   "LGW_DEFAULT_PASS must be 8..32 characters");
    strlcpy(c->default_pass, LGW_DEFAULT_PASS, sizeof(c->default_pass));
#else
    random_string(c->default_pass, CFG_GENPASS_LEN);
#endif
    esp_fill_random(c->web_salt, sizeof(c->web_salt));
    bootloader_random_disable();

    strlcpy(c->ap_pass, c->default_pass, sizeof(c->ap_pass));
    hash_password(c->default_pass, c->web_salt, c->web_hash);
    c->web_pass_is_default = true;

    c->lora_profile    = LORA_PROFILE_FAST;
    c->lora.freq_hz    = LORA_DEFAULT_FREQ_HZ;
    c->lora.sync_word  = LORA_DEFAULT_SYNC;
    c->lora.power_dbm  = LORA_DEFAULT_POWER_DBM;
    c->lora.high_power = false;
    lora_profile_apply(LORA_PROFILE_FAST, &c->lora);
    c->duty_limit      = DUTY_LIMIT_OFF;

    c->services        = SVC_TUNNEL | SVC_DATA;
    c->relay_enabled   = false;
    c->hop_limit       = CFG_HOP_LIMIT_DEFAULT;
}

static esp_err_t save_locked(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CFG_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    cfg_blob_t blob = {
        .magic = CFG_MAGIC, .version = CFG_VERSION, .size = sizeof(app_config_t), .cfg = s_cfg,
    };
    err = nvs_set_blob(h, CFG_KEY, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    memset(&blob, 0, sizeof(blob));
    return err;
}

static bool load_locked(void)
{
    nvs_handle_t h;
    if (nvs_open(CFG_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    cfg_blob_t blob;
    size_t len = sizeof(blob);
    esp_err_t err = nvs_get_blob(h, CFG_KEY, &blob, &len);
    nvs_close(h);

    bool ok = err == ESP_OK && len == sizeof(blob) && blob.magic == CFG_MAGIC &&
              blob.version == CFG_VERSION && blob.size == sizeof(app_config_t);
    if (ok) {
        s_cfg = blob.cfg;
        ok = lora_params_validate(&s_cfg.lora) == NULL;
    }
    memset(&blob, 0, sizeof(blob));
    return ok;
}

esp_err_t config_storage_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition unusable (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_efuse_mac_get_default(s_mac));
    snprintf(s_device_id, sizeof(s_device_id), "%02X%02X%02X%02X%02X%02X",
             s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5]);
    snprintf(s_short_id, sizeof(s_short_id), "%02X%02X", s_mac[4], s_mac[5]);
    return ESP_OK;
}

esp_err_t config_load(void)
{
    esp_err_t err;
    if (!load_locked()) {
        ESP_LOGW(TAG, "no valid config stored, writing defaults");
        set_defaults(&s_cfg);
        err = save_locked();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "save defaults failed: %s", esp_err_to_name(err));
        }
    }
    return ESP_OK;
}

void config_get(app_config_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

esp_err_t config_update(const app_config_t *in)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = *in;
    // Forget the generated password once neither the web UI nor the AP uses it.
    if (!s_cfg.web_pass_is_default && strcmp(s_cfg.ap_pass, s_cfg.default_pass) != 0) {
        memset(s_cfg.default_pass, 0, sizeof(s_cfg.default_pass));
    }
    esp_err_t err = save_locked();
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t config_factory_reset(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(CFG_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_erase_all(h);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

void config_mac(uint8_t mac[6])
{
    memcpy(mac, s_mac, 6);
}

const char *config_device_id(void)
{
    return s_device_id;
}

const char *config_short_id(void)
{
    return s_short_id;
}

esp_err_t config_set_web_password(const char *password)
{
    app_config_t c;
    config_get(&c);
    esp_fill_random(c.web_salt, sizeof(c.web_salt));
    hash_password(password, c.web_salt, c.web_hash);
    c.web_pass_is_default = false;
    esp_err_t err = config_update(&c);
    memset(&c, 0, sizeof(c));
    return err;
}

bool config_check_web_password(const char *password)
{
    uint8_t salt[CFG_SALT_LEN], expected[CFG_HASH_LEN], actual[CFG_HASH_LEN];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(salt, s_cfg.web_salt, sizeof(salt));
    memcpy(expected, s_cfg.web_hash, sizeof(expected));
    xSemaphoreGive(s_lock);

    hash_password(password, salt, actual);
    uint8_t diff = 0;
    for (size_t i = 0; i < CFG_HASH_LEN; i++) {
        diff |= actual[i] ^ expected[i];
    }
    return diff == 0;
}

void config_effective_duty(const app_config_t *c, uint8_t *duty_out)
{
    *duty_out = c->lora.high_power ? DUTY_LIMIT_1 : c->duty_limit;
}
