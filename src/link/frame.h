#pragma once
// Over-the-air frame format, protocol v2 (docs/PROTOCOL.md). Pure C (host unit test).
//
// frame = header (16 B) [+ SACK 4 B] + payload [+ AEAD tag 8 B if FF_ENC] + hop tag 4 B
// The hop tag (first 4 B of AES-CMAC with the K_hop key derived from the network key) lets a
// relay check that a frame belongs to our network without decrypting it; zeros while no key
// is set. The AEAD tag is AES-128-CCM over the payload, AAD = header with route/last_hop zeroed.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FRAME_MAGIC        0xA
// Protocol versions (docs/PROTOCOL.md "Versions and compatibility"). A firmware understands
// PROTO_MIN..PROTO_VERSION. Broadcast frames and JOIN_REQ are sent in PROTO_MIN so older
// devices hear them; a session uses the version agreed in JOIN. The frame layout is the same
// for every accepted version until a version changes it (then decode branches by version).
#ifndef PROTO_VERSION
#define PROTO_VERSION      2
#endif
#ifndef PROTO_MIN
#define PROTO_MIN          2   // v1 boards do not exist in the field
#endif
#define FRAME_VERSION      PROTO_VERSION
#define FRAME_HDR_LEN      16
#define FRAME_SACK_LEN     4
#define FRAME_MAX_LEN      255
#define FRAME_HOPTAG_LEN   4
#define FRAME_AEAD_TAG_LEN 8     // AES-128-CCM, 8-byte tag (stage 4)
#define FRAME_BODY_MAX     (FRAME_MAX_LEN - FRAME_HOPTAG_LEN)   // header + payload [+ AEAD tag]

// Addresses
#define ADDR_SERVER        0x00
#define ADDR_UNREG         0xFE   // client without a slot (before JOIN)
#define ADDR_BCAST         0xFF

// flags
#define FF_ACKREQ          0x01
#define FF_SACK            0x02
#define FF_FRAG            0x04
#define FF_ENC             0x08
#define FF_PRIO_SHIFT      4
#define FF_PRIO_MASK       0x30
#define FF_RELAY_OK        0x40
#define FF_EOT             0x80

// types
#define FT_DATA_IP         0x01
#define FT_POLL            0x02
#define FT_ACK             0x03
#define FT_JOIN_REQ        0x10
#define FT_JOIN_RESP       0x11
#define FT_PING            0x20
#define FT_PONG            0x21
#define FT_PROFILE_PROP    0x30
#define FT_PROFILE_ACK     0x31
#define FT_BEACON          0x40
#define FT_DIAG            0x50

typedef struct {
    uint8_t  version;     // encode: 0 = PROTO_VERSION; decode: version of the frame
    uint8_t  flags;
    uint16_t net_id;      // public short id of the network key (0 = no key set)
    uint8_t  dst;
    uint8_t  src;
    uint8_t  type;
    uint16_t seq;
    uint8_t  frag;        // high nibble index, low nibble count - 1
    uint32_t ctr;
    uint8_t  hop_limit;   // 0..15
    uint8_t  hops;        // 0..15
    uint8_t  last_hop;
    uint16_t ack_base;    // valid if flags & FF_SACK
    uint16_t ack_bitmap;
} frame_hdr_t;

typedef enum {
    FRAME_OK = 0,
    FRAME_ERR_SHORT = -1,
    FRAME_ERR_MAGIC = -2,     // not our protocol (other LoRa users on the same sync word)
    FRAME_ERR_VERSION = -3,   // our magic, other protocol version
} frame_err_t;

// Protocol version of a frame with our magic (also of versions we cannot decode), -1 otherwise.
static inline int frame_peek_version(const uint8_t *buf, size_t len)
{
    return len >= 1 && (buf[0] >> 4) == FRAME_MAGIC ? (buf[0] & 0x0F) : -1;
}

// Bytes after the payload: AEAD tag (if FF_ENC) and hop tag.
static inline size_t frame_trailer_len(uint8_t flags)
{
    return FRAME_HOPTAG_LEN + ((flags & FF_ENC) ? FRAME_AEAD_TAG_LEN : 0);
}

// Writes the header (16 or 20 bytes with SACK). Returns the header length.
size_t frame_encode_hdr(const frame_hdr_t *h, uint8_t *buf);
// Parses the header. On success returns the header length (payload starts there), else frame_err_t.
int    frame_decode_hdr(const uint8_t *buf, size_t len, frame_hdr_t *out);

static inline uint8_t frame_prio(const frame_hdr_t *h)
{
    return (h->flags & FF_PRIO_MASK) >> FF_PRIO_SHIFT;
}

// Big-endian helpers for payload fields
static inline void put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline uint16_t get_u16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
