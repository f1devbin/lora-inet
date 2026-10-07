#pragma once
// Captive-portal DNS responder on the AP: every A query is answered with the AP address
// (short TTL so clients pick up state changes without reconnecting). Other query types get
// an empty NOERROR answer. Used on the management AP (stage 1); on the CLIENT user AP it
// will forward to the tunnel when the tunnel is up (stage 7).

#include <stdint.h>

#include "esp_err.h"

#define DNS_PORTAL_TTL_S 15

esp_err_t dns_server_start(uint32_t ap_ip);   // ap_ip in network byte order
uint32_t  dns_server_queries(void);           // answered queries (diagnostics)
