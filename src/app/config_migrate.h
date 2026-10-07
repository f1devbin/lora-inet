#pragma once
// Encoding of app_config_t into the NVS blob and migration from older versions.
// Pure C without ESP-IDF dependencies: unit-tested on the host (tests/host).

#include <stddef.h>
#include <stdint.h>

#include "app/config.h"

#define CFG_MAGIC               0x4C474346u   // "LGCF"
#define CFG_VERSION_CURRENT     3

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;       // size of the config struct that follows
} cfg_header_t;

typedef enum {
    CFG_DECODE_CURRENT = 0,   // blob is the current version
    CFG_DECODE_MIGRATED,      // older version, migrated in memory (caller should save)
    CFG_DECODE_NEWER,         // written by newer firmware (e.g. after OTA rollback)
    CFG_DECODE_INVALID,       // wrong magic/size/unknown version
} cfg_decode_result_t;

// Decodes a blob (header + struct). On CURRENT/MIGRATED fills *out.
// *version_found receives the header version when the header is valid.
cfg_decode_result_t config_decode(const uint8_t *blob, size_t len, app_config_t *out,
                                  uint16_t *version_found);

// Writes header + current struct into buf. Returns bytes written, 0 if cap is too small.
size_t config_encode(const app_config_t *in, uint8_t *buf, size_t cap);

static inline size_t config_blob_size(void)
{
    return sizeof(cfg_header_t) + sizeof(app_config_t);
}

// Fills fields added in later versions with their defaults (used by migrations).
void config_fill_new_defaults_v3(app_config_t *c);
