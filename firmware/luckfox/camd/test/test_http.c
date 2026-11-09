#include "test.h"
#include "http.h"
#include "ws.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#define REQ(s) ((const uint8_t *)(s)), (sizeof(s) - 1)

static void parses_get_with_query_and_headers(void) {
    http_req_t r;
    const char req[] = "GET /files/a.mp4?dl=1 HTTP/1.1\r\nHost: x\r\nRange: bytes=0-99\r\n\r\n";
    CHECK_EQ(http_parse_request(REQ(req), &r), (long)sizeof req - 1);
    CHECK_STR(r.method, "GET");
    CHECK_STR(r.path, "/files/a.mp4");
    CHECK_STR(r.query, "dl=1");
    CHECK_STR(r.range, "bytes=0-99");
    CHECK_EQ(r.keep_alive, 1);
    CHECK_EQ(r.upgrade_ws, 0);
}

static void parses_websocket_upgrade(void) {
    http_req_t r;
    const char req[] = "GET /live HTTP/1.1\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    CHECK(http_parse_request(REQ(req), &r) > 0);
    CHECK_EQ(r.upgrade_ws, 1);
    CHECK_STR(r.ws_key, "dGhlIHNhbXBsZSBub25jZQ==");
}

static void waits_for_body_and_rejects_garbage(void) {
    http_req_t r;
    const char partial[] = "POST /api/time HTTP/1.1\r\nContent-Length: 10\r\n\r\n{\"a\":";
    CHECK_EQ(http_parse_request(REQ(partial), &r), 0);
    const char full[] = "POST /api/time HTTP/1.1\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
    CHECK_EQ(http_parse_request(REQ(full), &r), (long)sizeof full - 1);
    CHECK_EQ(r.content_length, 5);
    CHECK_MEM(r.body, "hello", 5);
    CHECK_EQ(r.keep_alive, 0);
    const char headers_only[] = "GET / HTTP/1.1\r\nHost: x\r\n";
    CHECK_EQ(http_parse_request(REQ(headers_only), &r), 0);
    CHECK_EQ(http_parse_request(REQ("NOPE\r\n\r\n"), &r), -1);
    CHECK_EQ(http_parse_request(REQ("GET nopath HTTP/1.1\r\n\r\n"), &r), -1);
    CHECK_EQ(http_parse_request(REQ("GET / SPDY/3\r\n\r\n"), &r), -1);
}

/* ---- end to end through a real socket ---- */

static int ws_messages;
static int closes;

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)ctx; (void)s;
    if (strcmp(r->path, "/live") == 0) {
        if (http_ws_accept(c, r) == 0) http_ws_send(c, WS_TEXT, "hi", 2);
        return;
    }
    if (strcmp(r->path, "/") == 0) { http_respond(c, 200, "text/plain", "root\n", 5); return; }
    http_respond(c, 404, "text/plain", "", 0);
}
static void on_ws(void *ctx, http_conn_t *c, int op, const uint8_t *d, size_t n) {
    (void)ctx; (void)op;
    ws_messages++;
    http_ws_send(c, WS_TEXT, d, n);     /* echo */
}
static void on_close(void *ctx, http_conn_t *c) { (void)ctx; (void)c; closes++; }

static uint64_t test_now = 1000000;   /* fake clock passed to the server */

static void pump(http_server_t *s, int rounds) {
    for (int i = 0; i < rounds; i++) {
        struct pollfd pfd[HTTP_MAX_CONNS + 1];
        size_t n = http_server_pollfds(s, pfd, HTTP_MAX_CONNS + 1);
        if (poll(pfd, n, 5) > 0) http_server_handle(s, pfd, n, test_now);
    }
}

