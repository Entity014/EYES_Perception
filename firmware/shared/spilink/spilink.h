/* spilink: reliable message link over fixed-size full-duplex SPI frames (spec 2026-12-04, section 4).
 * Pure state machine: no I/O, no clock of its own, no allocation. Both ends use the same code; the SPI
 * master calls sl_prepare + sl_receive once per transaction, the slave once per completed transaction.
 *
 * Frame, 1024 bytes:  [0] 0xA5  [1] type | flags  [2] chan  [3] seq  [4] ack (next seq expected)
 *                     [5] gen   [6..7] len (LE)   [8..1021] payload   [1022..1023] CRC-16/CCITT-FALSE (BE)
 * Reliability: go-back-N, window SL_WIN. Restart: RESET frames carry a generation byte; a frame is accepted
 * only if its generation is the one learned from the peer's RESET. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define SL_FRAME 1024
#define SL_HDR 8
#define SL_MAX_PAYLOAD 1014
#define SL_WIN 4        /* frames in flight */
#define SL_QUEUE 10     /* messages waiting to be sent or acked; must be >= SL_WIN + 4 so data keeps the window full */
#define SL_STALL 8      /* transactions without ack progress before sending again from the oldest unacked */
#define SL_SILENCE_MS 3000

enum { SL_IDLE = 0, SL_OPEN = 1, SL_DATA = 2, SL_CLOSE = 3, SL_RESET = 4, SL_CREDIT = 5 };

typedef struct {
    uint8_t type, chan;
    uint16_t len;
    uint8_t data[SL_MAX_PAYLOAD];
} sl_msg_t;

typedef struct sl sl_t;
struct sl {
    /* on_msg: return 0 = taken, -1 = busy (the frame is not acked and the peer sends it again). */
    int (*on_msg)(void *ctx, int type, int chan, const uint8_t *data, size_t len);
    void (*on_reset)(void *ctx);   /* the link restarted: every channel is gone */
    void *ctx;
    int running;                   /* 0 = RESYNC (exchanging RESET), 1 = RUN */
    uint8_t my_gen, peer_gen;      /* peer_gen 0 = not learned yet */
    uint32_t tx_acked, tx_next, tx_hi, tx_count, rx_expect;
    int stall, rx_more, reset_hits;
    uint32_t rx_ok, rx_bad, resends;   /* resends: times the oldest unacked frame was sent again */
    uint32_t _unused_;        /* frames that passed / failed the magic, CRC and length checks (for diagnosing wiring) */
    uint32_t last_rx_ms;
    sl_msg_t q[SL_QUEUE];
};

uint16_t sl_crc16(const uint8_t *p, size_t n);
void sl_init(sl_t *l, void *ctx, int (*on_msg)(void *, int, int, const uint8_t *, size_t),
             void (*on_reset)(void *), uint8_t seed, uint32_t now_ms);
void sl_prepare(sl_t *l, uint8_t *out);                       /* out: SL_FRAME bytes, the next frame to transmit */
void sl_receive(sl_t *l, const uint8_t *in, uint32_t now_ms); /* in: SL_FRAME bytes, whatever was clocked in */
void sl_tick(sl_t *l, uint32_t now_ms);                                /* call about every 100 ms */
int sl_send(sl_t *l, int type, int chan, const void *data, size_t len); /* 0 = queued, -1 = no room or not running */
int sl_space(const sl_t *l);                                           /* free queue slots; 0 unless running */
int sl_running(const sl_t *l);
int sl_busy(const sl_t *l);                                            /* frames to exchange right now (master: do not sleep) */
