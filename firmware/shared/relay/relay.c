#include "relay.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static void set_nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }
static int would_block(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }

static void ch_reset(relay_ch_t *c) {
    if (c->fd >= 0) close(c->fd);
    c->state = CH_FREE;
    c->fd = -1;
    c->peer_closed = c->reply = 0;
    c->credit = c->grant = c->connect_ms = 0;
    c->out_off = c->out_len = 0;
}

/* Our side is done with the socket: close it and owe the peer a CLOSE. */
static void ch_local_close(relay_ch_t *c, int reply) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->state = CH_CLOSE_SEND;
    c->reply = reply;
    c->peer_closed = 0;
    c->credit = c->grant = 0;
    c->out_off = c->out_len = 0;
}

static void put_u32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get_u32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

/* Start a non-blocking connect to camd. Returns 1 connected, 0 in progress, -1 failed (no socket left). */
static int connect_start(int *out_fd, uint16_t port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    set_nonblock(fd);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* Small receive buffer, set before connect: with the default one camd could park megabytes of live video here
     * and the picture would run seconds behind. The limit pushes the backlog back into camd, which drops frames. */
    int rcvbuf = 8 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    *out_fd = fd;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0) return 1;
    if (errno == EINPROGRESS) return 0;
    close(fd);
    *out_fd = -1;
    return -1;
}

static void open_channel(relay_ch_t *c) {
    c->state = CH_OPEN;
    c->grant = RELAY_RING;                    /* the peer may send this much; sent as a CREDIT message */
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
        if (r->mode != RELAY_CLIENT || c->state != CH_FREE) return 0;
        int fd = -1, rc = connect_start(&fd, r->port);
        if (rc < 0) {
            c->state = CH_CLOSE_SEND;             /* camd is not there: tell the C3, which will answer with its CLOSE */
            return 0;
        }
        c->fd = fd;
        c->connect_ms = r->now_ms;
        if (rc == 1) open_channel(c);
        else c->state = CH_CONNECTING;
        return 0;
    }
    case SL_CREDIT:
        if ((c->state == CH_OPEN || c->state == CH_CONNECTING) && len == 4) {
            uint32_t n = get_u32(d);
            c->credit = n > RELAY_RING - c->credit ? RELAY_RING : c->credit + n;   /* never above the peer's ring */
        }
        return 0;
    case SL_DATA:
        if (c->state != CH_OPEN || c->peer_closed) return 0;     /* for a channel that is closing: drop */
        if (len > RELAY_RING - c->out_len) return -1;             /* the peer broke its credit: try again later */
        if (c->out_off + c->out_len + len > RELAY_RING) {
            memmove(c->out, c->out + c->out_off, c->out_len);
            c->out_off = 0;
        }
        memcpy(c->out + c->out_off + c->out_len, d, len);
        c->out_len += len;
        return 0;
    case SL_CLOSE:
        switch (c->state) {
        case CH_OPEN: c->peer_closed = 1; break;                   /* drain, then close and answer */
        case CH_CONNECTING: ch_local_close(c, 1); break;
        case CH_CLOSE_SEND: c->reply = 1; break;                   /* both closed: our CLOSE frees the channel */
        case CH_CLOSE_WAIT: ch_reset(c); break;                    /* the handshake is complete */
        case CH_FREE: break;
        }
        return 0;
    }
    return 0;
}

static void on_reset(void *ctx) {
    relay_t *r = ctx;
    for (int i = 0; i < RELAY_CH; i++) ch_reset(&r->ch[i]);
}

int relay_init(relay_t *r, relay_mode_t mode, uint16_t port, uint8_t seed, uint32_t now_ms) {
    memset(r, 0, sizeof *r);
    r->mode = mode;
    r->port = port;
    r->listen_fd = -1;
    r->now_ms = now_ms;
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
    for (int i = 0; i < RELAY_CH; i++) n += r->ch[i].state != CH_FREE;
    return n;
}

static void send_credit(relay_t *r, int chan, uint32_t n) {
    uint8_t b[4];
    put_u32(b, n);
    sl_send(&r->link, SL_CREDIT, chan, b, 4);
}

