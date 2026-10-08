#pragma once
// Fragmentation and reassembly of link packets (pure C, host unit test).
//
// A packet larger than one frame payload (ARQ_FRAME_MAX = 223 B) is split into up to 16
// fragments with consecutive seq numbers; header field frag = index << 4 | (count - 1).
// All fragments but the last carry exactly ARQ_FRAME_MAX bytes, so the receiver knows each
// offset. Packet id = seq of fragment 0 = seq - index. Fragments may arrive in any order.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link/arq.h"

#define REASM_MAX_FRAGS    16
#define REASM_MAX_PACKET   (REASM_MAX_FRAGS * ARQ_FRAME_MAX)   // 3568 B
#define REASM_SLOTS        6   // per peer: an 8-frame window can span parts of up to 5 packets

typedef struct {
    bool     used;
    uint16_t pkt_id;
    uint8_t  type;
    uint8_t  count;
    uint16_t got;            // bitmap of received fragments
    uint16_t last_len;
    int64_t  last_us;        // last fragment received
    uint8_t *buf;            // count * ARQ_FRAME_MAX bytes (allocated on the first fragment)
} reasm_slot_t;

typedef struct {
    reasm_slot_t slot[REASM_SLOTS];
    uint32_t     completed;
    uint32_t     timeouts;
    uint32_t     dropped;    // no slot / no memory / inconsistent fragments
} reasm_t;

// Allocator hooks so the firmware can enforce a global memory limit.
typedef void *(*reasm_alloc_fn)(size_t n);
typedef void (*reasm_free_fn)(void *p, size_t n);
void reasm_set_allocator(reasm_alloc_fn a, reasm_free_fn f);

static inline uint8_t frag_field(uint8_t index, uint8_t count) { return (uint8_t)((index << 4) | ((count - 1) & 0x0F)); }
static inline uint8_t frag_index(uint8_t frag) { return frag >> 4; }
static inline uint8_t frag_count(uint8_t frag) { return (uint8_t)((frag & 0x0F) + 1); }

// Number of fragments needed for len bytes (1 if it fits one frame), 0 if too large.
uint8_t reasm_frag_count(size_t len);

void reasm_init(reasm_t *r);
void reasm_clear(reasm_t *r);
// Adds a fragment. When the packet is complete returns true and sets *out / *out_len / *out_type;
// the caller must release the buffer with reasm_release(r, *out, *out_len_alloc) afterwards.
bool reasm_add(reasm_t *r, uint16_t seq, uint8_t frag, uint8_t type, const uint8_t *data, size_t len,
               int64_t now_us, uint8_t **out, size_t *out_len, size_t *out_alloc);
void reasm_release(uint8_t *buf, size_t alloc);
// Drops packets with no new fragment for timeout_us. Returns how many were dropped.
int  reasm_expire(reasm_t *r, int64_t now_us, int64_t timeout_us);
