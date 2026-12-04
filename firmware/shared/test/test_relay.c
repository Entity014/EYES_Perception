#include "test.h"
#include "bus.h"
#include "../relay/relay.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

/* S = the SERVER relay (the C3, SPI slave), C = the CLIENT relay (linkd, SPI master). The origin plays camd,
 * "phones" connect to S. Everything runs in one thread: step() is one SPI transaction plus both services. */
static relay_t S, C;
static fault_t FS, FC;
static uint32_t now_ms;
static int origin_fd = -1;
static uint16_t origin_port;

static uint8_t pat(int salt, uint32_t i) { return (uint8_t)(i * 131u + (uint32_t)salt * 17u + (i >> 9)); }
static void nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK); }

/* ---- origin ---- */
typedef enum { ORIGIN_ECHO, ORIGIN_SERVE } origin_mode_t;
typedef struct { int fd; uint32_t sent; uint8_t buf[65536]; size_t len; } oconn_t;
static oconn_t oc[16];
static origin_mode_t omode;
static uint32_t serve_bytes;

static void origin_start(origin_mode_t m, uint32_t n) {
    omode = m;
    serve_bytes = n;
    origin_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof a;
    bind(origin_fd, (struct sockaddr *)&a, sizeof a);
    listen(origin_fd, 16);
    getsockname(origin_fd, (struct sockaddr *)&a, &al);
    origin_port = ntohs(a.sin_port);
    nonblock(origin_fd);
    for (int i = 0; i < 16; i++) oc[i].fd = -1;
}
static void origin_stop(void) {
    for (int i = 0; i < 16; i++) if (oc[i].fd >= 0) { close(oc[i].fd); oc[i].fd = -1; }
    if (origin_fd >= 0) close(origin_fd);
    origin_fd = -1;
}
static int origin_conns(void) { int n = 0; for (int i = 0; i < 16; i++) n += oc[i].fd >= 0; return n; }
static void origin_service(void) {
    for (;;) {
        int fd = accept(origin_fd, NULL, NULL);
        if (fd < 0) break;
        nonblock(fd);
        for (int i = 0; i < 16; i++) if (oc[i].fd < 0) { memset(&oc[i], 0, sizeof oc[i]); oc[i].fd = fd; break; }
    }
    for (int i = 0; i < 16; i++) {
        oconn_t *o = &oc[i];
        if (o->fd < 0) continue;
        if (omode == ORIGIN_ECHO) {
            if (o->len < sizeof o->buf) {
                ssize_t n = recv(o->fd, o->buf + o->len, sizeof o->buf - o->len, 0);
                if (n > 0) o->len += (size_t)n;
                else if (n == 0) { close(o->fd); o->fd = -1; continue; }
            }
            if (o->len) {
                ssize_t n = send(o->fd, o->buf, o->len, MSG_NOSIGNAL);
                if (n > 0) { memmove(o->buf, o->buf + n, o->len - (size_t)n); o->len -= (size_t)n; }
            }
        } else {                                   /* wait for the request, send serve_bytes, close */
            char tmp[64];
            if (o->sent == 0 && o->len == 0) {
                ssize_t n = recv(o->fd, tmp, sizeof tmp, 0);
                if (n > 0) o->len = 1;
                else if (n == 0) { close(o->fd); o->fd = -1; }
                continue;
            }
            while (o->sent < serve_bytes) {
                uint8_t b[1500];
                uint32_t n = serve_bytes - o->sent < sizeof b ? serve_bytes - o->sent : (uint32_t)sizeof b;
                for (uint32_t j = 0; j < n; j++) b[j] = pat(99, o->sent + j);
                ssize_t w = send(o->fd, b, n, MSG_NOSIGNAL);
                if (w <= 0) break;
                o->sent += (uint32_t)w;
                if ((uint32_t)w < n) break;
            }
            if (o->sent >= serve_bytes) { close(o->fd); o->fd = -1; }
        }
    }
}

