/* relay: moves TCP connections over a spilink (spec 2026-12-04, section 4).
 * SERVER (the C3): listens on a port, gives each accepted connection a channel and sends OPEN.
 * CLIENT (linkd on the Luckfox): on OPEN connects to 127.0.0.1:port (camd) and relays the bytes.
 * Single threaded, all sockets non-blocking: call relay_service() after every SPI transaction.
 *
 * Flow control: each side grants the other RELAY_RING bytes of credit per channel and tops it up as it
 * writes to its socket, so a slow reader on one channel never stalls the others.
 * Closing: each side sends exactly one CLOSE per connection and a channel is reused only after the server
 * has received the client's CLOSE, so nothing from an old connection can reach a new one on the same number. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "spilink.h"

#define RELAY_CH 6           /* channels 0..5 carry connections */
#define RELAY_RING 8192      /* bytes buffered per channel, and the credit granted per channel */
#define RELAY_ECHO_CH 15     /* self-test channel: the SERVER sends every DATA back unchanged */
#define RELAY_CONNECT_MS 2000

/* Queue slots kept free for control messages, so data cannot starve OPEN, CREDIT and CLOSE. */
#define RELAY_KEEP_FOR_DATA 3     /* DATA is queued only while more than this many slots are free */
#define RELAY_KEEP_FOR_CREDIT 1   /* CREDIT likewise; OPEN and CLOSE may use the last slot */

typedef enum { RELAY_SERVER, RELAY_CLIENT } relay_mode_t;
typedef enum { CH_FREE = 0, CH_CONNECTING, CH_OPEN, CH_CLOSE_SEND, CH_CLOSE_WAIT } relay_state_t;

typedef struct {
    relay_state_t state;
    int fd;                  /* -1 unless CONNECTING or OPEN */
    int peer_closed;         /* OPEN: the peer sent CLOSE; write what is buffered, then close and answer */
    int reply;               /* CLOSE_SEND: the peer closed first, so the channel is free once our CLOSE is queued */
    uint32_t credit;         /* bytes we may still send to the peer */
    uint32_t grant;          /* bytes the peer may send (initial credit, or bytes already written to the socket) */
    uint32_t connect_ms;
    size_t out_off, out_len;
    uint8_t out[RELAY_RING];
} relay_ch_t;

typedef struct {
    sl_t link;
    relay_mode_t mode;
    int listen_fd;           /* SERVER only */
    uint16_t port;           /* SERVER: port listened on; CLIENT: port on 127.0.0.1 to connect to */
    int next_ch;             /* SERVER: next channel to try, so a number is not reused at once */
    int rr;                  /* channel served first in this pass, rotated so no channel starves the others */
    uint32_t now_ms;
    void (*on_echo)(void *ctx, const uint8_t *data, size_t len);   /* CLIENT: bytes echoed on RELAY_ECHO_CH */
    void *echo_ctx;
    relay_ch_t ch[RELAY_CH];
} relay_t;

/* SERVER: port 0 picks a free one (see relay_port). Returns 0, or -1 if the socket cannot be set up. */
int relay_init(relay_t *r, relay_mode_t mode, uint16_t port, uint8_t seed, uint32_t now_ms);
void relay_service(relay_t *r, uint32_t now_ms);
uint16_t relay_port(const relay_t *r);       /* SERVER: the port actually listened on */
int relay_open_count(const relay_t *r);      /* channels that are not free */
void relay_close(relay_t *r);
