#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/config_migrate.h"
#include "bootloader_random.h"
#include "crypto/hash.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_partition.h"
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
#define CFG_KEY_PREV  "blob_prev"   // blob as it was before the last migration (OTA rollback)
#define CORE_NS       "core"        // critical fields, version-independent (salvage)
#define BAK_NS        "frbak"       // settings from before the last factory reset
#define BAK_REASON_MAX 96
#define PBKDF2_ITERS  2048

static app_config_t      s_cfg;
static SemaphoreHandle_t s_lock;
static uint8_t           s_mac[6];
static char              s_device_id[13];
static char              s_short_id[5];
static const char       *s_load_note = "";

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

    c->setup_done      = false;
    strlcpy(c->name, c->ap_ssid, sizeof(c->name));

    c->antenna_ok        = false;   // TX stays off until the user confirms the antenna
    c->ping_interval_s   = CFG_PING_INTERVAL_DEFAULT;
    c->beacon_interval_s = CFG_BEACON_INTERVAL_DEFAULT;
    c->survey_on         = false;
    c->survey_interval_s = CFG_SURVEY_INTERVAL_DEFAULT;
}

// ---------------------------------------------------------------- core keys
// Critical fields stored as individual, version-independent NVS keys. They let any
// firmware version (older after an OTA rollback, or newer with a broken migration)
// keep the device reachable: role, radio, network key, passwords, Wi-Fi.

static void save_core(nvs_handle_t h, const app_config_t *c)
{
    nvs_set_u8(h, "role", c->role);
    nvs_set_u8(h, "slot", c->slot);
    nvs_set_u8(h, "lprof", c->lora_profile);
    nvs_set_u32(h, "lfreq", c->lora.freq_hz);
    nvs_set_u8(h, "lsf", c->lora.sf);
    nvs_set_u8(h, "lbw", c->lora.bw);
    nvs_set_u8(h, "lcr", c->lora.cr);
    nvs_set_u8(h, "lsync", c->lora.sync_word);
    nvs_set_u16(h, "lpre", c->lora.preamble);
    nvs_set_i8(h, "lpwr", c->lora.power_dbm);
    nvs_set_u8(h, "lhp", c->lora.high_power);
    nvs_set_u8(h, "duty", c->duty_limit);
    nvs_set_blob(h, "netkey", c->net_key, sizeof(c->net_key));
    nvs_set_u8(h, "nkset", c->net_key_set);
    nvs_set_blob(h, "wsalt", c->web_salt, sizeof(c->web_salt));
    nvs_set_blob(h, "whash", c->web_hash, sizeof(c->web_hash));
    nvs_set_u8(h, "wdef", c->web_pass_is_default);
    nvs_set_str(h, "defpass", c->default_pass);
    nvs_set_str(h, "apssid", c->ap_ssid);
    nvs_set_str(h, "appass", c->ap_pass);
    nvs_set_str(h, "stassid", c->sta_ssid);
    nvs_set_str(h, "stapass", c->sta_pass);
}

static bool get_blob_exact(nvs_handle_t h, const char *key, void *out, size_t len)
{
    size_t n = len;
    return nvs_get_blob(h, key, out, &n) == ESP_OK && n == len;
}

static void get_str(nvs_handle_t h, const char *key, char *out, size_t cap)
{
    size_t n = cap;
    if (nvs_get_str(h, key, out, &n) != ESP_OK) {
        out[0] = '\0';
    }
}