/* ---- phones ---- */
typedef struct { int fd; int salt; uint32_t sent, total, got; int eof, bad, echo; } phone_t;
static phone_t ph[8];
static void phone_open(phone_t *p, int salt, uint32_t total, int echo) {
    memset(p, 0, sizeof *p);
    p->salt = salt; p->total = total; p->echo = echo;
    p->fd = socket(AF_INET, SOCK_STREAM, 0);
    nonblock(p->fd);                       /* before connect: a full listen backlog must not block the test */
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(relay_port(&S)), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    connect(p->fd, (struct sockaddr *)&a, sizeof a);
}
static void phone_service(phone_t *p) {
    if (p->fd < 0) return;
    if (p->echo) {
        while (p->sent < p->total) {
            uint8_t b[1400];
            uint32_t n = p->total - p->sent < sizeof b ? p->total - p->sent : (uint32_t)sizeof b;
            for (uint32_t j = 0; j < n; j++) b[j] = pat(p->salt, p->sent + j);
            ssize_t w = send(p->fd, b, n, MSG_NOSIGNAL);
            if (w <= 0) break;
            p->sent += (uint32_t)w;
            if ((uint32_t)w < n) break;
        }
    } else if (!p->sent) {
        if (send(p->fd, "GET\n", 4, MSG_NOSIGNAL) == 4) p->sent = 4;
    }
    uint8_t b[4096];
    ssize_t n = recv(p->fd, b, sizeof b, 0);
    if (n > 0) {
        int salt = p->echo ? p->salt : 99;
        for (ssize_t j = 0; j < n; j++) if (b[j] != pat(salt, p->got + (uint32_t)j)) { p->bad++; break; }
        p->got += (uint32_t)n;
    } else if (n == 0 || errno == ECONNRESET || errno == EPIPE) {
        p->eof = 1;
    }
}
static void phones_close(void) { for (int i = 0; i < 8; i++) if (ph[i].fd >= 0) { close(ph[i].fd); ph[i].fd = -1; } }

/* ---- the bus ---- */
static void step(void) {
    uint8_t tc[SL_FRAME], ts[SL_FRAME];
    sl_prepare(&C.link, tc);
    sl_prepare(&S.link, ts);
    fault(&FC, tc);
    fault(&FS, ts);
    sl_receive(&S.link, tc, now_ms);
    sl_receive(&C.link, ts, now_ms);
    relay_service(&S);
    relay_service(&C);
    origin_service();
    for (int i = 0; i < 8; i++) if (ph[i].fd >= 0) phone_service(&ph[i]);
    now_ms++;
}

static void setup(origin_mode_t m, uint32_t n, int drop, int corrupt, int dup) {
    phones_close();
    origin_stop();
    relay_close(&S);
    relay_close(&C);
    memset(ph, 0, sizeof ph);
    for (int i = 0; i < 8; i++) ph[i].fd = -1;
    origin_start(m, n);
    now_ms = 1000;
    memset(&FS, 0, sizeof FS); memset(&FC, 0, sizeof FC);
    FS.rng = 3; FC.rng = 8;
    FS.drop = FC.drop = drop; FS.corrupt = FC.corrupt = corrupt; FS.dup = FC.dup = dup;
    relay_init(&S, RELAY_SERVER, 0, 40, now_ms);
    relay_init(&C, RELAY_CLIENT, origin_port, 120, now_ms);
    for (int i = 0; i < 20 && !(sl_running(&S.link) && sl_running(&C.link)); i++) step();
}

static int all_echoed(int n, uint32_t total) {
    for (int i = 0; i < n; i++) if (ph[i].got != total) return 0;
    return 1;
}

static void echo_one_connection(void) {
    setup(ORIGIN_ECHO, 0, 0, 0, 0);
    CHECK(sl_running(&S.link) && sl_running(&C.link));
    phone_open(&ph[0], 1, 300000, 1);
    int guard = 0;
    while (!all_echoed(1, 300000) && guard++ < 100000) step();
    CHECK_EQ(ph[0].got, 300000);
    CHECK_EQ(ph[0].bad, 0);
}

static void four_connections_over_a_lossy_bus(void) {
    setup(ORIGIN_ECHO, 0, 10, 5, 5);
    for (int i = 0; i < 4; i++) phone_open(&ph[i], i + 1, 150000, 1);
    int guard = 0;
    while (!all_echoed(4, 150000) && guard++ < 400000) step();
    for (int i = 0; i < 4; i++) { CHECK_EQ(ph[i].got, 150000); CHECK_EQ(ph[i].bad, 0); }
}

static void response_then_close_reaches_the_phone(void) {
    setup(ORIGIN_SERVE, 100000, 3, 2, 2);
    phone_open(&ph[0], 0, 0, 0);
    int guard = 0;
    while (!ph[0].eof && guard++ < 200000) step();
    CHECK(ph[0].eof);
    CHECK_EQ(ph[0].got, 100000);                                         /* every byte arrives before the close */
    CHECK_EQ(ph[0].bad, 0);
    for (int i = 0; i < 200; i++) step();
    CHECK_EQ(relay_open_count(&S), 0);
    CHECK_EQ(relay_open_count(&C), 0);
}