static int client(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    struct timeval tv = { 0, 20000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
}

static size_t read_some(http_server_t *s, int fd, char *buf, size_t cap) {
    size_t got = 0;
    for (int i = 0; i < 50 && got < cap - 1; i++) {
        pump(s, 2);
        ssize_t r = recv(fd, buf + got, cap - 1 - got, 0);
        if (r > 0) got += (size_t)r;
        else if (r == 0) break;
    }
    buf[got] = '\0';
    return got;
}

static void serves_requests_and_websocket(void) {
    http_server_t s;
    CHECK_EQ(http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL), 0);
    int port = http_server_port(&s);
    CHECK(port > 0);

    int fd = client(port);
    const char get[] = "GET / HTTP/1.1\r\nHost: x\r\n\r\nGET /missing HTTP/1.1\r\nHost: x\r\n\r\n";  /* pipelined */
    CHECK_EQ(send(fd, get, sizeof get - 1, 0), (long)sizeof get - 1);
    char buf[4096];
    read_some(&s, fd, buf, sizeof buf);
    CHECK(strstr(buf, "HTTP/1.1 200 OK") != NULL);
    CHECK(strstr(buf, "Content-Length: 5\r\n") != NULL);
    CHECK(strstr(buf, "root\n") != NULL);
    CHECK(strstr(buf, "HTTP/1.1 404 Not Found") != NULL);
    close(fd);
    pump(&s, 5);
    CHECK_EQ(closes, 1);

    fd = client(port);
    const char up[] = "GET /live HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    send(fd, up, sizeof up - 1, 0);
    size_t n = read_some(&s, fd, buf, sizeof buf);
    CHECK(strstr(buf, "101 Switching Protocols") != NULL);
    CHECK(strstr(buf, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != NULL);
    CHECK_EQ(http_server_ws_count(&s), 1);
    /* first server frame "hi" follows the headers */
    const char *body = strstr(buf, "\r\n\r\n");
    CHECK(body && (size_t)(body + 4 - buf) + 4 <= n);
    CHECK_EQ((uint8_t)body[4], 0x81);
    CHECK_EQ((uint8_t)body[5], 2);
    CHECK_MEM(body + 6, "hi", 2);

    /* client sends masked "Hello" and gets it echoed */
    uint8_t hello[] = { 0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58 };
    send(fd, hello, sizeof hello, 0);
    n = read_some(&s, fd, buf, sizeof buf);
    CHECK_EQ(ws_messages, 1);
    CHECK_EQ(n, 7);
    CHECK_MEM(buf + 2, "Hello", 5);

    /* close handshake */
    uint8_t closef[] = { 0x88, 0x80, 1, 2, 3, 4 };
    send(fd, closef, sizeof closef, 0);
    n = read_some(&s, fd, buf, sizeof buf);
    CHECK(n >= 2 && (uint8_t)buf[0] == 0x88);
    pump(&s, 5);
    CHECK_EQ(http_server_ws_count(&s), 0);
    CHECK_EQ(closes, 2);
    close(fd);
    http_server_free(&s);
}

static void refuses_ninth_connection(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL);
    int port = http_server_port(&s);
    int fds[HTTP_MAX_CONNS + 1];
    for (int i = 0; i <= HTTP_MAX_CONNS; i++) { fds[i] = client(port); pump(&s, 2); }
    char buf[256];
    size_t n = read_some(&s, fds[HTTP_MAX_CONNS], buf, sizeof buf);
    CHECK(n > 0 && strstr(buf, "503") != NULL);
    for (int i = 0; i <= HTTP_MAX_CONNS; i++) close(fds[i]);
    http_server_free(&s);
}

static void ws_frame_in_upgrade_packet_is_handled(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL);
    int port = http_server_port(&s);
    int before = ws_messages;
    int fd = client(port);
    const char up[] = "GET /live HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    uint8_t hello[] = { 0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58 };
    uint8_t pkt[sizeof up - 1 + sizeof hello];
    memcpy(pkt, up, sizeof up - 1);                 /* upgrade and first frame in ONE send() */
    memcpy(pkt + sizeof up - 1, hello, sizeof hello);
    CHECK_EQ(send(fd, pkt, sizeof pkt, 0), (long)sizeof pkt);
    char buf[512];
    read_some(&s, fd, buf, sizeof buf);
    CHECK(strstr(buf, "101 Switching Protocols") != NULL);
    CHECK(strstr(buf, "\x81\x05Hello") != NULL);    /* echo of the frame that came with the upgrade */
    CHECK_EQ(ws_messages, before + 1);
    close(fd);
    http_server_free(&s);
}

/* ---- output bounds, pipelining, half-close, idle timeout ---- */

#define BIG_BODY (256u * 1024u)
static uint8_t big_body[BIG_BODY];

static void on_request_big(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    if (strcmp(r->path, "/") == 0) { http_respond(c, 200, "text/plain", big_body, BIG_BODY); return; }
    on_request(ctx, s, c, r);
}

/* A client with a small receive window, so the server feels backpressure quickly. */
static int slow_client(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int rcv = 16384;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    return fd;
}

static http_conn_t *find_conn(http_server_t *s, conn_mode_t mode) {
    for (int i = 0; i < HTTP_MAX_CONNS; i++)
        if (s->conns[i].mode == mode) return &s->conns[i];
    return NULL;
}

static const char ws_upgrade[] = "GET /live HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                 "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