// Overlays core keys onto *c (which holds defaults). Returns false if no core keys exist.
static bool load_core(app_config_t *c)
{
    nvs_handle_t h;
    if (nvs_open(CORE_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    uint8_t u8;
    bool found = nvs_get_u8(h, "role", &u8) == ESP_OK;
    if (found) {
        c->role = u8;
        nvs_get_u8(h, "slot", &c->slot);
        nvs_get_u8(h, "lprof", &c->lora_profile);

        lora_params_t l = c->lora;
        nvs_get_u32(h, "lfreq", &l.freq_hz);
        nvs_get_u8(h, "lsf", &l.sf);
        nvs_get_u8(h, "lbw", &l.bw);
        nvs_get_u8(h, "lcr", &l.cr);
        nvs_get_u8(h, "lsync", &l.sync_word);
        nvs_get_u16(h, "lpre", &l.preamble);
        nvs_get_i8(h, "lpwr", &l.power_dbm);
        if (nvs_get_u8(h, "lhp", &u8) == ESP_OK) {
            l.high_power = u8 != 0;
        }
        if (lora_params_validate(&l) == NULL) {
            c->lora = l;
        }
        nvs_get_u8(h, "duty", &c->duty_limit);

        if (nvs_get_u8(h, "nkset", &u8) == ESP_OK && u8 &&
            get_blob_exact(h, "netkey", c->net_key, sizeof(c->net_key))) {
            c->net_key_set = true;
        }
        uint8_t salt[CFG_SALT_LEN], hash[CFG_HASH_LEN];
        if (get_blob_exact(h, "wsalt", salt, sizeof(salt)) && get_blob_exact(h, "whash", hash, sizeof(hash))) {
            memcpy(c->web_salt, salt, sizeof(salt));
            memcpy(c->web_hash, hash, sizeof(hash));
            c->web_pass_is_default = nvs_get_u8(h, "wdef", &u8) == ESP_OK ? u8 != 0 : false;
            get_str(h, "defpass", c->default_pass, sizeof(c->default_pass));
        }
        char buf[CFG_PASS_MAX + 1];
        get_str(h, "apssid", buf, sizeof(buf));
        if (buf[0]) {
            strlcpy(c->ap_ssid, buf, sizeof(c->ap_ssid));
        }
        get_str(h, "appass", buf, sizeof(buf));
        if (strlen(buf) >= CFG_PASS_MIN) {
            strlcpy(c->ap_pass, buf, sizeof(c->ap_pass));
        }
        get_str(h, "stassid", c->sta_ssid, sizeof(c->sta_ssid));
        get_str(h, "stapass", c->sta_pass, sizeof(c->sta_pass));
        c->setup_done = true;   // salvaged devices were configured before
        memset(buf, 0, sizeof(buf));
    }
    nvs_close(h);
    return found;
}

// ---------------------------------------------------------------- blob

static esp_err_t save_locked(void)
{
    uint8_t *blob = malloc(config_blob_size());
    if (!blob) {
        return ESP_ERR_NO_MEM;
    }
    size_t len = config_encode(&s_cfg, blob, config_blob_size());

    nvs_handle_t h;
    esp_err_t err = nvs_open(CFG_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, CFG_KEY, blob, len);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    memset(blob, 0, len);
    free(blob);

    nvs_handle_t core;
    if (err == ESP_OK && nvs_open(CORE_NS, NVS_READWRITE, &core) == ESP_OK) {
        save_core(core, &s_cfg);
        nvs_commit(core);
        nvs_close(core);
    }
    return err;
}

// Reads an NVS blob into a malloc'ed buffer (caller frees), NULL if absent.
static uint8_t *read_blob(nvs_handle_t h, const char *key, size_t *len)
{
    *len = 0;
    if (nvs_get_blob(h, key, NULL, len) != ESP_OK || *len == 0 || *len > 4096) {
        return NULL;
    }
    uint8_t *buf = malloc(*len);
    if (buf && nvs_get_blob(h, key, buf, len) != ESP_OK) {
        free(buf);
        buf = NULL;
    }
    return buf;
}

static void store_prev_blob(const uint8_t *blob, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(CFG_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_blob(h, CFG_KEY_PREV, blob, len) == ESP_OK) {
            nvs_commit(h);
        }
        nvs_close(h);
    }
}

// NVS cannot be opened: keep a raw copy of it in the survey partition (same size in table B)
// before formatting, so nothing is lost for good: the copy can be read back over USB.
static bool rescue_nvs_raw(void)
{
    const esp_partition_t *nvs = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
    const esp_partition_t *dst = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "survey");
    if (!nvs || !dst || dst->size < nvs->size || esp_partition_erase_range(dst, 0, dst->size) != ESP_OK) {
        return false;
    }
    static uint8_t buf[1024];
    for (uint32_t off = 0; off < nvs->size; off += sizeof(buf)) {
        if (esp_partition_read(nvs, off, buf, sizeof(buf)) != ESP_OK ||
            esp_partition_write(dst, off, buf, sizeof(buf)) != ESP_OK) {
            return false;
        }
    }
    memset(buf, 0, sizeof(buf));
    return true;
}

