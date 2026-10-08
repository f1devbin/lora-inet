// Host unit test: selective-repeat ARQ and fragmentation/reassembly, including a simulated
// lossy half-duplex channel with polled turns. Run: make -C tests/host
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "link/arq.h"
#include "link/reasm.h"

static int s_failed;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            s_failed++;                                                          \
        }                                                                        \
    } while (0)

static uint32_t s_rng = 12345;
static uint32_t rnd(void)
{
    s_rng = s_rng * 1103515245u + 12345u;
    return (s_rng >> 8) & 0xFFFFFF;
}

static void test_rx_window(void)
{
    printf("rx window / SACK\n");
    arq_t a;
    arq_init(&a, 0);
    uint16_t base, bits;
    CHECK(arq_rx(&a, 100) == ARQ_RX_DELIVER);          // first frame defines the base
    arq_sack(&a, &base, &bits);
    CHECK(base == 101 && bits == 0);
    CHECK(arq_rx(&a, 103) == ARQ_RX_DELIVER);          // 101, 102 missing
    arq_sack(&a, &base, &bits);
    CHECK(base == 101 && bits == 0x2);                 // bit1 = 103
    CHECK(arq_rx(&a, 103) == ARQ_RX_DUPLICATE);
    CHECK(arq_rx(&a, 101) == ARQ_RX_DELIVER);
    arq_sack(&a, &base, &bits);
    CHECK(base == 102 && bits == 0x1);                 // bit0 = 103
    CHECK(arq_rx(&a, 102) == ARQ_RX_DELIVER);
    arq_sack(&a, &base, &bits);
    CHECK(base == 104 && bits == 0);
    CHECK(arq_rx(&a, 99) == ARQ_RX_DUPLICATE);
    // sender gave up on 104: a frame far ahead slides the window
    CHECK(arq_rx(&a, 104 + 20) == ARQ_RX_DELIVER);
    arq_sack(&a, &base, &bits);
    CHECK(base == 124 - 16 && (bits & 0x8000));
    CHECK(a.rx_skipped == 4);
    // wrap-around
    arq_init(&a, 0);
    CHECK(arq_rx(&a, 0xFFFE) == ARQ_RX_DELIVER);
    CHECK(arq_rx(&a, 0xFFFF) == ARQ_RX_DELIVER);
    CHECK(arq_rx(&a, 0x0000) == ARQ_RX_DELIVER);
    arq_sack(&a, &base, &bits);
    CHECK(base == 1 && bits == 0);
}

