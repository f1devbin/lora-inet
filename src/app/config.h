#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "radio/lora_params.h"

typedef enum {
    ROLE_CLIENT = 0,
    ROLE_SERVER = 1,
    ROLE_RELAY  = 2,   // relay only, no user AP (reserved: relay stage)
} device_role_t;

#define CFG_SSID_MAX     32
#define CFG_PASS_MAX     64
#define CFG_PASS_MIN     8
#define CFG_SALT_LEN     16
#define CFG_HASH_LEN     32
#define CFG_NETKEY_LEN   32
#define CFG_DEFPASS_LEN  32   // stored first-boot password (generated or LGW_DEFAULT_PASS)
#define CFG_GENPASS_LEN  10   // length of a generated password
#define CFG_FAV_MAX      16
#define CFG_NAME_MAX     16   // device name shown to neighbours

// Services carried over LoRa (bitmask)
#define SVC_TUNNEL       0x01   // IP tunnel
#define SVC_DATA         0x02   // MQTT <-> LoRa data channel
#define CFG_HOP_LIMIT_DEFAULT 2
#define CFG_PING_INTERVAL_DEFAULT   10
#define CFG_BEACON_INTERVAL_DEFAULT 30
#define CFG_SURVEY_INTERVAL_DEFAULT 3

typedef struct {
    uint8_t  role;                        // device_role_t

    // Wi-Fi uplink (SERVER only)
    char     sta_ssid[CFG_SSID_MAX + 1];
    char     sta_pass[CFG_PASS_MAX + 1];

    // Wi-Fi AP (both roles; management + user access on CLIENT)
    char     ap_ssid[CFG_SSID_MAX + 1];
    char     ap_pass[CFG_PASS_MAX + 1];
    uint8_t  ap_channel;                  // CLIENT only; SERVER AP follows uplink channel
    uint8_t  ap_max_conn;

    // Web UI password: PBKDF2-HMAC-SHA256
    uint8_t  web_salt[CFG_SALT_LEN];
    uint8_t  web_hash[CFG_HASH_LEN];
    bool     web_pass_is_default;         // generated at first boot, shown on OLED until changed
    char     default_pass[CFG_DEFPASS_LEN + 1];

    // LoRa
    uint8_t       lora_profile;           // lora_profile_t
    lora_params_t lora;                   // active parameters (preset values filled in)
    uint8_t       duty_limit;             // duty_limit_t (high_power forces 1 %)

    // Security (used from stage 4)
    uint8_t  net_key[CFG_NETKEY_LEN];
    bool     net_key_set;

    // Tunnel / data channel
    uint8_t  slot;                        // CLIENT: slot assigned by server, 0 = none
    uint8_t  services;                    // SVC_* bitmask: Tunnel, Data, Tunnel + Data

    // Relay (protocol fields exist from v1; forwarding is a later stage)
    bool     relay_enabled;               // forward frames from/to favorites (any role)
    uint8_t  hop_limit;                   // max hops for frames this device originates (1..15)
    uint8_t  fav_count;
    uint8_t  favorites[CFG_FAV_MAX][6];   // device IDs (base MACs) allowed through this relay

    // v3
    bool     setup_done;                  // first-run setup wizard completed
    char     name[CFG_NAME_MAX + 1];      // device name (neighbour list, OLED)

    // v4
    bool     ap_mgmt_off;                 // SERVER only: explicitly turn the management AP off

    // v5
    bool     antenna_ok;                  // user confirmed an antenna is connected: no TX before that
    uint8_t  ping_interval_s;             // SERVER keepalive PING per peer, 0 = off
    uint8_t  beacon_interval_s;           // presence BEACON, 0 = off

    // v6
    bool     survey_on;                   // coverage survey mode (CLIENT pings, SERVER lists clients)
    uint8_t  survey_interval_s;           // CLIENT survey PING interval (raised on slow profiles)
} app_config_t;
// Layout changes require a new config version and a migration: see app/config_layouts.h.

esp_err_t config_storage_init(void);      // nvs_flash_init + device identity
esp_err_t config_load(void);              // load + migrate stored config (defaults on first boot)
const char *config_load_note(void);
// Replaces the whole config (used by rollback); keeps nothing from the current one.
esp_err_t config_replace(const app_config_t *in);       // "loaded", "migrated", "salvaged from core keys", "defaults"

// Thread-safe snapshot / update. config_update() validates nothing: callers validate first.
void      config_get(app_config_t *out);
esp_err_t config_update(const app_config_t *in);
// Erases the stored config (defaults on the next boot). The settings are kept first as a
// backup that the setup wizard can restore, so an unwanted reset can be undone.
esp_err_t config_factory_reset(const char *reason);
bool      config_backup_info(char *reason, size_t n);   // a backup from before a reset exists
esp_err_t config_restore_backup(void);                  // restore it (device not set up yet)
esp_err_t config_discard_backup(void);
// NVS was unreadable at boot: its raw copy was kept in the 'survey' partition before the
// partition was formatted (flash survey journal stays off until the copy is discarded).
bool      config_nvs_rescued(void);

// Device identity (base eFuse MAC)
void        config_mac(uint8_t mac[6]);
const char *config_device_id(void);       // "AABBCCDDEEFF"
const char *config_short_id(void);        // "EEFF"

// Web password helpers
esp_err_t config_set_web_password(const char *password);
// Sets salt + hash for `password` in *c without saving (for batched changes).
void      config_hash_web_password(app_config_t *c, const char *password);
bool      config_check_web_password(const char *password);

void config_effective_duty(const app_config_t *c, uint8_t *duty_out); // applies high_power rule