static void bak_write(const uint8_t *blob, size_t len, const char *reason, bool rescued)
{
    nvs_handle_t b;
    if (nvs_open(BAK_NS, NVS_READWRITE, &b) != ESP_OK) {
        return;
    }
    if (blob && len) {
        nvs_set_blob(b, "blob", blob, len);
    } else {
        nvs_erase_key(b, "blob");
    }
    char r[BAK_REASON_MAX];
    strlcpy(r, reason ? reason : "", sizeof(r));
    nvs_set_str(b, "reason", r);
    if (rescued) {
        nvs_set_u8(b, "rescued", 1);
    }
    nvs_commit(b);
    nvs_close(b);
}

esp_err_t config_storage_init(void)
{
    esp_err_t err = nvs_flash_init();
    const esp_err_t first_err = err;
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // Never format the settings storage silently: keep a raw copy first and record why.
        bool kept = rescue_nvs_raw();
        ESP_LOGE(TAG, "NVS partition unreadable (%s): raw copy %s, formatting", esp_err_to_name(err),
                 kept ? "kept in the survey partition" : "COULD NOT BE KEPT");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
        if (err == ESP_OK) {
            char r[BAK_REASON_MAX];
            snprintf(r, sizeof(r), "settings storage was unreadable (%s)%s", esp_err_to_name(first_err),
                     kept ? "; raw copy kept in the survey partition" : "");
            bak_write(NULL, 0, r, kept);
        }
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
    nvs_handle_t h;
    uint8_t *blob = NULL, *prev = NULL;
    size_t len = 0, prev_len = 0;
    if (nvs_open(CFG_NS, NVS_READONLY, &h) == ESP_OK) {
        blob = read_blob(h, CFG_KEY, &len);
        prev = read_blob(h, CFG_KEY_PREV, &prev_len);
        nvs_close(h);
    }

    uint16_t ver = 0;
    cfg_decode_result_t res = blob ? config_decode(blob, len, &s_cfg, &ver) : CFG_DECODE_INVALID;
    bool save = false;

    if (res == CFG_DECODE_NEWER && prev) {
        // Written by newer firmware (OTA rollback): use the pre-migration copy.
        uint16_t pver = 0;
        cfg_decode_result_t pres = config_decode(prev, prev_len, &s_cfg, &pver);
        if (pres == CFG_DECODE_CURRENT || pres == CFG_DECODE_MIGRATED) {
            ESP_LOGW(TAG, "config v%u is newer than this firmware (v%u): using previous copy v%u",
                     ver, CFG_VERSION_CURRENT, pver);
            s_load_note = "restored previous copy (rollback)";
            res = pres;
            save = true;
        }
    }

    switch (res) {
    case CFG_DECODE_CURRENT:
        s_load_note = s_load_note[0] ? s_load_note : "loaded";
        break;
    case CFG_DECODE_MIGRATED:
        ESP_LOGW(TAG, "config migrated v%u -> v%u", ver, CFG_VERSION_CURRENT);
        if (blob) {
            store_prev_blob(blob, len);   // keep the old blob for a rollback
        }
        s_load_note = s_load_note[0] ? s_load_note : "migrated";
        save = true;
        break;
    default:
        set_defaults(&s_cfg);
        if (load_core(&s_cfg)) {
            ESP_LOGW(TAG, "config unreadable (v%u): salvaged role, radio, network key, passwords, Wi-Fi", ver);
            s_load_note = "salvaged from core keys";
        } else {
            ESP_LOGW(TAG, "no stored config, writing defaults");
            s_load_note = "defaults";
        }
        save = true;
        break;
    }

    if (lora_params_validate(&s_cfg.lora) != NULL) {
        ESP_LOGW(TAG, "stored radio parameters invalid, using FAST defaults");
        s_cfg.lora_profile = LORA_PROFILE_FAST;
        s_cfg.lora.freq_hz = LORA_DEFAULT_FREQ_HZ;
        s_cfg.lora.sync_word = LORA_DEFAULT_SYNC;
        s_cfg.lora.power_dbm = LORA_DEFAULT_POWER_DBM;
        s_cfg.lora.high_power = false;
        lora_profile_apply(LORA_PROFILE_FAST, &s_cfg.lora);
        save = true;
    }

    if (blob) {
        memset(blob, 0, len);
        free(blob);
    }
    if (prev) {
        memset(prev, 0, prev_len);
        free(prev);
    }
    if (save) {
        esp_err_t err = save_locked();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "saving config failed: %s", esp_err_to_name(err));
        }
    }
    return ESP_OK;
}

