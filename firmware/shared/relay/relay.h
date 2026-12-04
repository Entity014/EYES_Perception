/* relay: moves TCP connections over a spilink (spec 2026-12-04, section 4).
 * SERVER (the C3): listens on a port, gives each accepted connection a channel and sends OPEN.
 * CLIENT (linkd on the Luckfox): on OPEN connects to 127.0.0.1:port (camd) and relays the bytes.
 * Single threaded, all sockets non-blocking: call relay_service() as often as the link is exchanged.
 * Flow control: each side grants the other RELAY_RING bytes of credit per channel and tops it up as it
 * writes to its socket, so a slow reader on one channel never stalls the others. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "spilink.h"

#define RELAY_CH 6           /* channels 0..5 carry connections */
#define RELAY_RING 8192      /* bytes buffered per channel, and the credit granted per channel */
#define RELAY_ECHO_CH 15     /* self-test channel: the SERVER sends every DATA back unchanged */

typedef enum { RELAY_SERVER, RELAY_CLIENT } relay_mode_t;

typedef struct {
    int fd;                  /* -1 = free */
    int peer_closed;         /* the peer sent CLOSE: close the socket after the buffered bytes are written */
    uint32_t credit;         /* bytes we may still send to the peer */
    uint32_t grant;          /* bytes written to the socket that the peer may send again */
    size_t out_off, out_len;
    uint8_t out[RELAY_RING];
} relay_ch_t;

typedef struct {
    sl_t link;
    relay_mode_t mode;
    int listen_fd;           /* SERVER only */
    uint16_t port;           /* SERVER: port listened on; CLIENT: port on 127.0.0.1 to connect to */
    int next_ch;             /* SERVER: channels are used round robin so a number is not reused at once */
    void (*on_echo)(void *ctx, const uint8_t *data, size_t len);   /* CLIENT: bytes echoed on RELAY_ECHO_CH */
    void *echo_ctx;
    relay_ch_t ch[RELAY_CH];
} relay_t;

/* SERVER: port 0 picks a free one (see relay_port). Returns 0, or -1 if the socket cannot be set up. */
int relay_init(relay_t *r, relay_mode_t mode, uint16_t port, uint8_t seed, uint32_t now_ms);
void relay_service(relay_t *r);
uint16_t relay_port(const relay_t *r);       /* SERVER: the port actually listened on */
int relay_open_count(const relay_t *r);      /* channels with a socket */
void relay_close(relay_t *r);
