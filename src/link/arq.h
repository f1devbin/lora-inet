#pragma once
// Selective-repeat ARQ for one peer and both directions (pure C, host unit test).
//
// Sender: up to ARQ_WIN frames in flight. Every reliable frame carries a 16-bit seq. The peer's
// SACK (ack_base + 16-bit bitmap, piggybacked in the frame header) frees acknowledged frames.
// Retransmission is turn driven (the MAC is server polled): when the peer's turn starts and its
// SACK does not cover a frame we sent before, the frame is marked for retransmission. A frame is
// given up after its retry limit or age limit; the receiver slides past such holes on its own.
//
// Receiver: rx_base = next expected seq (everything older is done); bit i of rx_bits = frame
// rx_base + 1 + i received. Frames are delivered immediately (no reordering): the IP tunnel
// and the data channel do not need in-order delivery, reassembly works on fragment indices.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ARQ_WIN          8
#define ARQ_SACK_BITS    16
#define ARQ_FRAME_MAX    223   // payload per frame: 255 - 16 header - 4 SACK - 8 AEAD tag - 4 hop tag

typedef struct {
    bool     used;
    bool     need_tx;      // never sent, or not covered by the peer's last SACK
    uint8_t  tries;        // transmissions so far
    uint8_t  max_tries;
    uint8_t  prio;
    uint8_t  type;
    uint8_t  frag;         // header frag field
    bool     is_frag;
    uint16_t seq;
    uint8_t  len;
    int64_t  first_tx_us;  // 0 = not sent yet
    int64_t  last_tx_us;
    int64_t  max_age_us;   // age limit counted from the first transmission (0 = none)
    int64_t  expire_us;    // set at the first transmission (0 = not sent yet / no limit)
    uint8_t  data[ARQ_FRAME_MAX];
} arq_slot_t;

typedef struct {
    // tx
    uint16_t   next_seq;
    arq_slot_t win[ARQ_WIN];
    uint32_t   tx_new;
    uint32_t   tx_retx;
    uint32_t   tx_acked;
    uint32_t   tx_given_up;
    // rx
    bool       rx_started;
    uint16_t   rx_base;
    uint16_t   rx_bits;
    uint32_t   rx_delivered;
    uint32_t   rx_dup;
    uint32_t   rx_skipped;   // holes abandoned by sliding
} arq_t;

typedef enum {
    ARQ_RX_DELIVER = 0,
    ARQ_RX_DUPLICATE,
} arq_rx_result_t;

void     arq_init(arq_t *a, uint16_t first_seq);
// The receiver must know the peer's first seq (exchanged in JOIN): otherwise a lost first frame
// would fall below rx_base and look acknowledged.
void     arq_set_rx_base(arq_t *a, uint16_t first_seq);
int      arq_free_slots(const arq_t *a);
// Room for a new frame: a free slot and the new seq within 16 of the oldest frame in flight.
bool     arq_can_push(const arq_t *a);
// Adds a new frame; returns the slot or NULL if the window is full.
arq_slot_t *arq_push(arq_t *a, uint8_t type, uint8_t prio, bool is_frag, uint8_t frag,
                     const uint8_t *data, uint8_t len, uint8_t max_tries, int64_t max_age_us);
// Next frame to transmit (highest prio, oldest seq first, retransmissions before new frames of the
// same prio), or NULL. The caller transmits it and calls arq_mark_sent().
arq_slot_t *arq_next_tx(arq_t *a);
void     arq_mark_sent(arq_t *a, arq_slot_t *s, int64_t now_us);
// Applies the peer's SACK. Returns the number of frames newly acknowledged.
int      arq_apply_sack(arq_t *a, uint16_t ack_base, uint16_t ack_bits);
// Peer's turn started: everything sent before and still unacknowledged goes again;
// frames over their retry or age limit are given up. Returns the number given up.
int      arq_turn_start(arq_t *a, int64_t now_us);
// The whole turn got no answer (peer missed the POLL or its reply was lost): everything
// in flight goes again, but the transmission does not count as a try because it carried
// no information. Frames are still bounded by their age limit. Returns the number given up.
int      arq_turn_lost(arq_t *a, int64_t now_us);
// Gives up frames past their age limit (also between turns). Returns the number given up.
int      arq_expire(arq_t *a, int64_t now_us);
bool     arq_pending(const arq_t *a);           // any frame still waiting for (re)transmission
int      arq_in_flight(const arq_t *a);

arq_rx_result_t arq_rx(arq_t *a, uint16_t seq);
void     arq_sack(const arq_t *a, uint16_t *ack_base, uint16_t *ack_bits);
