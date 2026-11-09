#include "test.h"
#include "http.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static char dir[64];
static char path_a[128], path_b[128], path_big[128];
#define BIG (2u * 1024u * 1024u + 12345u)

static void write_file(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb"); fwrite(data, 1, n, f); fclose(f);
}

static void setup(void) {
    snprintf(dir, sizeof dir, "/tmp/camd-httpfiles-XXXXXX");
    if (!mkdtemp(dir)) { perror("mkdtemp"); exit(1); }
    snprintf(path_a, sizeof path_a, "%s/a", dir);
    snprintf(path_b, sizeof path_b, "%s/b", dir);
    snprintf(path_big, sizeof path_big, "%s/big", dir);
    write_file(path_a, "0123456789", 10);
    write_file(path_b, "abcdefghij", 10);
    uint8_t *big = malloc(BIG);
    for (size_t i = 0; i < BIG; i++) big[i] = (uint8_t)(i * 7 + (i >> 9));
    write_file(path_big, big, BIG);
    free(big);
}

static void teardown(void) {
    unlink(path_a); unlink(path_b); unlink(path_big); rmdir(dir);
}

static void parses_ranges(void) {
    uint64_t a, b;
    CHECK_EQ(http_parse_range("bytes=0-99", 1000, &a, &b), 1); CHECK_EQ(a, 0); CHECK_EQ(b, 99);
    CHECK_EQ(http_parse_range("bytes=500-", 1000, &a, &b), 1); CHECK_EQ(a, 500); CHECK_EQ(b, 999);
    CHECK_EQ(http_parse_range("bytes=-100", 1000, &a, &b), 1); CHECK_EQ(a, 900); CHECK_EQ(b, 999);
    CHECK_EQ(http_parse_range("bytes=-5000", 1000, &a, &b), 1); CHECK_EQ(a, 0);
    CHECK_EQ(http_parse_range("bytes=900-5000", 1000, &a, &b), 1); CHECK_EQ(b, 999);   /* clamped */
    CHECK_EQ(http_parse_range("bytes=1000-", 1000, &a, &b), -1);                     /* past the end */
    CHECK_EQ(http_parse_range("bytes=-0", 1000, &a, &b), -1);
    CHECK_EQ(http_parse_range("", 1000, &a, &b), 0);
    CHECK_EQ(http_parse_range("bytes=0-1,5-6", 1000, &a, &b), 0);                    /* multi: send all */
    CHECK_EQ(http_parse_range("bytes=9-3", 1000, &a, &b), 0);
    CHECK_EQ(http_parse_range("items=0-1", 1000, &a, &b), 0);
}

static void slices_extents(void) {
    extent_t in[3] = { { "x", 0, 10 }, { "y", 100, 5 }, { "z", 0, 20 } }, out[3];
    size_t n = extent_slice(in, 3, 0, 34, out);         /* everything */
    CHECK_EQ(n, 3);
    n = extent_slice(in, 3, 8, 11, out);                /* x[8..9] + y[100..101] */
    CHECK_EQ(n, 2);
    CHECK_STR(out[0].path, "x"); CHECK_EQ(out[0].off, 8); CHECK_EQ(out[0].len, 2);
    CHECK_STR(out[1].path, "y"); CHECK_EQ(out[1].off, 100); CHECK_EQ(out[1].len, 2);
    n = extent_slice(in, 3, 15, 15, out);               /* first byte of z */
    CHECK_EQ(n, 1);
    CHECK_STR(out[0].path, "z"); CHECK_EQ(out[0].off, 0); CHECK_EQ(out[0].len, 1);
    n = extent_slice(in, 3, 12, 30, out);               /* y[102..104] + z[0..15] */
    CHECK_EQ(n, 2); CHECK_EQ(out[0].off, 102); CHECK_EQ(out[0].len, 3); CHECK_EQ(out[1].len, 16);
}

static void rejects_chunked_requests(void) {
    http_req_t r;
    const char req[] = "POST /api/time HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n";
    CHECK_EQ(http_parse_request((const uint8_t *)req, sizeof req - 1, &r), -1);
}

