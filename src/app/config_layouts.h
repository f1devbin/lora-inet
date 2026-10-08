#pragma once
// Frozen on-flash layouts of previous configuration versions.
//
// RULES (see docs/TESTPLAN.md, "Config migration"):
//  - Never edit a frozen layout. When app_config_t changes:
//      1. copy the current layout here as cfg_vN_t (N = current version),
//      2. bump CFG_VERSION_CURRENT and CFG_LAYOUT_SIZE_CURRENT in config_migrate.h,
//      3. add migrate_vN_to_vN+1() in config_migrate.c and a test vector in tests/host.
//  - The static assert in config_migrate.c fails the build if app_config_t changes
//    without a version bump.

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t freq_hz;
    uint8_t  sf;
    uint8_t  bw;
    uint8_t  cr;
    uint8_t  sync_word;
    uint16_t preamble;
    int8_t   power_dbm;
    bool     high_power;
} cfg_lora_v1_t;

// v1: firmware 0.1.0-stage1 (first flashed build)
typedef struct {
    uint8_t       role;
    char          sta_ssid[33];
    char          sta_pass[65];
    char          ap_ssid[33];
    char          ap_pass[65];
    uint8_t       ap_channel;
    uint8_t       ap_max_conn;
    uint8_t       web_salt[16];
    uint8_t       web_hash[32];
    bool          web_pass_is_default;
    char          default_pass[11];
    uint8_t       lora_profile;
    cfg_lora_v1_t lora;
    uint8_t       duty_limit;
    uint8_t       net_key[32];
    bool          net_key_set;
    uint8_t       slot;
    uint8_t       services;
    bool          relay_enabled;
    uint8_t       hop_limit;
    uint8_t       fav_count;
    uint8_t       favorites[16][6];
} cfg_v1_t;

// v2: stored first-boot password up to 32 characters
typedef struct {
    uint8_t       role;
    char          sta_ssid[33];
    char          sta_pass[65];
    char          ap_ssid[33];
    char          ap_pass[65];
    uint8_t       ap_channel;
    uint8_t       ap_max_conn;
    uint8_t       web_salt[16];
    uint8_t       web_hash[32];
    bool          web_pass_is_default;
    char          default_pass[33];
    uint8_t       lora_profile;
    cfg_lora_v1_t lora;
    uint8_t       duty_limit;
    uint8_t       net_key[32];
    bool          net_key_set;
    uint8_t       slot;
    uint8_t       services;
    bool          relay_enabled;
    uint8_t       hop_limit;
    uint8_t       fav_count;
    uint8_t       favorites[16][6];
} cfg_v2_t;

// v3: setup_done, name.
typedef struct {
    uint8_t       role;
    char          sta_ssid[33];
    char          sta_pass[65];
    char          ap_ssid[33];
    char          ap_pass[65];
    uint8_t       ap_channel;
    uint8_t       ap_max_conn;
    uint8_t       web_salt[16];
    uint8_t       web_hash[32];
    bool          web_pass_is_default;
    char          default_pass[33];
    uint8_t       lora_profile;
    cfg_lora_v1_t lora;
    uint8_t       duty_limit;
    uint8_t       net_key[32];
    bool          net_key_set;
    uint8_t       slot;
    uint8_t       services;
    bool          relay_enabled;
    uint8_t       hop_limit;
    uint8_t       fav_count;
    uint8_t       favorites[16][6];
    bool          setup_done;
    char          name[17];
} cfg_v3_t;

// v4: ap_mgmt_off.
typedef struct {
    uint8_t       role;
    char          sta_ssid[33];
    char          sta_pass[65];
    char          ap_ssid[33];
    char          ap_pass[65];
    uint8_t       ap_channel;
    uint8_t       ap_max_conn;
    uint8_t       web_salt[16];
    uint8_t       web_hash[32];
    bool          web_pass_is_default;
    char          default_pass[33];
    uint8_t       lora_profile;
    cfg_lora_v1_t lora;
    uint8_t       duty_limit;
    uint8_t       net_key[32];
    bool          net_key_set;
    uint8_t       slot;
    uint8_t       services;
    bool          relay_enabled;
    uint8_t       hop_limit;
    uint8_t       fav_count;
    uint8_t       favorites[16][6];
    bool          setup_done;
    char          name[17];
    bool          ap_mgmt_off;
} cfg_v4_t;

// v5: antenna_ok, ping_interval_s, beacon_interval_s.
typedef struct {
    uint8_t       role;
    char          sta_ssid[33];
    char          sta_pass[65];
    char          ap_ssid[33];
    char          ap_pass[65];
    uint8_t       ap_channel;
    uint8_t       ap_max_conn;
    uint8_t       web_salt[16];
    uint8_t       web_hash[32];
    bool          web_pass_is_default;
    char          default_pass[33];
    uint8_t       lora_profile;
    cfg_lora_v1_t lora;
    uint8_t       duty_limit;
    uint8_t       net_key[32];
    bool          net_key_set;
    uint8_t       slot;
    uint8_t       services;
    bool          relay_enabled;
    uint8_t       hop_limit;
    uint8_t       fav_count;
    uint8_t       favorites[16][6];
    bool          setup_done;
    char          name[17];
    bool          ap_mgmt_off;
    bool          antenna_ok;
    uint8_t       ping_interval_s;
    uint8_t       beacon_interval_s;
} cfg_v5_t;

// v6: survey_on, survey_interval_s. CURRENT layout — must match app_config_t exactly.
typedef struct {
    uint8_t       role;
    char          sta_ssid[33];
    char          sta_pass[65];
    char          ap_ssid[33];
    char          ap_pass[65];
    uint8_t       ap_channel;
    uint8_t       ap_max_conn;
    uint8_t       web_salt[16];
    uint8_t       web_hash[32];
    bool          web_pass_is_default;
    char          default_pass[33];
    uint8_t       lora_profile;
    cfg_lora_v1_t lora;
    uint8_t       duty_limit;
    uint8_t       net_key[32];
    bool          net_key_set;
    uint8_t       slot;
    uint8_t       services;
    bool          relay_enabled;
    uint8_t       hop_limit;
    uint8_t       fav_count;
    uint8_t       favorites[16][6];
    bool          setup_done;
    char          name[17];
    bool          ap_mgmt_off;
    bool          antenna_ok;
    uint8_t       ping_interval_s;
    uint8_t       beacon_interval_s;
    bool          survey_on;
    uint8_t       survey_interval_s;
} cfg_v6_t;