/* Count complete "200 OK" responses with a BIG_BODY body at the start of buf. */
static int count_responses(const char *buf, size_t len) {
    int n = 0;
    size_t off = 0;
    for (;;) {
        const char *h = memmem(buf + off, len - off, "\r\n\r\n", 4);
        if (!h) break;
        if (strncmp(buf + off, "HTTP/1.1 200 OK\r\n", 17) != 0) break;
        const char *cl = memmem(buf + off, (size_t)(h - buf - off), "Content-Length: ", 16);
        if (!cl || strtoul(cl + 16, NULL, 10) != BIG_BODY) break;
        size_t end = (size_t)(h + 4 - buf) + BIG_BODY;
        if (end > len) break;
        n++;
        off = end;
    }
    return n;
}

static void pipelined_flood_gets_one_response_at_a_time(void) {
    memset(big_body, 'x', sizeof big_body);
    http_server_t s;
    CHECK_EQ(http_server_init(&s, "127.0.0.1", 0, on_request_big, on_ws, on_close, NULL), 0);
    int fd = slow_client(http_server_port(&s));
    char req[20 * 32];
    size_t rl = 0;
    for (int i = 0; i < 20; i++) rl += (size_t)snprintf(req + rl, sizeof req - rl, "GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    CHECK_EQ(send(fd, req, rl, 0), (long)rl);

    pump(&s, 40);                                   /* client does not read */
    http_conn_t *c = find_conn(&s, CONN_HTTP);
    CHECK(c != NULL);
    if (c) {
        CHECK(http_conn_backlog(c) > 0);            /* backpressure reached the server */
        CHECK(http_conn_backlog(c) <= BIG_BODY + 512);   /* at most one response queued */
        CHECK(c->ilen > 0);                         /* later requests wait unparsed */
    }

    size_t cap = 20u * (BIG_BODY + 512u), got = 0;
    char *buf = malloc(cap);
    for (int idle = 0; idle < 400 && count_responses(buf, got) < 20; idle++) {
        pump(&s, 1);
        ssize_t r = recv(fd, buf + got, cap - got < 65536 ? cap - got : 65536, MSG_DONTWAIT);   /* slow reader */
        if (r > 0) { got += (size_t)r; idle = 0; }
        if (c && c->mode == CONN_HTTP) CHECK(http_conn_backlog(c) <= BIG_BODY + 512);
    }
    CHECK_EQ(count_responses(buf, got), 20);
    pump(&s, 5);
    c = find_conn(&s, CONN_HTTP);
    CHECK(c != NULL);
    if (c) { CHECK_EQ(http_conn_backlog(c), 0); CHECK_EQ(c->ocap, 0); }   /* drained buffer released */
    free(buf);
    close(fd);
    http_server_free(&s);
}

static void large_response_buffer_is_released(void) {
    memset(big_body, 'x', sizeof big_body);
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request_big, on_ws, on_close, NULL);
    int fd = client(http_server_port(&s));
    const char get[] = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    send(fd, get, sizeof get - 1, 0);
    size_t cap = BIG_BODY + 512, got = 0;
    char *buf = malloc(cap);
    for (int i = 0; i < 400 && count_responses(buf, got) < 1; i++) {
        pump(&s, 1);
        ssize_t r = recv(fd, buf + got, cap - got, MSG_DONTWAIT);
        if (r > 0) got += (size_t)r;
    }
    CHECK_EQ(count_responses(buf, got), 1);
    http_conn_t *c = find_conn(&s, CONN_HTTP);
    CHECK(c != NULL);
    if (c) { CHECK_EQ(http_conn_backlog(c), 0); CHECK(c->ocap <= 64u * 1024u); CHECK(c->obuf == NULL); }
    free(buf);
    close(fd);
    http_server_free(&s);
}

static void ws_send_stops_at_ws_cap(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL);
    int fd = slow_client(http_server_port(&s));
    send(fd, ws_upgrade, sizeof ws_upgrade - 1, 0);
    pump(&s, 5);
    http_conn_t *c = find_conn(&s, CONN_WS);
    CHECK(c != NULL);
    if (!c) { close(fd); http_server_free(&s); return; }
    static uint8_t chunk[64 * 1024];
    int sent = 0, refused = 0;
    for (int i = 0; i < 4000 && !refused; i++) {    /* client never reads */
        if (http_ws_send(c, WS_BINARY, chunk, sizeof chunk) == 0) sent++;
        else refused = 1;
    }
    CHECK_EQ(refused, 1);
    CHECK(sent > 0);
    CHECK(http_conn_backlog(c) <= HTTP_WS_OBUF_MAX);
    CHECK(http_conn_backlog(c) + sizeof chunk + 10 > HTTP_WS_OBUF_MAX);   /* refused by the WS cap */
    CHECK(c->ocap <= HTTP_OBUF_MAX);
    CHECK_EQ(c->closing, 0);                        /* a refusal does not kill the viewer */
    close(fd);
    http_server_free(&s);
}

