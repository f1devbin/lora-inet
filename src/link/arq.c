#include "arq.h"

#include <string.h>

static int16_t seq_diff(uint16_t a, uint16_t b)
{
    return (int16_t)(uint16_t)(a - b);
}

void arq_init(arq_t *a, uint16_t first_seq)
{
    memset(a, 0, sizeof(*a));
    a->next_seq = first_seq;
}

void arq_set_rx_base(arq_t *a, uint16_t first_seq)
{
    a->rx_started = true;
    a->rx_base = first_seq;
    a->rx_bits = 0;
}

int arq_free_slots(const arq_t *a)
{
    int n = 0;
    for (int i = 0; i < ARQ_WIN; i++) {
        n += !a->win[i].used;
    }
    return n;
}

int arq_in_flight(const arq_t *a)
{
    return ARQ_WIN - arq_free_slots(a);
}

// A new seq must stay within the receiver's SACK range of the oldest frame still in flight,
// otherwise the receiver would slide past a frame we are still retransmitting.
bool arq_can_push(const arq_t *a)
{
    bool any = false;
    uint16_t oldest = 0;
    for (int i = 0; i < ARQ_WIN; i++) {
        const arq_slot_t *s = &a->win[i];
        if (s->used && (!any || seq_diff(s->seq, oldest) < 0)) {
            oldest = s->seq;
            any = true;
        }
    }
    if (!any) {
        return true;
    }
    return arq_free_slots(a) > 0 && seq_diff(a->next_seq, oldest) < ARQ_SACK_BITS;
}

arq_slot_t *arq_push(arq_t *a, uint8_t type, uint8_t prio, bool is_frag, uint8_t frag,
                     const uint8_t *data, uint8_t len, uint8_t max_tries, int64_t max_age_us)
{
    if (len > ARQ_FRAME_MAX || !arq_can_push(a)) {
        return NULL;
    }
    for (int i = 0; i < ARQ_WIN; i++) {
        arq_slot_t *s = &a->win[i];
        if (s->used) {
            continue;
        }
        memset(s, 0, sizeof(*s));
        s->used = true;
        s->need_tx = true;
        s->max_tries = max_tries ? max_tries : 1;
        s->prio = prio;
        s->type = type;
        s->is_frag = is_frag;
        s->frag = frag;
        s->seq = a->next_seq++;
        s->len = len;
        // A frame waiting for airtime (duty-cycle limit, busy channel) does not age: only
        // the time since its first transmission counts.
        s->max_age_us = max_age_us;
        s->expire_us = 0;
        memcpy(s->data, data, len);
        return s;
    }
    return NULL;
}

arq_slot_t *arq_next_tx(arq_t *a)
{
    arq_slot_t *best = NULL;
    for (int i = 0; i < ARQ_WIN; i++) {
        arq_slot_t *s = &a->win[i];
        if (!s->used || !s->need_tx) {
            continue;
        }
        if (!best || s->prio > best->prio ||
            (s->prio == best->prio && seq_diff(s->seq, best->seq) < 0)) {
            best = s;
        }
    }
    return best;
}

void arq_mark_sent(arq_t *a, arq_slot_t *s, int64_t now_us)
{
    if (s->tries == 0) {
        s->first_tx_us = now_us;
        s->expire_us = s->max_age_us ? now_us + s->max_age_us : 0;
        a->tx_new++;
    } else {
        a->tx_retx++;
    }
    s->tries++;
    s->last_tx_us = now_us;
    s->need_tx = false;
}

static bool sack_covers(uint16_t seq, uint16_t ack_base, uint16_t ack_bits)
{
    int16_t d = seq_diff(seq, ack_base);
    if (d < 0) {
        return true;                      // everything before ack_base is done
    }
    if (d >= 1 && d <= ARQ_SACK_BITS) {
        return (ack_bits >> (d - 1)) & 1u;
    }
    return false;                         // d == 0: the next one the peer still waits for
}

