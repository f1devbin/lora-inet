// Host unit test: frame header encode/decode and duty-cycle accounting.
// Run: make -C tests/host
#include <stdio.h>
#include <string.h>

#include "link/frame.h"
#include "radio/duty.h"
#include "radio/lora_params.h"

static int s_failed;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);             \
            s_failed++;                                                          \
        }                                                                        \
    } while (0)

static void test_frame_roundtrip(void)
{
    printf("frame header roundtrip\n");
    frame_hdr_t in = {
        .flags = FF_ACKREQ | (3 << FF_PRIO_SHIFT) | FF_RELAY_OK, .dst = 7, .src = ADDR_SERVER,
        .net_id = 0x5A3C, .type = FT_PING, .seq = 0xBEEF, .frag = 0x21, .ctr = 0x01020304,
        .hop_limit = 2, .hops = 1, .last_hop = 9,
    };
    uint8_t buf[32];
    size_t n = frame_encode_hdr(&in, buf);
    CHECK(n == FRAME_HDR_LEN);
    CHECK(buf[0] == 0xA2);                       // magic 0xA, version 2
    CHECK(buf[2] == 0x5A && buf[3] == 0x3C);     // big-endian net id
    CHECK(buf[7] == 0xBE && buf[8] == 0xEF);     // big-endian seq
    CHECK(buf[10] == 0x01 && buf[13] == 0x04);   // big-endian ctr
    CHECK(buf[14] == 0x21);                      // hop_limit 2, hops 1
    frame_hdr_t out;
    CHECK(frame_decode_hdr(buf, n, &out) == FRAME_HDR_LEN);
    CHECK(out.flags == in.flags && out.dst == 7 && out.src == ADDR_SERVER && out.type == FT_PING);
    CHECK(out.seq == 0xBEEF && out.frag == 0x21 && out.ctr == 0x01020304);
    CHECK(out.hop_limit == 2 && out.hops == 1 && out.last_hop == 9 && out.net_id == 0x5A3C);
    CHECK(frame_trailer_len(0) == FRAME_HOPTAG_LEN);
    CHECK(frame_trailer_len(FF_ENC) == FRAME_HOPTAG_LEN + FRAME_AEAD_TAG_LEN);
    // largest data frame: header + SACK + payload + AEAD tag + hop tag fills 255 B
    CHECK(FRAME_HDR_LEN + FRAME_SACK_LEN + 223 + FRAME_AEAD_TAG_LEN + FRAME_HOPTAG_LEN == FRAME_MAX_LEN);
    CHECK(frame_prio(&out) == 3);
}

static void test_frame_sack(void)
{
    printf("frame header with SACK\n");
    frame_hdr_t in = { .flags = FF_SACK, .type = FT_ACK, .ack_base = 0x1234, .ack_bitmap = 0x8001 };
    uint8_t buf[32];
    size_t n = frame_encode_hdr(&in, buf);
    CHECK(n == FRAME_HDR_LEN + FRAME_SACK_LEN);
    frame_hdr_t out;
    CHECK(frame_decode_hdr(buf, n, &out) == (int)n);
    CHECK(out.ack_base == 0x1234 && out.ack_bitmap == 0x8001);
    CHECK(frame_decode_hdr(buf, n - 1, &out) == FRAME_ERR_SHORT);
}

static void test_frame_errors(void)
{
    printf("frame header errors\n");
    uint8_t buf[FRAME_HDR_LEN] = { 0 };
    frame_hdr_t out;
    buf[0] = 0x3C;                                // Meshtastic-like / random data
    CHECK(frame_decode_hdr(buf, sizeof(buf), &out) == FRAME_ERR_MAGIC);
    buf[0] = 0xA1;                                // our magic, version 1 (old firmware)
    CHECK(frame_decode_hdr(buf, sizeof(buf), &out) == FRAME_ERR_VERSION);
    buf[0] = 0xA2;
    CHECK(frame_decode_hdr(buf, FRAME_HDR_LEN - 1, &out) == FRAME_ERR_SHORT);
    CHECK(frame_decode_hdr(buf, 0, &out) == FRAME_ERR_SHORT);
}

static void test_duty(void)
{
    printf("duty cycle window\n");
    duty_window_t w;
    duty_reset(&w);
    CHECK(duty_budget_us(DUTY_LIMIT_OFF) == UINT32_MAX);
    CHECK(duty_budget_us(DUTY_LIMIT_10) == 360000000u);
    CHECK(duty_budget_us(DUTY_LIMIT_1) == 36000000u);

    uint32_t t = 1000;
    CHECK(duty_allows(&w, t, 1000000, DUTY_LIMIT_OFF));
    // 1 %: 36 s per hour. Use 35 s, then 1.5 s must be refused, 0.5 s allowed.
    for (int i = 0; i < 35; i++) {
        duty_add(&w, t + (uint32_t)i * 60, 1000000);   // one second per minute
    }
    uint32_t now = t + 34 * 60;
    CHECK(duty_used_us(&w, now) == 35000000u);
    CHECK(!duty_allows(&w, now, 1500000, DUTY_LIMIT_1));
    CHECK(duty_allows(&w, now, 1000000, DUTY_LIMIT_1));
    CHECK(duty_allows(&w, now, 1500000, DUTY_LIMIT_10));
    // After the first entries leave the window, budget comes back.
    uint32_t later = t + 60 * 60 + 5 * 60;           // > 1 h after the first minutes
    CHECK(duty_used_us(&w, later) < 35000000u);
    CHECK(duty_allows(&w, later, 1500000, DUTY_LIMIT_1));
    // A gap longer than the window clears everything.
    CHECK(duty_used_us(&w, later + 2 * 3600) == 0);
}

int main(void)
{
    test_frame_roundtrip();
    test_frame_sack();
    test_frame_errors();
    test_duty();
    printf(s_failed ? "FAILED: %d check(s)\n" : "all link tests passed\n", s_failed);
    return s_failed ? 1 : 0;
}