/* ---- end to end ---- */

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)ctx; (void)s;
    if (!strcmp(r->path, "/two")) {             /* a + b[3..7], honouring Range */
        extent_t ext[2] = { { "", 0, 10 }, { "", 3, 5 } }, part[2];
        snprintf(ext[0].path, sizeof ext[0].path, "%s", path_a);
        snprintf(ext[1].path, sizeof ext[1].path, "%s", path_b);
        uint64_t a, b;
        int rr = http_parse_range(r->range, 15, &a, &b);
        if (rr < 0) { http_respond_ex(c, 416, "text/plain", "Content-Range: bytes */15\r\n", "", 0); return; }
        if (rr == 1) {
            size_t n = extent_slice(ext, 2, a, b, part);
            char h[128];
            snprintf(h, sizeof h, "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/15\r\n",
                     (unsigned long long)a, (unsigned long long)b);
            http_respond_extents(c, 206, "application/octet-stream", h, part, n, b - a + 1);
            return;
        }
        http_respond_extents(c, 200, "application/octet-stream", "Accept-Ranges: bytes\r\n", ext, 2, 15);
    } else if (!strcmp(r->path, "/big")) {
        extent_t e = { "", 0, BIG };
        snprintf(e.path, sizeof e.path, "%s", path_big);
        http_respond_extents(c, 200, "application/octet-stream", NULL, &e, 1, BIG);
    } else if (!strcmp(r->path, "/emptyext")) {
        http_respond_extents(c, 200, "application/octet-stream", NULL, NULL, 0, 10);
    } else if (!strcmp(r->path, "/missing")) {
        extent_t e = { "/nonexistent/file", 0, 100 };
        http_respond_extents(c, 200, "application/octet-stream", NULL, &e, 1, 100);
    } else {
        http_respond(c, 200, "text/plain", "ok\n", 3);
    }
}

static void pump(http_server_t *s, int rounds) {
    for (int i = 0; i < rounds; i++) {
        struct pollfd pfd[HTTP_MAX_CONNS + 1];
        size_t n = http_server_pollfds(s, pfd, HTTP_MAX_CONNS + 1);
        if (poll(pfd, n, 2) > 0) http_server_handle(s, pfd, n, 0);
    }
}

static int client(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int small = 4096;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(fd, (struct sockaddr *)&a, sizeof a);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

/* Read until `want` bytes or the peer closes; pumps the server between reads. */
static size_t read_all(http_server_t *s, int fd, uint8_t *buf, size_t want, int *closed) {
    size_t got = 0;
    *closed = 0;
    for (int i = 0; i < 20000 && got < want; i++) {
        pump(s, 1);
        ssize_t r = recv(fd, buf + got, want - got, 0);
        if (r > 0) got += (size_t)r;
        else if (r == 0) { *closed = 1; break; }
    }
    return got;
}

static const uint8_t *body_of(const uint8_t *resp, size_t n) {
    for (size_t i = 0; i + 3 < n; i++)
        if (!memcmp(resp + i, "\r\n\r\n", 4)) return resp + i + 4;
    return NULL;
}

static void serves_extents_with_ranges(void) {
    http_server_t s;
    CHECK_EQ(http_server_init(&s, "127.0.0.1", 0, on_request, NULL, NULL, NULL), 0);
    int fd = client(http_server_port(&s));
    const char req[] = "GET /two HTTP/1.1\r\n\r\nGET /two HTTP/1.1\r\nRange: bytes=8-11\r\n\r\n"
                       "GET /two HTTP/1.1\r\nRange: bytes=15-\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    uint8_t buf[4096];
    int closed;
    size_t n = read_all(&s, fd, buf, sizeof buf - 1, &closed);
    buf[n] = 0;
    const char *t = (const char *)buf;
    CHECK(strstr(t, "HTTP/1.1 200 OK") != NULL);
    CHECK(strstr(t, "Content-Length: 15\r\n") != NULL);
    CHECK(strstr(t, "Accept-Ranges: bytes\r\n") != NULL);
    CHECK(strstr(t, "0123456789defgh") != NULL);
    CHECK(strstr(t, "HTTP/1.1 206 Partial Content") != NULL);
    CHECK(strstr(t, "Content-Range: bytes 8-11/15\r\n") != NULL);
    CHECK(strstr(t, "\r\n\r\n89de") != NULL);
    CHECK(strstr(t, "HTTP/1.1 416") != NULL);
    CHECK(strstr(t, "Cache-Control: no-store") == NULL);   /* extra headers replace the default */
    close(fd);
    http_server_free(&s);
}

static void streams_big_file_without_buffering_it(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, NULL, NULL, NULL);
    int fd = client(http_server_port(&s));
    const char req[] = "GET /big HTTP/1.1\r\n\r\nGET /small HTTP/1.1\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    size_t cap = BIG + 4096;
    uint8_t *buf = malloc(cap);
    size_t got = 0;
    size_t max_backlog = 0;
    for (int i = 0; i < 200000 && got < BIG + 200; i++) {
        pump(&s, 1);
        for (int k = 0; k < HTTP_MAX_CONNS; k++)
            if (s.conns[k].mode == CONN_HTTP && http_conn_backlog(&s.conns[k]) > max_backlog)
                max_backlog = http_conn_backlog(&s.conns[k]);
        size_t room = cap - got < 8192 ? cap - got : 8192;
        if (room == 0) break;
        ssize_t r = recv(fd, buf + got, room, 0);       /* slow, small reads */
        if (r > 0) got += (size_t)r;
        else if (r == 0) break;
    }
    const uint8_t *body = body_of(buf, got);
    CHECK(body != NULL);
    size_t head = (size_t)(body - buf);
    CHECK(got >= head + BIG);
    int ok = 1;
    for (size_t i = 0; body && i < BIG && head + i < got; i++)
        if (body[i] != (uint8_t)(i * 7 + (i >> 9))) { ok = 0; break; }
    CHECK(ok);
    CHECK(max_backlog < 4096);                          /* file bytes never sat in memory */
    /* the pipelined second request is answered after the file */
    CHECK(got > head + BIG && memmem(buf + head + BIG, got - head - BIG, "ok\n", 3) != NULL);
    free(buf);
    close(fd);
    http_server_free(&s);
}

