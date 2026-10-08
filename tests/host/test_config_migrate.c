// Host unit test: config blob decoding and migration from every previous version.
// Run: make -C tests/host
#include <stdio.h>
#include <string.h>

#include "app/config_layouts.h"
#include "app/config_migrate.h"

static int s_failed;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            s_failed++;                                                          \
        }                                                                        \
    } while (0)

static size_t make_blob(uint8_t *buf, uint16_t version, const void *body, size_t body_len)
{
    cfg_header_t h = { .magic = CFG_MAGIC, .version = version, .size = (uint16_t)body_len };
    memcpy(buf, &h, sizeof(h));
    memcpy(buf + sizeof(h), body, body_len);
    return sizeof(h) + body_len;
}

// Fills the fields shared by all versions with recognisable values.
#define FILL_COMMON(c)                                                           \
    do {                                                                         \
        (c).role = 1;                                                            \
        strcpy((c).sta_ssid, "uplink-ssid");                                     \
        strcpy((c).sta_pass, "uplink-pass-123");                                 \
        strcpy((c).ap_ssid, "LoRaGW-EEFF");                                      \
        strcpy((c).ap_pass, "ap-pass-12345");                                    \
        (c).ap_channel = 11;                                                     \
        (c).ap_max_conn = 3;                                                     \
        memset((c).web_salt, 0x5A, sizeof((c).web_salt));                       \
        memset((c).web_hash, 0xA5, sizeof((c).web_hash));                       \
        (c).web_pass_is_default = false;                                         \
        strcpy((c).default_pass, "abcdefghjk");                                  \
        (c).lora_profile = 3;                                                    \
        (c).lora.freq_hz = 433775000;                                            \
        (c).lora.sf = 9;                                                         \
        (c).lora.bw = 8;                                                         \
        (c).lora.cr = 6;                                                         \
        (c).lora.sync_word = 0x37;                                               \
        (c).lora.preamble = 12;                                                  \
        (c).lora.power_dbm = 14;                                                 \
        (c).lora.high_power = false;                                             \
        (c).duty_limit = 1;                                                      \
        memset((c).net_key, 0x11, sizeof((c).net_key));                         \
        (c).net_key_set = true;                                                  \
        (c).slot = 7;                                                            \
        (c).services = 3;                                                        \
        (c).relay_enabled = true;                                                \
        (c).hop_limit = 2;                                                       \
        (c).fav_count = 1;                                                       \
        memset((c).favorites[0], 0xCC, 6);                                       \
    } while (0)

static void check_common(const app_config_t *c)
{
    CHECK(c->role == 1);
    CHECK(strcmp(c->sta_ssid, "uplink-ssid") == 0);
    CHECK(strcmp(c->sta_pass, "uplink-pass-123") == 0);
    CHECK(strcmp(c->ap_ssid, "LoRaGW-EEFF") == 0);
    CHECK(strcmp(c->ap_pass, "ap-pass-12345") == 0);
    CHECK(c->ap_channel == 11 && c->ap_max_conn == 3);
    CHECK(c->web_salt[0] == 0x5A && c->web_salt[15] == 0x5A);
    CHECK(c->web_hash[0] == 0xA5 && c->web_hash[31] == 0xA5);
    CHECK(!c->web_pass_is_default);
    CHECK(strcmp(c->default_pass, "abcdefghjk") == 0);
    CHECK(c->lora_profile == 3);
    CHECK(c->lora.freq_hz == 433775000 && c->lora.sf == 9 && c->lora.bw == 8 && c->lora.cr == 6);
    CHECK(c->lora.sync_word == 0x37 && c->lora.preamble == 12 && c->lora.power_dbm == 14);
    CHECK(c->duty_limit == 1);
    CHECK(c->net_key_set && c->net_key[0] == 0x11 && c->net_key[31] == 0x11);
    CHECK(c->slot == 7 && c->services == 3);
    CHECK(c->relay_enabled && c->hop_limit == 2 && c->fav_count == 1 && c->favorites[0][5] == 0xCC);
}

static uint8_t s_buf[2048];

static void test_v1(void)
{
    printf("v1 -> current\n");
    cfg_v1_t v1;
    memset(&v1, 0, sizeof(v1));
    FILL_COMMON(v1);
    size_t len = make_blob(s_buf, 1, &v1, sizeof(v1));
    app_config_t out;
    uint16_t ver = 0;
    CHECK(config_decode(s_buf, len, &out, &ver) == CFG_DECODE_MIGRATED);
    CHECK(ver == 1);
    check_common(&out);
    CHECK(out.setup_done);                          // password was changed -> set up
    CHECK(strcmp(out.name, "LoRaGW-EEFF") == 0);
    CHECK(!out.ap_mgmt_off);
    CHECK(!out.antenna_ok && out.ping_interval_s == CFG_PING_INTERVAL_DEFAULT);
}

static void test_v2(void)
{
    printf("v2 -> current\n");
    cfg_v2_t v2;
    memset(&v2, 0, sizeof(v2));
    FILL_COMMON(v2);
    strcpy(v2.default_pass, "a-longer-password-of-32-chars-xx");   // 32 chars (v2 feature)
    v2.web_pass_is_default = true;
    size_t len = make_blob(s_buf, 2, &v2, sizeof(v2));
    app_config_t out;
    CHECK(config_decode(s_buf, len, &out, NULL) == CFG_DECODE_MIGRATED);
    CHECK(strcmp(out.default_pass, "a-longer-password-of-32-chars-xx") == 0);
    CHECK(out.web_pass_is_default);
    CHECK(!out.setup_done);                         // still the generated password -> wizard
    CHECK(out.lora.freq_hz == 433775000 && out.net_key_set && out.slot == 7);
    CHECK(out.relay_enabled && out.favorites[0][0] == 0xCC);
}

