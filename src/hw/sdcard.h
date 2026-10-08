#pragma once
// microSD on its own SPI bus (HSPI / SPI2_HOST: CS 13, MOSI 15, SCK 14, MISO 2; LoRa uses
// VSPI / SPI3_HOST), FAT32 mounted at SDCARD_MOUNT. The slot has no card-detect pin: the card
// is mounted at start and re-mounted on demand (survey logger retries after write errors).
// exFAT is not available in ESP-IDF 6.1 (FF_FS_EXFAT = 0): cards must be FAT32 (<= 32 GB as
// sold, larger cards after reformatting).

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#define SDCARD_MOUNT "/sd"

typedef struct {
    bool     mounted;
    uint64_t total_bytes;
    uint64_t free_bytes;
    char     type[8];        // "SDHC", "SDSC", ...
    uint32_t mounts;         // successful mounts since boot
    uint32_t errors;         // failed mount attempts
} sdcard_status_t;

esp_err_t sdcard_init(void);      // SPI bus + first mount attempt (no error if no card)
esp_err_t sdcard_mount(void);     // (re)mount; ESP_ERR_NOT_FOUND without a card
void      sdcard_unmount(void);
bool      sdcard_mounted(void);
void      sdcard_get_status(sdcard_status_t *out);   // refreshes free space when mounted