static void test_tx_window(void)
{
    printf("tx window / retransmission\n");
    arq_t a;
    arq_init(&a, 10);
    uint8_t d[4] = { 1, 2, 3, 4 };
    for (int i = 0; i < ARQ_WIN; i++) {
        CHECK(arq_push(&a, 0x70, i == 3 ? 3 : 0, false, 0, d, 4, 4, 0) != NULL);
    }
    CHECK(arq_push(&a, 0x70, 0, false, 0, d, 4, 4, 0) == NULL);   // window full
    arq_slot_t *s = arq_next_tx(&a);
    CHECK(s && s->seq == 13);                                    // prio 3 first
    int sent = 0;
    while ((s = arq_next_tx(&a))) {
        arq_mark_sent(&a, s, 1000);
        sent++;
    }
    CHECK(sent == ARQ_WIN);
    // peer received 10, 11, 13, 15 (base 12, bits: 13 -> bit0, 15 -> bit2)
    CHECK(arq_apply_sack(&a, 12, 0x5) == 4);
    CHECK(arq_turn_start(&a, 2000) == 0);
    int retx = 0;
    while ((s = arq_next_tx(&a))) {
        CHECK(s->seq == 12 || s->seq == 14 || s->seq == 16 || s->seq == 17);
        arq_mark_sent(&a, s, 3000);
        retx++;
    }
    CHECK(retx == 4 && a.tx_retx == 4);
    // retry limit: 4 tries -> given up at the turn after the 4th transmission
    for (int t = 0; t < 2; t++) {
        arq_turn_start(&a, 4000 + t * 1000);
        while ((s = arq_next_tx(&a))) {
            arq_mark_sent(&a, s, 4500 + t * 1000);
        }
    }
    CHECK(arq_turn_start(&a, 9000) == 4);
    CHECK(arq_free_slots(&a) == ARQ_WIN && a.tx_given_up == 4);
    // lost turns do not consume tries; the age limit still applies
    CHECK(arq_push(&a, 0x70, 0, false, 0, d, 4, 2, 50000) != NULL);
    for (int t = 0; t < 10; t++) {
        CHECK(arq_turn_lost(&a, 10000 + t * 1000) == 0);
        s = arq_next_tx(&a);
        CHECK(s != NULL);
        arq_mark_sent(&a, s, 10500 + t * 1000);
    }
    CHECK(arq_turn_lost(&a, 100000) == 1);
    CHECK(arq_free_slots(&a) == ARQ_WIN);
    // age limit counts from the first transmission, not from the push
    CHECK(arq_push(&a, 0x70, 0, false, 0, d, 4, 10, 5000) != NULL);
    CHECK(arq_expire(&a, 200000) == 0);
    s = arq_next_tx(&a);
    CHECK(s != NULL);
    arq_mark_sent(&a, s, 300000);
    CHECK(arq_expire(&a, 304999) == 0);
    CHECK(arq_expire(&a, 305000) == 1);
}

static void test_reasm(void)
{
    printf("fragmentation / reassembly\n");
    CHECK(reasm_frag_count(1) == 1 && reasm_frag_count(ARQ_FRAME_MAX) == 1 && reasm_frag_count(ARQ_FRAME_MAX + 1) == 2);
    CHECK(reasm_frag_count(REASM_MAX_PACKET) == 16 && reasm_frag_count(REASM_MAX_PACKET + 1) == 0);
    reasm_t r;
    reasm_init(&r);
    uint8_t pkt[1500];
    for (int i = 0; i < (int)sizeof(pkt); i++) {
        pkt[i] = (uint8_t)(i * 7);
    }
    uint8_t n = reasm_frag_count(sizeof(pkt));      // 7
    CHECK(n == 7);
    uint8_t *out = NULL;
    size_t olen = 0, oalloc = 0;
    // deliver in reverse order with one duplicate
    for (int k = n - 1; k >= 0; k--) {
        size_t off = (size_t)k * ARQ_FRAME_MAX;
        size_t len = k == n - 1 ? sizeof(pkt) - off : ARQ_FRAME_MAX;
        bool done = reasm_add(&r, (uint16_t)(500 + k), frag_field((uint8_t)k, n), 0x01, pkt + off, len, 10,
                              &out, &olen, &oalloc);
        if (k == 3) {
            CHECK(!reasm_add(&r, (uint16_t)(500 + k), frag_field((uint8_t)k, n), 0x01, pkt + off, len, 10,
                             &out, &olen, &oalloc));
        }
        CHECK(done == (k == 0));
    }
    CHECK(olen == sizeof(pkt) && memcmp(out, pkt, olen) == 0);
    reasm_release(out, oalloc);
    // bad sizes / timeout
    CHECK(!reasm_add(&r, 1, frag_field(0, 2), 0x01, pkt, 100, 0, &out, &olen, &oalloc));   // short non-last
    CHECK(!reasm_add(&r, 1, frag_field(0, 2), 0x01, pkt, ARQ_FRAME_MAX, 0, &out, &olen, &oalloc));
    CHECK(reasm_expire(&r, 5000000, 2000000) == 1 && r.timeouts == 1);
    reasm_clear(&r);
}