/* A fast reader with big buffers: one handle() round must still read at most one chunk from the card. */
static void one_chunk_per_round(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, NULL, NULL, NULL);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int big = 8 << 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)http_server_port(&s)) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(fd, (struct sockaddr *)&a, sizeof a);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    pump(&s, 2);                                        /* accept */
    for (int k = 0; k < HTTP_MAX_CONNS; k++)
        if (s.conns[k].mode == CONN_HTTP) setsockopt(s.conns[k].fd, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    const char req[] = "GET /big HTTP/1.1\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    size_t cap = BIG + 4096, got = 0;
    uint8_t *buf = malloc(cap);
    uint64_t max_step = 0;
    for (int i = 0; i < 200000 && got < BIG; i++) {
        uint64_t before[HTTP_MAX_CONNS];
        for (int k = 0; k < HTTP_MAX_CONNS; k++) before[k] = s.conns[k].file_fd >= 0 ? s.conns[k].file_off : 0;
        pump(&s, 1);
        for (int k = 0; k < HTTP_MAX_CONNS; k++)
            if (s.conns[k].mode == CONN_HTTP && s.conns[k].file_off > before[k] &&
                s.conns[k].file_off - before[k] > max_step)
                max_step = s.conns[k].file_off - before[k];
        for (;;) {                                      /* drain everything that is there */
            ssize_t r = recv(fd, buf + got, cap - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
        }
    }
    CHECK(got >= BIG);
    CHECK(max_step > 0);
    CHECK(max_step <= HTTP_FILE_CHUNK);
    if (max_step > HTTP_FILE_CHUNK) fprintf(stderr, "    max file bytes in one round: %llu\n", (unsigned long long)max_step);
    free(buf);
    close(fd);
    http_server_free(&s);
}

static int closes_seen;
static void on_close(void *ctx, http_conn_t *c) { (void)ctx; (void)c; closes_seen++; }

static void missing_file_aborts_connection(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, NULL, on_close, NULL);
    int fd = client(http_server_port(&s));
    const char req[] = "GET /missing HTTP/1.1\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    uint8_t buf[1024];
    int closed;
    size_t n = read_all(&s, fd, buf, sizeof buf, &closed);
    CHECK(closed);
    CHECK(n > 0 && memmem(buf, n, "Content-Length: 100", 19) != NULL);
    CHECK(body_of(buf, n) == buf + n);                  /* headers, then nothing */
    CHECK_EQ(closes_seen, 1);
    close(fd);
    http_server_free(&s);
}

static void extents_without_files_close_the_connection(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, NULL, on_close, NULL);
    int fd = client(http_server_port(&s));
    const char req[] = "GET /emptyext HTTP/1.1\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    uint8_t buf[1024];
    int closed;
    size_t n = read_all(&s, fd, buf, sizeof buf, &closed);
    CHECK(closed);                                      /* no bytes promised, so none sent: close */
    CHECK(memmem(buf, n, "HTTP/1.1 200", 12) == NULL);
    close(fd);
    http_server_free(&s);
}

TEST_MAIN(setup(); RUN(parses_ranges); RUN(slices_extents); RUN(rejects_chunked_requests);
          RUN(serves_extents_with_ranges); RUN(streams_big_file_without_buffering_it); RUN(one_chunk_per_round);
          RUN(missing_file_aborts_connection);
          RUN(extents_without_files_close_the_connection); teardown())