/* Returns 1 if it queued DATA (the one slot a transaction frees), so the caller can pass the turn on. */
static int service_channel(relay_t *r, int i) {
    relay_ch_t *c = &r->ch[i];
    switch (c->state) {
    case CH_FREE:
    case CH_CLOSE_WAIT:
        return 0;
    case CH_CLOSE_SEND:
        if (sl_space(&r->link) > 0 && sl_send(&r->link, SL_CLOSE, i, NULL, 0) == 0) {
            if (c->reply) ch_reset(c);
            else c->state = CH_CLOSE_WAIT;
        }
        return 0;
    case CH_CONNECTING: {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(c->fd, &wfds);
        struct timeval tv = { 0, 0 };
        int err = 0;
        socklen_t el = sizeof err;
        if (select(c->fd + 1, NULL, &wfds, NULL, &tv) > 0) {
            if (getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) open_channel(c);
            else ch_local_close(c, 0);
        } else if ((uint32_t)(r->now_ms - c->connect_ms) > RELAY_CONNECT_MS) {
            ch_local_close(c, 0);                 /* camd does not accept: give up instead of blocking */
        }
        return 0;
    }
    case CH_OPEN:
        break;
    }
    if (c->out_len) {                                                   /* peer -> socket */
        ssize_t n = send(c->fd, c->out + c->out_off, c->out_len, MSG_NOSIGNAL);
        if (n > 0) {
            c->out_off += (size_t)n;
            c->out_len -= (size_t)n;
            c->grant += (uint32_t)n;
            if (!c->out_len) c->out_off = 0;
        } else if (n < 0 && !would_block()) {
            ch_local_close(c, 0);
            return 0;
        }
    }
    if (c->grant && sl_space(&r->link) > RELAY_KEEP_FOR_CREDIT) {
        send_credit(r, i, c->grant);
        c->grant = 0;
    }
    if (c->peer_closed && !c->out_len) {
        ch_local_close(c, 1);
        return 0;
    }
    if (!c->peer_closed && c->credit > 0 && sl_space(&r->link) > RELAY_KEEP_FOR_DATA) {   /* socket -> peer */
        uint8_t buf[SL_MAX_PAYLOAD];
        size_t want = c->credit < SL_MAX_PAYLOAD ? c->credit : SL_MAX_PAYLOAD;
        ssize_t n = recv(c->fd, buf, want, 0);
        if (n > 0) {
            sl_send(&r->link, SL_DATA, i, buf, (size_t)n);
            c->credit -= (uint32_t)n;
            return 1;
        } else if (n == 0 || !would_block()) {
            ch_local_close(c, 0);
        }
    }
    return 0;
}

void relay_service(relay_t *r, uint32_t now_ms) {
    r->now_ms = now_ms;
    if (!sl_running(&r->link)) return;
    if (r->mode == RELAY_SERVER && r->listen_fd >= 0) {
        while (sl_space(&r->link) > 0) {
            int i = -1;
            for (int k = 0; k < RELAY_CH; k++) {
                int j = (r->next_ch + k) % RELAY_CH;
                if (r->ch[j].state == CH_FREE) { i = j; break; }
            }
            if (i < 0) break;
            int fd = accept(r->listen_fd, NULL, NULL);
            if (fd < 0) break;
            set_nonblock(fd);
            int one = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
            r->ch[i].fd = fd;
            open_channel(&r->ch[i]);
            r->next_ch = (i + 1) % RELAY_CH;
            sl_send(&r->link, SL_OPEN, i, NULL, 0);
        }
    }
    int served = -1;
    for (int k = 0; k < RELAY_CH; k++) {
        int i = (r->rr + k) % RELAY_CH;
        if (service_channel(r, i) && served < 0) served = i;
    }
    r->rr = ((served >= 0 ? served : r->rr) + 1) % RELAY_CH;      /* the next turn starts after the channel that just sent */
}

void relay_close(relay_t *r) {
    for (int i = 0; i < RELAY_CH; i++) ch_reset(&r->ch[i]);
    if (r->listen_fd >= 0) close(r->listen_fd);
    r->listen_fd = -1;
}