// Two ARQ endpoints over a channel losing loss_pct of all frames, with polled turns:
// A sends a turn of data, B answers with data + SACK, A applies it, and so on.
typedef struct {
    arq_t   arq;
    uint32_t delivered;
    uint8_t  seen[4096];
} end_t;

static void sim(int loss_pct, int frames)
{
    printf("lossy channel %d %% loss, %d frames each way\n", loss_pct, frames);
    static end_t a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    arq_init(&a.arq, 65530);   // exercise wrap-around
    arq_init(&b.arq, 40000);
    arq_set_rx_base(&a.arq, 40000);   // as exchanged in JOIN
    arq_set_rx_base(&b.arq, 65530);
    int queued_a = 0, queued_b = 0;
    int64_t now = 0;
    for (int turn = 0; turn < 20000 && (a.delivered < (uint32_t)frames || b.delivered < (uint32_t)frames ||
                                          arq_in_flight(&a.arq) || arq_in_flight(&b.arq)); turn++) {
        end_t *tx = (turn & 1) ? &b : &a;
        end_t *rx = (turn & 1) ? &a : &b;
        int *queued = (turn & 1) ? &queued_b : &queued_a;
        now += 1000;
        while (*queued < frames && arq_can_push(&tx->arq)) {
            uint8_t id[2] = { (uint8_t)(*queued >> 8), (uint8_t)*queued };
            arq_push(&tx->arq, 0x70, 0, false, 0, id, 2, 100, 0);
            (*queued)++;
        }
        arq_slot_t *s;
        uint16_t base, bits;
        arq_sack(&tx->arq, &base, &bits);   // SACK for the other direction, sent with every frame
        bool sack_arrived = false;
        int sent = 0;
        while ((s = arq_next_tx(&tx->arq)) && sent < 8) {
            arq_mark_sent(&tx->arq, s, now);
            sent++;
            if ((int)(rnd() % 100) < loss_pct) {
                continue;
            }
            if (!sack_arrived) {
                arq_apply_sack(&rx->arq, base, bits);
                arq_turn_start(&rx->arq, now);
                sack_arrived = true;
            }
            if (arq_rx(&rx->arq, s->seq) == ARQ_RX_DELIVER) {
                int id = s->data[0] << 8 | s->data[1];
                if (rx->seen[id]) {
                    s_failed++;
                    printf("  FAIL duplicate delivery of %d\n", id);
                }
                rx->seen[id] = 1;
                rx->delivered++;
            }
        }
        if (sent == 0 && (int)(rnd() % 100) >= loss_pct) {   // empty turn: a bare ACK
            arq_apply_sack(&rx->arq, base, bits);
            arq_turn_start(&rx->arq, now);
        } else if (sent && !sack_arrived) {
            arq_turn_lost(&rx->arq, now);    // the whole turn was lost: peer times out and retries
        }
    }
    CHECK(a.delivered == (uint32_t)frames && b.delivered == (uint32_t)frames);
    CHECK(arq_in_flight(&a.arq) == 0 && arq_in_flight(&b.arq) == 0);
    printf("  retx a=%lu b=%lu; delivered a=%lu b=%lu; skipped a=%lu b=%lu; inflight a=%d b=%d; dup a=%lu b=%lu\n", (unsigned long)a.arq.tx_retx, (unsigned long)b.arq.tx_retx, (unsigned long)a.delivered, (unsigned long)b.delivered, (unsigned long)a.arq.rx_skipped, (unsigned long)b.arq.rx_skipped, arq_in_flight(&a.arq), arq_in_flight(&b.arq), (unsigned long)a.arq.rx_dup, (unsigned long)b.arq.rx_dup);
}

int main(void)
{
    test_rx_window();
    test_tx_window();
    test_reasm();
    sim(0, 1000);
    sim(10, 2000);
    sim(40, 2000);
    printf(s_failed ? "FAILED: %d check(s)\n" : "all transport tests passed\n", s_failed);
    return s_failed ? 1 : 0;
}
