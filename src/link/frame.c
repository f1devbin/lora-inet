#include "frame.h"

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

size_t frame_encode_hdr(const frame_hdr_t *h, uint8_t *buf)
{
    buf[0] = (uint8_t)((FRAME_MAGIC << 4) | FRAME_VERSION);
    buf[1] = h->flags;
    buf[2] = h->dst;
    buf[3] = h->src;
    buf[4] = h->type;
    put_u16(&buf[5], h->seq);
    buf[7] = h->frag;
    put_u32(&buf[8], h->ctr);
    buf[12] = (uint8_t)(((h->hop_limit & 0x0F) << 4) | (h->hops & 0x0F));
    buf[13] = h->last_hop;
    if (h->flags & FF_SACK) {
        put_u16(&buf[14], h->ack_base);
        put_u16(&buf[16], h->ack_bitmap);
        return FRAME_HDR_LEN + FRAME_SACK_LEN;
    }
    return FRAME_HDR_LEN;
}

int frame_decode_hdr(const uint8_t *buf, size_t len, frame_hdr_t *out)
{
    if (len < 1) {
        return FRAME_ERR_SHORT;
    }
    if ((buf[0] >> 4) != FRAME_MAGIC) {
        return FRAME_ERR_MAGIC;
    }
    if ((buf[0] & 0x0F) != FRAME_VERSION) {
        return FRAME_ERR_VERSION;
    }
    if (len < FRAME_HDR_LEN) {
        return FRAME_ERR_SHORT;
    }
    out->flags = buf[1];
    out->dst = buf[2];
    out->src = buf[3];
    out->type = buf[4];
    out->seq = get_u16(&buf[5]);
    out->frag = buf[7];
    out->ctr = get_u32(&buf[8]);
    out->hop_limit = buf[12] >> 4;
    out->hops = buf[12] & 0x0F;
    out->last_hop = buf[13];
    out->ack_base = 0;
    out->ack_bitmap = 0;
    if (out->flags & FF_SACK) {
        if (len < FRAME_HDR_LEN + FRAME_SACK_LEN) {
            return FRAME_ERR_SHORT;
        }
        out->ack_base = get_u16(&buf[14]);
        out->ack_bitmap = get_u16(&buf[16]);
        return FRAME_HDR_LEN + FRAME_SACK_LEN;
    }
    return FRAME_HDR_LEN;
}