const char *config_load_note(void)
{
    return s_load_note;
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

esp_err_t config_replace(const app_config_t *in)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = *in;
    esp_err_t err = save_locked();
    xSemaphoreGive(s_lock);
    return err;
}

bool config_backup_info(char *reason, size_t n)
{
    nvs_handle_t b;
    if (nvs_open(BAK_NS, NVS_READONLY, &b) != ESP_OK) {
        return false;
    }
    size_t len = 0;
    bool has_blob = nvs_get_blob(b, "blob", NULL, &len) == ESP_OK && len > 0;
    size_t rl = n;
    bool has_reason = reason && n && nvs_get_str(b, "reason", reason, &rl) == ESP_OK;
    if (!has_reason && reason && n) {
        reason[0] = '\0';
    }
    nvs_close(b);
    return has_blob || has_reason;
}

bool config_nvs_rescued(void)
{
    nvs_handle_t b;
    uint8_t v = 0;
    if (nvs_open(BAK_NS, NVS_READONLY, &b) == ESP_OK) {
        nvs_get_u8(b, "rescued", &v);
        nvs_close(b);
    }
    return v != 0;
}

esp_err_t config_discard_backup(void)
{
    nvs_handle_t b;
    esp_err_t err = nvs_open(BAK_NS, NVS_READWRITE, &b);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err == ESP_OK) {
        err = nvs_erase_all(b);
        if (err == ESP_OK) {
            err = nvs_commit(b);
        }
        nvs_close(b);
    }
    return err;
}

esp_err_t config_restore_backup(void)
{
    nvs_handle_t b;
    if (nvs_open(BAK_NS, NVS_READONLY, &b) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    size_t len = 0;
    uint8_t *blob = read_blob(b, "blob", &len);
    nvs_close(b);
    if (!blob) {
        return ESP_ERR_NOT_FOUND;
    }
    app_config_t c;
    uint16_t ver = 0;
    cfg_decode_result_t res = config_decode(blob, len, &c, &ver);
    memset(blob, 0, len);
    free(blob);
    if (res != CFG_DECODE_CURRENT && res != CFG_DECODE_MIGRATED) {
        memset(&c, 0, sizeof(c));
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_cfg = c;
    esp_err_t err = save_locked();
    xSemaphoreGive(s_lock);
    memset(&c, 0, sizeof(c));
    if (err == ESP_OK) {
        // the backup is not needed any more; a rescued raw copy stays until discarded
        nvs_handle_t w;
        if (nvs_open(BAK_NS, NVS_READWRITE, &w) == ESP_OK) {
            nvs_erase_key(w, "blob");
            nvs_erase_key(w, "reason");
            nvs_commit(w);
            nvs_close(w);
        }
        ESP_LOGW(TAG, "settings restored from the backup made before the reset");
    }
    return err;
}

esp_err_t config_factory_reset(const char *reason)
{
    esp_err_t result = ESP_OK;
    // Keep the current settings first: a reset by mistake (or by a dying battery) is undoable.
    nvs_handle_t h;
    if (nvs_open(CFG_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t len = 0;
        uint8_t *blob = read_blob(h, CFG_KEY, &len);
        nvs_close(h);
        if (blob) {
            bak_write(blob, len, reason, false);
            memset(blob, 0, len);
            free(blob);
            ESP_LOGW(TAG, "factory reset (%s): settings kept as a restorable backup", reason ? reason : "");
        }
    }
    // recovery: per-board recovery password is regenerated after a factory reset.
    const char *namespaces[] = { CFG_NS, CORE_NS, "recovery", "apply" };
    for (size_t i = 0; i < sizeof(namespaces) / sizeof(namespaces[0]); i++) {
        nvs_handle_t h;
        esp_err_t err = nvs_open(namespaces[i], NVS_READWRITE, &h);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            continue;
        }
        if (err == ESP_OK) {
            err = nvs_erase_all(h);
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
        if (err != ESP_OK) {
            result = err;
        }
    }
    return result;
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

void config_hash_web_password(app_config_t *c, const char *password)
{
    esp_fill_random(c->web_salt, sizeof(c->web_salt));
    hash_password(password, c->web_salt, c->web_hash);
    c->web_pass_is_default = false;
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
