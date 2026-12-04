#include "relay.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static void set_nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }
static int would_block(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

static void ch_free(relay_ch_t *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->peer_closed = 0;
    c->credit = c->grant = 0;
    c->out_off = c->out_len = 0;
}

static void put_u32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get_u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static int connect_local(uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }   /* loopback: immediate */
    set_nonblock(fd);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

static void send_credit(relay_t *r, int chan, uint32_t n) {
    uint8_t b[4];
    put_u32(b, n);
    sl_send(&r->link, SL_CREDIT, chan, b, 4);
}

static int on_msg(void *ctx, int type, int chan, const uint8_t *d, size_t len) {
    relay_t *r = ctx;
    if (chan == RELAY_ECHO_CH) {
        if (type != SL_DATA) return 0;
        if (r->mode == RELAY_SERVER) return sl_send(&r->link, SL_DATA, chan, d, len) == 0 ? 0 : -1;
        if (r->on_echo) r->on_echo(r->echo_ctx, d, len);
        return 0;
    }
    if (chan < 0 || chan >= RELAY_CH) return 0;
    relay_ch_t *c = &r->ch[chan];
    switch (type) {
    case SL_OPEN: {
        if (r->mode != RELAY_CLIENT) return 0;
        if (sl_space(&r->link) < 2) return -1;                  /* room for the answer first */
        ch_free(c);
        int fd = connect_local(r->port);
        if (fd < 0) { sl_send(&r->link, SL_CLOSE, chan, NULL, 0); return 0; }
        c->fd = fd;
        send_credit(r, chan, RELAY_RING);
        return 0;
    }
    case SL_CREDIT:
        if (len == 4 && c->fd >= 0) c->credit += get_u32(d);
        return 0;
    case SL_DATA:
        if (c->fd < 0 || c->peer_closed) return 0;              /* for a channel that is gone */
        if (len > RELAY_RING - c->out_len) return -1;           /* the peer broke its credit: try again later */
        if (c->out_off + c->out_len + len > RELAY_RING) {
            memmove(c->out, c->out + c->out_off, c->out_len);
            c->out_off = 0;
        }
        memcpy(c->out + c->out_off + c->out_len, d, len);
        c->out_len += len;
        return 0;
    case SL_CLOSE:
        c->peer_closed = 1;
        return 0;
    }
    return 0;
}

static void on_reset(void *ctx) {
    relay_t *r = ctx;
    for (int i = 0; i < RELAY_CH; i++) ch_free(&r->ch[i]);
}

int relay_init(relay_t *r, relay_mode_t mode, uint16_t port, uint8_t seed, uint32_t now_ms) {
    memset(r, 0, sizeof *r);
    r->mode = mode;
    r->port = port;
    r->listen_fd = -1;
    for (int i = 0; i < RELAY_CH; i++) r->ch[i].fd = -1;
    sl_init(&r->link, r, on_msg, on_reset, seed, now_ms);
    if (mode == RELAY_SERVER) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return -1;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        socklen_t al = sizeof a;
        if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(fd, 4) != 0 ||
            getsockname(fd, (struct sockaddr *)&a, &al) != 0) { close(fd); return -1; }
        set_nonblock(fd);
        r->listen_fd = fd;
        r->port = ntohs(a.sin_port);
    }
    return 0;
}

uint16_t relay_port(const relay_t *r) { return r->port; }

int relay_open_count(const relay_t *r) {
    int n = 0;
    for (int i = 0; i < RELAY_CH; i++) n += r->ch[i].fd >= 0;
    return n;
}

static void fail_channel(relay_t *r, int i) {          /* the socket broke: tell the peer and free the channel */
    sl_send(&r->link, SL_CLOSE, i, NULL, 0);
    ch_free(&r->ch[i]);
}

void relay_service(relay_t *r) {
    if (!sl_running(&r->link)) return;
    if (r->mode == RELAY_SERVER && r->listen_fd >= 0) {
        while (sl_space(&r->link) >= 2) {
            int i = -1;
            for (int k = 0; k < RELAY_CH; k++) {
                int j = (r->next_ch + k) % RELAY_CH;
                if (r->ch[j].fd < 0) { i = j; break; }
            }
            if (i < 0) break;
            int fd = accept(r->listen_fd, NULL, NULL);
            if (fd < 0) break;
            set_nonblock(fd);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            ch_free(&r->ch[i]);
            r->ch[i].fd = fd;
            r->next_ch = (i + 1) % RELAY_CH;
            sl_send(&r->link, SL_OPEN, i, NULL, 0);
            send_credit(r, i, RELAY_RING);
        }
    }
    for (int i = 0; i < RELAY_CH; i++) {
        relay_ch_t *c = &r->ch[i];
        if (c->fd < 0) continue;
        if (c->out_len) {                               /* peer -> socket */
            ssize_t n = send(c->fd, c->out + c->out_off, c->out_len, MSG_NOSIGNAL);
            if (n > 0) {
                c->out_off += (size_t)n;
                c->out_len -= (size_t)n;
                c->grant += (uint32_t)n;
                if (!c->out_len) c->out_off = 0;
            } else if (n < 0 && !would_block()) {
                fail_channel(r, i);
                continue;
            }
        }
        if (c->grant && sl_space(&r->link) > 0) {
            send_credit(r, i, c->grant);
            c->grant = 0;
        }
        if (c->peer_closed && !c->out_len) {
            ch_free(c);
            continue;
        }
        if (!c->peer_closed && c->credit > 0 && sl_space(&r->link) > 0) {   /* socket -> peer */
            uint8_t buf[SL_MAX_PAYLOAD];
            size_t want = c->credit < SL_MAX_PAYLOAD ? c->credit : SL_MAX_PAYLOAD;
            ssize_t n = recv(c->fd, buf, want, 0);
            if (n > 0) {
                sl_send(&r->link, SL_DATA, i, buf, (size_t)n);
                c->credit -= (uint32_t)n;
            } else if (n == 0 || !would_block()) {
                fail_channel(r, i);
            }
        }
    }
}

void relay_close(relay_t *r) {
    for (int i = 0; i < RELAY_CH; i++) ch_free(&r->ch[i]);
    if (r->listen_fd >= 0) close(r->listen_fd);
    r->listen_fd = -1;
}
