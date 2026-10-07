#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    LORA_PROFILE_FAST = 0,
    LORA_PROFILE_BALANCED,
    LORA_PROFILE_RANGE,
    LORA_PROFILE_CUSTOM,
    LORA_PROFILE_COUNT
} lora_profile_t;

// SX127x RegModemConfig1 bandwidth codes
typedef enum {
    LORA_BW_7K8 = 0, LORA_BW_10K4, LORA_BW_15K6, LORA_BW_20K8, LORA_BW_31K25,
    LORA_BW_41K7, LORA_BW_62K5, LORA_BW_125K, LORA_BW_250K, LORA_BW_500K,
    LORA_BW_COUNT
} lora_bw_t;

typedef enum {
    DUTY_LIMIT_OFF = 0,
    DUTY_LIMIT_10,   // 10 %
    DUTY_LIMIT_1,    // 1 %
} duty_limit_t;

typedef struct {
    uint32_t freq_hz;
    uint8_t  sf;         // 7..12 (SF6 not used: requires implicit header)
    uint8_t  bw;         // lora_bw_t
    uint8_t  cr;         // 5..8 => 4/5..4/8
    uint8_t  sync_word;
    uint16_t preamble;   // symbols, 6..65535
    int8_t   power_dbm;  // 2..17; 20 only with high_power
    bool     high_power; // +20 dBm PA_BOOST mode, forces 1 % duty cycle (SX1278 datasheet limit)
} lora_params_t;

#define LORA_FREQ_MIN_HZ        410000000UL   // SX1278 band 2 (LF port)
#define LORA_FREQ_MAX_HZ        525000000UL
#define LORA_EU433_MIN_HZ       433050000UL
#define LORA_EU433_MAX_HZ       434790000UL
#define LORA_DEFAULT_FREQ_HZ    434300000UL   // away from crowded 433.92; 500 kHz fits inside 433.05–434.79
#define LORA_DEFAULT_SYNC       0x37          // not 0x12 (private default), 0x34 (LoRaWAN), 0x2B (Meshtastic)
#define LORA_DEFAULT_PREAMBLE   8
#define LORA_DEFAULT_POWER_DBM  10
#define LORA_POWER_MIN_DBM      2
#define LORA_POWER_MAX_DBM      17
#define LORA_POWER_HIGH_DBM     20
#define LORA_MAX_PAYLOAD        255

uint32_t     lora_bw_hz(uint8_t bw);
int          lora_bw_from_hz(uint32_t hz);          // -1 if unknown
const char  *lora_profile_name(lora_profile_t p);
int          lora_profile_from_name(const char *s); // -1 if unknown

// Fills sf/bw/cr/preamble for a preset; keeps freq/sync/power.
void lora_profile_apply(lora_profile_t p, lora_params_t *io);

// Returns NULL if valid, otherwise a human-readable reason.
const char *lora_params_validate(const lora_params_t *p);

bool     lora_ldro_required(const lora_params_t *p);   // symbol time > 16 ms
uint32_t lora_raw_bitrate_bps(const lora_params_t *p);
uint32_t lora_airtime_us(const lora_params_t *p, uint16_t payload_len);
