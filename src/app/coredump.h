#pragma once
// Core dump of the last crash, kept in the "coredump" partition (ELF) until it is erased.
// Download: GET /api/system/coredump; decode on a PC:
//   esp-coredump info_corefile -t raw -c coredump.elf .pio/build/tlora_v21_16/firmware.elf

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    bool     present;
    uint32_t size;
    char     reason[96];     // panic reason, "" if unknown
} coredump_info_t;

void      coredump_init(void);                 // checks the partition once, logs a stored dump
void      coredump_get(coredump_info_t *out);  // cached result of the check
esp_err_t coredump_erase(void);
// Reads part of the stored image (flash address range of the dump). ESP_ERR_NOT_FOUND if none.
esp_err_t coredump_read(uint32_t offset, void *buf, size_t len);