int arq_apply_sack(arq_t *a, uint16_t ack_base, uint16_t ack_bits)
{
    int n = 0;
    for (int i = 0; i < ARQ_WIN; i++) {
        arq_slot_t *s = &a->win[i];
        if (s->used && s->tries > 0 && sack_covers(s->seq, ack_base, ack_bits)) {
            s->used = false;
            a->tx_acked++;
            n++;
        }
    }
    return n;
}

static int give_up(arq_t *a, arq_slot_t *s)
{
    s->used = false;
    a->tx_given_up++;
    return 1;
}

int arq_turn_start(arq_t *a, int64_t now_us)
{
    int n = 0;
    for (int i = 0; i < ARQ_WIN; i++) {
        arq_slot_t *s = &a->win[i];
        if (!s->used || s->tries == 0 || s->last_tx_us > now_us) {
            continue;
        }
        if (s->tries >= s->max_tries || (s->expire_us && now_us >= s->expire_us)) {
            n += give_up(a, s);
        } else {
            s->need_tx = true;
        }
    }
    return n;
}

int arq_turn_lost(arq_t *a, int64_t now_us)
{
    int n = 0;
    for (int i = 0; i < ARQ_WIN; i++) {
        arq_slot_t *s = &a->win[i];
        if (!s->used || s->tries == 0 || s->last_tx_us > now_us) {
            continue;
        }
        if (s->expire_us && now_us >= s->expire_us) {
            n += give_up(a, s);
            continue;
        }
        if (!s->need_tx && s->tries > 1) {
            s->tries--;   // refunded: the next transmission repeats this one
        }
        s->need_tx = true;
    }
    return n;
}

int arq_expire(arq_t *a, int64_t now_us)
{
    int n = 0;
    for (int i = 0; i < ARQ_WIN; i++) {
        arq_slot_t *s = &a->win[i];
        if (s->used && s->expire_us && now_us >= s->expire_us) {
            n += give_up(a, s);
        }
    }
    return n;
}

bool arq_pending(const arq_t *a)
{
    for (int i = 0; i < ARQ_WIN; i++) {
        if (a->win[i].used && a->win[i].need_tx) {
            return true;
        }
    }
    return false;
}

// Moves rx_base past `rx_base` (already handled or abandoned) and past every frame after it that
// already arrived. Afterwards bit 0 again stands for rx_base + 1.
static void advance_base(arq_t *a)
{
    a->rx_base++;
    while (a->rx_bits & 1u) {   // bit 0 now stands for the new rx_base
        a->rx_bits >>= 1;
        a->rx_base++;
    }
    a->rx_bits >>= 1;
}

arq_rx_result_t arq_rx(arq_t *a, uint16_t seq)
{
    if (!a->rx_started) {
        a->rx_started = true;
        a->rx_base = seq;
        a->rx_bits = 0;
    }
    int16_t d = seq_diff(seq, a->rx_base);
    if (d < 0) {
        a->rx_dup++;
        return ARQ_RX_DUPLICATE;
    }
    while (d > ARQ_SACK_BITS) {
        // The sender gave up on rx_base: abandon the hole so seq fits into the bitmap.
        a->rx_skipped++;
        advance_base(a);
        d = seq_diff(seq, a->rx_base);
    }
    if (d == 0) {
        advance_base(a);
        a->rx_delivered++;
        return ARQ_RX_DELIVER;
    }
    uint16_t bit = (uint16_t)(1u << (d - 1));
    if (a->rx_bits & bit) {
        a->rx_dup++;
        return ARQ_RX_DUPLICATE;
    }
    a->rx_bits |= bit;
    a->rx_delivered++;
    return ARQ_RX_DELIVER;
}

void arq_sack(const arq_t *a, uint16_t *ack_base, uint16_t *ack_bits)
{
    *ack_base = a->rx_base;
    *ack_bits = a->rx_bits;
}
