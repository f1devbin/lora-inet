#pragma once
// Address plan.
//
// Management / user access point — the SAME on every device and in every role:
//   10.10.10.0/24, device at 10.10.10.10 (web UI: http://10.10.10.10/), DHCP pool .100–.199.
//   On a CLIENT the AP also serves Wi-Fi users; their traffic is NATed into the LoRa tunnel
//   (stage 8), so all clients can use the same AP subnet.
//   Limitation: a SERVER whose router LAN is also 10.10.10.0/24 cannot route the uplink;
//   this is detected and reported (status + log).
//
// LoRa tunnel (stage 8): 10.218.0.0/24 point-to-point, server .1, client slot N -> .N+1.

#include <stdbool.h>
#include <stdint.h>

#include "esp_netif_ip_addr.h"

#define NET_MGMT_IP         ESP_IP4TOADDR(10, 10, 10, 10)
#define NET_MGMT_MASK       ESP_IP4TOADDR(255, 255, 255, 0)
#define NET_MGMT_IP_STR     "10.10.10.10"
#define NET_DHCP_FIRST      ESP_IP4TOADDR(10, 10, 10, 100)
#define NET_DHCP_LAST       ESP_IP4TOADDR(10, 10, 10, 199)

#define NET_TUNNEL_A        10
#define NET_TUNNEL_B        218
#define NET_SLOT_MIN        1
#define NET_SLOT_MAX        250

// True if addr (network byte order) lies in the management subnet.
static inline bool net_in_mgmt_subnet(uint32_t addr)
{
    return (addr & NET_MGMT_MASK) == (NET_MGMT_IP & NET_MGMT_MASK);
}
