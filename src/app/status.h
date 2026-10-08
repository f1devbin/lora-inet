#pragma once

#include <stdint.h>

#include "cJSON.h"
#include "app/config.h"
#include "net/wifi_mgr.h"
#include "radio/radio_ctl.h"

typedef struct {
    uint64_t       uptime_s;
    uint32_t       heap_free;
    uint32_t       heap_min;
    uint32_t       heap_largest;
    uint32_t       bat_mv;
    uint8_t        role;
    bool           pass_default;
    bool           setup_done;
    char           name[CFG_NAME_MAX + 1];
    bool           apply_pending;
    uint32_t       apply_remaining_s;
    bool           apply_lkg;
    bool           recovery;
    uint32_t       recovery_remaining_s;
    uint32_t       dns_queries;
    bool           antenna_ok;
    uint8_t        fav_count;
    uint8_t        favorites[CFG_FAV_MAX][6];
    wifi_status_t  wifi;
    radio_status_t radio;
} dev_status_t;

void        status_init(void);
void        status_collect(dev_status_t *out);   // refreshes battery at most every 10 s
cJSON      *status_to_json(const dev_status_t *st);
const char *status_reset_reason(void);