static void test_v3(void)
{
    printf("v3 -> current\n");
    cfg_v3_t v3;
    memset(&v3, 0, sizeof(v3));
    FILL_COMMON(v3);
    v3.setup_done = true;
    strcpy(v3.name, "dacha-gw");
    size_t len = make_blob(s_buf, 3, &v3, sizeof(v3));
    app_config_t out;
    CHECK(config_decode(s_buf, len, &out, NULL) == CFG_DECODE_MIGRATED);
    check_common(&out);
    CHECK(out.setup_done && strcmp(out.name, "dacha-gw") == 0);
    CHECK(!out.ap_mgmt_off);                        // management AP stays on after migration
    CHECK(!out.antenna_ok);
}

static void test_v4(void)
{
    printf("v4 -> current\n");
    cfg_v4_t v4;
    memset(&v4, 0, sizeof(v4));
    FILL_COMMON(v4);
    v4.setup_done = true;
    strcpy(v4.name, "home-gw");
    v4.ap_mgmt_off = true;
    size_t len = make_blob(s_buf, 4, &v4, sizeof(v4));
    app_config_t out;
    CHECK(config_decode(s_buf, len, &out, NULL) == CFG_DECODE_MIGRATED);
    check_common(&out);
    CHECK(out.setup_done && strcmp(out.name, "home-gw") == 0 && out.ap_mgmt_off);
    CHECK(!out.antenna_ok);                         // TX needs a fresh confirmation
    CHECK(out.ping_interval_s == CFG_PING_INTERVAL_DEFAULT && out.beacon_interval_s == CFG_BEACON_INTERVAL_DEFAULT);
    CHECK(!out.survey_on && out.survey_interval_s == CFG_SURVEY_INTERVAL_DEFAULT);
}

static void test_v5(void)
{
    printf("v5 -> current\n");
    cfg_v5_t v5;
    memset(&v5, 0, sizeof(v5));
    FILL_COMMON(v5);
    v5.setup_done = true;
    strcpy(v5.name, "dacha");
    v5.antenna_ok = true;
    v5.ping_interval_s = 20;
    v5.beacon_interval_s = 60;
    size_t len = make_blob(s_buf, 5, &v5, sizeof(v5));
    app_config_t out;
    CHECK(config_decode(s_buf, len, &out, NULL) == CFG_DECODE_MIGRATED);
    check_common(&out);
    CHECK(out.antenna_ok && out.ping_interval_s == 20 && out.beacon_interval_s == 60);   // kept
    CHECK(!out.survey_on && out.survey_interval_s == CFG_SURVEY_INTERVAL_DEFAULT);
}

static void test_current_roundtrip(void)
{
    printf("current encode/decode\n");
    app_config_t in;
    memset(&in, 0, sizeof(in));
    FILL_COMMON(in);
    in.setup_done = true;
    strcpy(in.name, "dacha-gw");
    in.ap_mgmt_off = true;
    in.antenna_ok = true;
    in.ping_interval_s = 5;
    in.beacon_interval_s = 60;
    in.survey_on = true;
    in.survey_interval_s = 7;
    size_t len = config_encode(&in, s_buf, sizeof(s_buf));
    CHECK(len == config_blob_size());
    app_config_t out;
    CHECK(config_decode(s_buf, len, &out, NULL) == CFG_DECODE_CURRENT);
    CHECK(memcmp(&in, &out, sizeof(in)) == 0);
}

static void test_invalid(void)
{
    printf("invalid / newer blobs\n");
    app_config_t in, out;
    memset(&in, 0, sizeof(in));
    size_t len = config_encode(&in, s_buf, sizeof(s_buf));

    uint16_t ver = 0;
    cfg_header_t h;
    memcpy(&h, s_buf, sizeof(h));
    h.version = CFG_VERSION_CURRENT + 1;
    memcpy(s_buf, &h, sizeof(h));
    CHECK(config_decode(s_buf, len, &out, &ver) == CFG_DECODE_NEWER);
    CHECK(ver == CFG_VERSION_CURRENT + 1);

    h.version = CFG_VERSION_CURRENT;
    h.magic = 0xDEADBEEF;
    memcpy(s_buf, &h, sizeof(h));
    CHECK(config_decode(s_buf, len, &out, NULL) == CFG_DECODE_INVALID);

    h.magic = CFG_MAGIC;
    memcpy(s_buf, &h, sizeof(h));
    CHECK(config_decode(s_buf, len - 1, &out, NULL) == CFG_DECODE_INVALID);   // truncated
    CHECK(config_decode(s_buf, 3, &out, NULL) == CFG_DECODE_INVALID);
    CHECK(config_decode(NULL, 0, &out, NULL) == CFG_DECODE_INVALID);

    h.version = 0;
    memcpy(s_buf, &h, sizeof(h));
    CHECK(config_decode(s_buf, len, &out, NULL) == CFG_DECODE_INVALID);       // unknown old version
}

int main(void)
{
    test_v1();
    test_v2();
    test_v3();
    test_v4();
    test_v5();
    test_current_roundtrip();
    test_invalid();
    printf(s_failed ? "FAILED: %d check(s)\n" : "all config migration tests passed\n", s_failed);
    return s_failed ? 1 : 0;
}