static void ws_send_refused_after_close(void) {
    http_conn_t c;
    memset(&c, 0, sizeof c);
    c.fd = -1;
    c.mode = CONN_WS;
    c.close_after_write = 1;
    CHECK_EQ(http_ws_send(&c, WS_BINARY, "abc", 3), -1);
    CHECK_EQ(http_conn_backlog(&c), 0);
    c.close_after_write = 0;
    c.closing = 1;
    CHECK_EQ(http_ws_send(&c, WS_BINARY, "abc", 3), -1);
    CHECK_EQ(http_conn_backlog(&c), 0);
    free(c.obuf);
}

static void half_close_delivers_queued_output(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL);
    int fd = slow_client(http_server_port(&s));
    send(fd, ws_upgrade, sizeof ws_upgrade - 1, 0);
    pump(&s, 5);
    http_conn_t *c = find_conn(&s, CONN_WS);
    CHECK(c != NULL);
    if (!c) { close(fd); http_server_free(&s); return; }
    static uint8_t chunk[64 * 1024];
    int snd = 16384;                                /* no send-buffer autotuning: keep output queued */
    setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &snd, sizeof snd);
    size_t frames = 0;                              /* send until the kernel stops absorbing it */
    while (frames < 18 && http_conn_backlog(c) == 0) {
        CHECK_EQ(http_ws_send(c, WS_BINARY, chunk, sizeof chunk), 0);
        frames++;
    }
    CHECK(http_conn_backlog(c) > 0);
    int before = closes;
    shutdown(fd, SHUT_WR);                          /* peer half-closes while output is queued */
    pump(&s, 10);
    CHECK_EQ(closes, before);                       /* not dropped yet */
    size_t got = 0;
    char buf[65536];
    for (int idle = 0; idle < 400; idle++) {
        pump(&s, 1);
        ssize_t r = recv(fd, buf, sizeof buf, MSG_DONTWAIT);
        if (r == 0) break;
        if (r > 0) { got += (size_t)r; idle = 0; }
    }
    /* 101 response + "hi" frame + the data frames (4-byte header + 64 KiB each) */
    CHECK(got >= frames * (sizeof chunk + 4));
    CHECK_EQ(closes, before + 1);                   /* closed once everything was delivered */
    close(fd);
    http_server_free(&s);
}

static void idle_connections_time_out(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL);
    int port = http_server_port(&s);
    int before = closes;
    int fd = client(port);                          /* sends nothing */
    pump(&s, 3);
    CHECK(find_conn(&s, CONN_HTTP) != NULL);
    uint64_t t0 = test_now;
    http_server_tick(&s, t0 + 15000);
    CHECK_EQ(closes, before);
    http_server_tick(&s, t0 + 15001);
    CHECK_EQ(closes, before + 1);
    CHECK(find_conn(&s, CONN_HTTP) == NULL);
    close(fd);

    fd = client(port);                              /* WS viewer gets the longer limit */
    send(fd, ws_upgrade, sizeof ws_upgrade - 1, 0);
    pump(&s, 5);
    CHECK(find_conn(&s, CONN_WS) != NULL);
    http_server_tick(&s, t0 + 15001);
    CHECK(find_conn(&s, CONN_WS) != NULL);
    test_now = t0 + 50000;                          /* video keeps flowing: sends count as activity */
    http_conn_t *c = find_conn(&s, CONN_WS);
    if (c) http_ws_send(c, WS_BINARY, "v", 1);
    http_server_tick(&s, test_now);
    http_server_tick(&s, t0 + 60001);
    CHECK(find_conn(&s, CONN_WS) != NULL);
    http_server_tick(&s, test_now + 60001);
    CHECK(find_conn(&s, CONN_WS) == NULL);
    CHECK_EQ(closes, before + 2);
    test_now = t0;
    close(fd);
    http_server_free(&s);
}

TEST_MAIN(RUN(parses_get_with_query_and_headers); RUN(parses_websocket_upgrade);
          RUN(waits_for_body_and_rejects_garbage); RUN(serves_requests_and_websocket); RUN(refuses_ninth_connection);
          RUN(ws_frame_in_upgrade_packet_is_handled); RUN(pipelined_flood_gets_one_response_at_a_time);
          RUN(large_response_buffer_is_released); RUN(ws_send_stops_at_ws_cap); RUN(ws_send_refused_after_close);
          RUN(half_close_delivers_queued_output); RUN(idle_connections_time_out))
