#include "reasm.h"

#include <stdlib.h>
#include <string.h>

static void *default_alloc(size_t n)
{
    return malloc(n);
}

static void default_free(void *p, size_t n)
{
    (void)n;
    free(p);
}

static reasm_alloc_fn s_alloc = default_alloc;
static reasm_free_fn  s_free = default_free;

void reasm_set_allocator(reasm_alloc_fn a, reasm_free_fn f)
{
    s_alloc = a ? a : default_alloc;
    s_free = f ? f : default_free;
}

uint8_t reasm_frag_count(size_t len)
{
    if (len <= ARQ_FRAME_MAX) {
        return 1;
    }
    size_t n = (len + ARQ_FRAME_MAX - 1) / ARQ_FRAME_MAX;
    return n > REASM_MAX_FRAGS ? 0 : (uint8_t)n;
}

void reasm_init(reasm_t *r)
{
    memset(r, 0, sizeof(*r));
}

static void slot_free(reasm_slot_t *s)
{
    if (s->buf) {
        s_free(s->buf, (size_t)s->count * ARQ_FRAME_MAX);
    }
    memset(s, 0, sizeof(*s));
}

void reasm_clear(reasm_t *r)
{
    for (int i = 0; i < REASM_SLOTS; i++) {
        slot_free(&r->slot[i]);
    }
}

void reasm_release(uint8_t *buf, size_t alloc)
{
    if (buf) {
        s_free(buf, alloc);
    }
}

bool reasm_add(reasm_t *r, uint16_t seq, uint8_t frag, uint8_t type, const uint8_t *data, size_t len,
               int64_t now_us, uint8_t **out, size_t *out_len, size_t *out_alloc)
{
    const uint8_t idx = frag_index(frag);
    const uint8_t count = frag_count(frag);
    if (idx >= count || len == 0 || len > ARQ_FRAME_MAX || (idx < count - 1 && len != ARQ_FRAME_MAX)) {
        r->dropped++;
        return false;
    }
    const uint16_t pkt_id = (uint16_t)(seq - idx);

    reasm_slot_t *s = NULL;
    for (int i = 0; i < REASM_SLOTS; i++) {
        if (r->slot[i].used && r->slot[i].pkt_id == pkt_id) {
            s = &r->slot[i];
            break;
        }
    }
    if (s && (s->count != count || s->type != type)) {
        r->dropped++;            // inconsistent with the first fragment
        return false;
    }
    if (!s) {
        for (int i = 0; i < REASM_SLOTS; i++) {
            if (!r->slot[i].used) {
                s = &r->slot[i];
                break;
            }
        }
        if (!s) {                // all busy: evict the least recently active (probably stuck)
            s = &r->slot[0];
            for (int i = 1; i < REASM_SLOTS; i++) {
                if (r->slot[i].last_us < s->last_us) {
                    s = &r->slot[i];
                }
            }
            slot_free(s);
            r->dropped++;
        }
        uint8_t *buf = s_alloc((size_t)count * ARQ_FRAME_MAX);
        if (!buf) {
            r->dropped++;
            return false;
        }
        s->used = true;
        s->pkt_id = pkt_id;
        s->type = type;
        s->count = count;
        s->got = 0;
        s->buf = buf;
    }
    uint16_t bit = (uint16_t)(1u << idx);
    if (s->got & bit) {
        return false;            // duplicate fragment
    }
    s->last_us = now_us;
    memcpy(s->buf + (size_t)idx * ARQ_FRAME_MAX, data, len);
    s->got |= bit;
    if (idx == count - 1) {
        s->last_len = (uint16_t)len;
    }
    uint16_t all = count >= 16 ? 0xFFFF : (uint16_t)((1u << count) - 1);
    if (s->got != all) {
        return false;
    }
    *out = s->buf;
    *out_len = (size_t)(count - 1) * ARQ_FRAME_MAX + s->last_len;
    *out_alloc = (size_t)count * ARQ_FRAME_MAX;
    s->buf = NULL;               // ownership goes to the caller
    memset(s, 0, sizeof(*s));
    r->completed++;
    return true;
}

int reasm_expire(reasm_t *r, int64_t now_us, int64_t timeout_us)
{
    int n = 0;
    for (int i = 0; i < REASM_SLOTS; i++) {
        if (r->slot[i].used && now_us - r->slot[i].last_us > timeout_us) {
            slot_free(&r->slot[i]);
            r->timeouts++;
            n++;
        }
    }
    return n;
}