static void phone_closes_early(void) {
    setup(ORIGIN_ECHO, 0, 0, 0, 0);
    phone_open(&ph[0], 1, 10000, 1);
    for (int i = 0; i < 40; i++) step();
    close(ph[0].fd); ph[0].fd = -1;
    for (int i = 0; i < 300; i++) step();
    CHECK_EQ(relay_open_count(&S), 0);
    CHECK_EQ(relay_open_count(&C), 0);
    CHECK_EQ(origin_conns(), 0);                                         /* camd saw the close too */
    phone_open(&ph[1], 2, 5000, 1);                                      /* and the link still works */
    int guard = 0;
    while (ph[1].got != 5000 && guard++ < 20000) step();
    CHECK_EQ(ph[1].got, 5000);
}

static void linkd_restart_drops_connections_and_recovers(void) {
    setup(ORIGIN_ECHO, 0, 2, 1, 1);
    phone_open(&ph[0], 1, 400000, 1);
    for (int i = 0; i < 300; i++) step();
    CHECK(ph[0].got > 0 && ph[0].got < 400000);
    relay_close(&C);                                                     /* linkd was restarted */
    relay_init(&C, RELAY_CLIENT, origin_port, 77, now_ms);
    int guard = 0;
    while (!ph[0].eof && guard++ < 5000) step();
    CHECK(ph[0].eof);
    guard = 0;
    while (!(sl_running(&S.link) && sl_running(&C.link)) && guard++ < 200) step();
    CHECK(sl_running(&S.link) && sl_running(&C.link));
    phone_open(&ph[1], 2, 20000, 1);
    guard = 0;
    while (ph[1].got != 20000 && guard++ < 50000) step();
    CHECK_EQ(ph[1].got, 20000);
    CHECK_EQ(ph[1].bad, 0);
}

static void origin_down_closes_the_phone(void) {
    setup(ORIGIN_ECHO, 0, 0, 0, 0);
    close(origin_fd); origin_fd = -1;                                    /* camd is not listening */
    phone_open(&ph[0], 1, 1000, 1);
    int guard = 0;
    while (!ph[0].eof && guard++ < 2000) step();
    CHECK(ph[0].eof);
    CHECK_EQ(ph[0].got, 0);
}

static void more_connections_than_channels(void) {
    setup(ORIGIN_SERVE, 30000, 0, 0, 0);
    for (int i = 0; i < 8; i++) phone_open(&ph[i], 0, 0, 0);
    int guard = 0, n;
    do {
        step();
        n = 0;
        for (int i = 0; i < 8; i++) n += ph[i].eof;
    } while (n < 8 && guard++ < 100000);
    for (int i = 0; i < 8; i++) { CHECK_EQ(ph[i].got, 30000); CHECK_EQ(ph[i].bad, 0); }
}

static uint8_t echoed[20000];
static size_t echoed_len;
static void on_echo(void *ctx, const uint8_t *d, size_t n) { (void)ctx; if (echoed_len + n <= sizeof echoed) memcpy(echoed + echoed_len, d, n); echoed_len += n; }

static void echo_channel_for_the_self_test(void) {
    setup(ORIGIN_ECHO, 0, 5, 3, 3);
    C.on_echo = on_echo;
    echoed_len = 0;
    uint8_t sent[20000];
    size_t off = 0;
    for (size_t i = 0; i < sizeof sent; i++) sent[i] = pat(7, (uint32_t)i);
    int guard = 0;
    while (echoed_len < sizeof sent && guard++ < 100000) {
        while (off < sizeof sent && sl_space(&C.link) > 0) {
            size_t n = sizeof sent - off < 1000 ? sizeof sent - off : 1000;
            if (sl_send(&C.link, SL_DATA, RELAY_ECHO_CH, sent + off, n) != 0) break;
            off += n;
        }
        step();
    }
    CHECK_EQ(echoed_len, sizeof sent);
    CHECK_MEM(echoed, sent, sizeof sent);
}

int t_run = 0, t_failed = 0;
int main(void) {
    signal(SIGPIPE, SIG_IGN);
    RUN(echo_one_connection); RUN(four_connections_over_a_lossy_bus); RUN(response_then_close_reaches_the_phone);
    RUN(phone_closes_early); RUN(linkd_restart_drops_connections_and_recovers); RUN(origin_down_closes_the_phone);
    RUN(more_connections_than_channels); RUN(echo_channel_for_the_self_test);
    phones_close(); origin_stop(); relay_close(&S); relay_close(&C);
    fprintf(stderr, "%d checks, %d failed\n", t_run, t_failed);
    return t_failed ? 1 : 0;
}
