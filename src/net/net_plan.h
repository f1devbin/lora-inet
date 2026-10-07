#pragma once
// Address plan, 10.218.0.0/16. Chosen to stay clear of typical home LANs (192.168.x.0/24),
// Docker (172.17+), libvirt (192.168.122.0/24), k3s (10.42/10.43) and CGNAT/VPN overlays (100.64.0.0/10).
//   10.218.0.0/24    LoRa tunnel point-to-point (server .1, client slot N -> .N+1)
//   10.218.N.0/24    Wi-Fi AP of client with slot N (N = 1..250), client at .1
//   10.218.253.0/24  Wi-Fi AP of a client that has no slot yet (not registered)
//   10.218.254.0/24  Wi-Fi AP of the server (management)

#include <stdint.h>
#include "esp_netif_ip_addr.h"

#define NET_PLAN_A          10
#define NET_PLAN_B          218
#define NET_SLOT_MIN        1
#define NET_SLOT_MAX        250
#define NET_SUBNET_UNJOINED 253
#define NET_SUBNET_SERVER   254

static inline uint32_t net_plan_ap_ip(uint8_t subnet)
{
    return ESP_IP4TOADDR(NET_PLAN_A, NET_PLAN_B, subnet, 1);
}
