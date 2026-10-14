#pragma once
// Internal interface between link.c (neighbours, BEACON, PING/PONG, link task) and mac.c
// (polling, JOIN, transport). Functions marked "locked" expect the link lock to be held.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void        link_int_lock(void);
void        link_int_unlock(void);

// locked: builds a frame header with a fresh ctr; returns its length
size_t      link_int_hdr(uint8_t *buf, uint8_t version, uint8_t type, uint8_t flags, uint8_t dst, uint8_t src, uint16_t seq,
                         uint8_t frag, uint16_t ack_base, uint16_t ack_bits);
// locked: a frame from mac was received (neighbour statistics, frame loss from ctr gaps)
void        link_int_seen(const uint8_t mac[6], uint8_t role, uint32_t ctr, int16_t rssi, int8_t snr_q4, int64_t now);
// locked: result of one POLL exchange (RTT, loss window, how the peer heard us)
void        link_int_exchange(const uint8_t mac[6], bool answered, int32_t rtt_ms, bool remote_valid,
                              int16_t r_rssi, int8_t r_snr_q4);
// locked: a link test or a foreign PING exchange is running -> no polls, no JOIN
bool        link_int_busy(int64_t now);
// locked
const char *link_int_name(void);
// A frame of our protocol with a version we cannot decode was heard (age in seconds).
bool        link_int_version_seen(uint8_t *version, uint32_t *age_s);
uint32_t    link_int_beacon_s(void);   // effective server BEACON interval, 0 = off
bool        link_int_antenna(void);
// queue a frame for transmission (never blocks)
void        link_int_send(const uint8_t *buf, size_t len, int64_t not_before_us);
