#include "config_migrate.h"

#include <stddef.h>
#include <string.h>

#include "app/config_layouts.h"

// Guard: the current struct must match the frozen copy of the current version.
// If this fails, app_config_t was changed without adding a new config version.
_Static_assert(sizeof(app_config_t) == sizeof(cfg_v6_t), "app_config_t changed: add config version + migration");
_Static_assert(offsetof(app_config_t, survey_interval_s) == offsetof(cfg_v6_t, survey_interval_s),
               "app_config_t layout differs from cfg_v6_t");
_Static_assert(offsetof(cfg_v6_t, beacon_interval_s) == offsetof(cfg_v5_t, beacon_interval_s), "v5 must be a prefix of v6");
_Static_assert(offsetof(cfg_v4_t, name) == offsetof(cfg_v3_t, name), "v3 must be a prefix of v4");
_Static_assert(offsetof(cfg_v5_t, ap_mgmt_off) == offsetof(cfg_v4_t, ap_mgmt_off), "v4 must be a prefix of v5");
_Static_assert(sizeof(lora_params_t) == sizeof(cfg_lora_v1_t), "lora_params_t changed: add config version + migration");

static void copy_str(char *dst, size_t dst_size, const char *src, size_t src_size)
{
    size_t n = strnlen(src, src_size);
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void migrate_v1_to_v2(const cfg_v1_t *in, cfg_v2_t *out)
{
    memset(out, 0, sizeof(*out));
    out->role = in->role;
    memcpy(out->sta_ssid, in->sta_ssid, sizeof(out->sta_ssid));
    memcpy(out->sta_pass, in->sta_pass, sizeof(out->sta_pass));
    memcpy(out->ap_ssid, in->ap_ssid, sizeof(out->ap_ssid));
    memcpy(out->ap_pass, in->ap_pass, sizeof(out->ap_pass));
    out->ap_channel = in->ap_channel;
    out->ap_max_conn = in->ap_max_conn;
    memcpy(out->web_salt, in->web_salt, sizeof(out->web_salt));
    memcpy(out->web_hash, in->web_hash, sizeof(out->web_hash));
    out->web_pass_is_default = in->web_pass_is_default;
    copy_str(out->default_pass, sizeof(out->default_pass), in->default_pass, sizeof(in->default_pass));
    out->lora_profile = in->lora_profile;
    out->lora = in->lora;
    out->duty_limit = in->duty_limit;
    memcpy(out->net_key, in->net_key, sizeof(out->net_key));
    out->net_key_set = in->net_key_set;
    out->slot = in->slot;
    out->services = in->services;
    out->relay_enabled = in->relay_enabled;
    out->hop_limit = in->hop_limit;
    out->fav_count = in->fav_count;
    memcpy(out->favorites, in->favorites, sizeof(out->favorites));
}

static void migrate_v2_to_v3(const cfg_v2_t *in, cfg_v3_t *out)
{
    memset(out, 0, sizeof(*out));
    // v3 only appends fields: v2 is a prefix of v3.
    _Static_assert(offsetof(cfg_v2_t, favorites) == offsetof(cfg_v3_t, favorites), "v2 must be a prefix of v3");
    memcpy(out, in, offsetof(cfg_v2_t, favorites) + sizeof(in->favorites));
    out->setup_done = !out->web_pass_is_default;
    copy_str(out->name, sizeof(out->name), out->ap_ssid, sizeof(out->ap_ssid));
}

static void migrate_v3_to_v4(const cfg_v3_t *in, cfg_v4_t *out)
{
    memset(out, 0, sizeof(*out));
    memcpy(out, in, offsetof(cfg_v3_t, name) + sizeof(in->name));   // v3 is a prefix of v4
    out->ap_mgmt_off = false;       // management AP stays on
}

static void migrate_v4_to_v5(const cfg_v4_t *in, cfg_v5_t *out)
{
    memset(out, 0, sizeof(*out));
    memcpy(out, in, offsetof(cfg_v4_t, ap_mgmt_off) + sizeof(in->ap_mgmt_off));   // v4 is a prefix of v5
    out->antenna_ok = false;        // TX only after the user confirms the antenna
    out->ping_interval_s = CFG_PING_INTERVAL_DEFAULT;
    out->beacon_interval_s = CFG_BEACON_INTERVAL_DEFAULT;
}

static void migrate_v5_to_v6(const cfg_v5_t *in, app_config_t *out)
{
    memset(out, 0, sizeof(*out));
    memcpy(out, in, offsetof(cfg_v5_t, beacon_interval_s) + sizeof(in->beacon_interval_s));   // prefix
    out->survey_on = false;
    out->survey_interval_s = CFG_SURVEY_INTERVAL_DEFAULT;
}

// v4 -> current
static void migrate_from_v4(const cfg_v4_t *in, app_config_t *out)
{
    cfg_v5_t v5;
    migrate_v4_to_v5(in, &v5);
    migrate_v5_to_v6(&v5, out);
    memset(&v5, 0, sizeof(v5));
}

cfg_decode_result_t config_decode(const uint8_t *blob, size_t len, app_config_t *out, uint16_t *version_found)
{
    cfg_header_t h;
    if (!blob || len < sizeof(h)) {
        return CFG_DECODE_INVALID;
    }
    memcpy(&h, blob, sizeof(h));
    if (h.magic != CFG_MAGIC) {
        return CFG_DECODE_INVALID;
    }
    if (version_found) {
        *version_found = h.version;
    }
    const uint8_t *body = blob + sizeof(h);
    const size_t body_len = len - sizeof(h);
    if (h.size != body_len) {
        return CFG_DECODE_INVALID;
    }
    if (h.version > CFG_VERSION_CURRENT) {
        return CFG_DECODE_NEWER;
    }

    switch (h.version) {
    case 1: {
        cfg_v1_t v1;
        cfg_v2_t v2;
        if (body_len != sizeof(v1)) {
            return CFG_DECODE_INVALID;
        }
        cfg_v3_t v3;
        cfg_v4_t v4;
        memcpy(&v1, body, sizeof(v1));
        migrate_v1_to_v2(&v1, &v2);
        migrate_v2_to_v3(&v2, &v3);
        migrate_v3_to_v4(&v3, &v4);
        migrate_from_v4(&v4, out);
        memset(&v1, 0, sizeof(v1));
        memset(&v2, 0, sizeof(v2));
        memset(&v3, 0, sizeof(v3));
        memset(&v4, 0, sizeof(v4));
        return CFG_DECODE_MIGRATED;
    }
    case 2: {
        cfg_v2_t v2;
        if (body_len != sizeof(v2)) {
            return CFG_DECODE_INVALID;
        }
        cfg_v3_t v3;
        cfg_v4_t v4;
        memcpy(&v2, body, sizeof(v2));
        migrate_v2_to_v3(&v2, &v3);
        migrate_v3_to_v4(&v3, &v4);
        migrate_from_v4(&v4, out);
        memset(&v2, 0, sizeof(v2));
        memset(&v3, 0, sizeof(v3));
        memset(&v4, 0, sizeof(v4));
        return CFG_DECODE_MIGRATED;
    }
    case 3: {
        cfg_v3_t v3;
        if (body_len != sizeof(v3)) {
            return CFG_DECODE_INVALID;
        }
        cfg_v4_t v4;
        memcpy(&v3, body, sizeof(v3));
        migrate_v3_to_v4(&v3, &v4);
        migrate_from_v4(&v4, out);
        memset(&v3, 0, sizeof(v3));
        memset(&v4, 0, sizeof(v4));
        return CFG_DECODE_MIGRATED;
    }
    case 4: {
        cfg_v4_t v4;
        if (body_len != sizeof(v4)) {
            return CFG_DECODE_INVALID;
        }
        memcpy(&v4, body, sizeof(v4));
        migrate_from_v4(&v4, out);
        memset(&v4, 0, sizeof(v4));
        return CFG_DECODE_MIGRATED;
    }
    case 5: {
        cfg_v5_t v5;
        if (body_len != sizeof(v5)) {
            return CFG_DECODE_INVALID;
        }
        memcpy(&v5, body, sizeof(v5));
        migrate_v5_to_v6(&v5, out);
        memset(&v5, 0, sizeof(v5));
        return CFG_DECODE_MIGRATED;
    }
    case CFG_VERSION_CURRENT:
        if (body_len != sizeof(app_config_t)) {
            return CFG_DECODE_INVALID;
        }
        memcpy(out, body, sizeof(app_config_t));
        return CFG_DECODE_CURRENT;
    default:
        return CFG_DECODE_INVALID;
    }
}

size_t config_encode(const app_config_t *in, uint8_t *buf, size_t cap)
{
    if (cap < config_blob_size()) {
        return 0;
    }
    const cfg_header_t h = { .magic = CFG_MAGIC, .version = CFG_VERSION_CURRENT, .size = sizeof(app_config_t) };
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), in, sizeof(app_config_t));
    return config_blob_size();
}
