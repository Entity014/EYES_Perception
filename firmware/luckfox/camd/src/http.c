#include "http.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>

#include "ws.h"

_Static_assert(HTTP_WS_OBUF_MAX <= HTTP_OBUF_MAX, "WS cap must not exceed the absolute ceiling");

/* ---------- request parsing ---------- */

static int header_is(const char *line, size_t n, const char *name) {
    size_t k = strlen(name);
    return n > k && strncasecmp(line, name, k) == 0 && line[k] == ':';
}

static void header_value(const char *line, size_t n, const char *name, char *out, size_t cap) {
    size_t k = strlen(name) + 1;
    while (k < n && (line[k] == ' ' || line[k] == '\t')) k++;
    size_t vlen = n - k;
    if (vlen >= cap) vlen = cap - 1;
    memcpy(out, line + k, vlen);
    out[vlen] = '\0';
}

static int contains_token(const char *v, const char *tok) {
    size_t k = strlen(tok);
    for (const char *p = v; *p; p++)
        if (strncasecmp(p, tok, k) == 0) return 1;
    return 0;
}

long http_parse_request(const uint8_t *buf, size_t len, http_req_t *r) {
    const char *s = (const char *)buf;
    const char *hend = NULL;
    for (size_t i = 0; i + 3 < len; i++)
        if (s[i] == '\r' && s[i + 1] == '\n' && s[i + 2] == '\r' && s[i + 3] == '\n') { hend = s + i; break; }
    if (!hend) return len >= HTTP_IBUF ? -1 : 0;

    memset(r, 0, sizeof *r);
    const char *line = s;
    const char *eol = memchr(line, '\r', (size_t)(hend - line) + 1);
    /* request line: METHOD SP target SP HTTP/1.x */
    const char *sp1 = memchr(line, ' ', (size_t)(eol - line));
    if (!sp1 || sp1 - line >= (long)sizeof r->method) return -1;
    const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(eol - sp1 - 1));
    if (!sp2 || eol - sp2 < 9 || strncmp(sp2 + 1, "HTTP/1.", 7) != 0) return -1;
    memcpy(r->method, line, (size_t)(sp1 - line));
    const char *target = sp1 + 1;
    size_t tlen = (size_t)(sp2 - target);
    const char *q = memchr(target, '?', tlen);
    size_t plen = q ? (size_t)(q - target) : tlen;
    if (plen == 0 || plen >= sizeof r->path || target[0] != '/') return -1;
    memcpy(r->path, target, plen);
    if (q) {
        size_t qlen = tlen - plen - 1;
        if (qlen >= sizeof r->query) return -1;
        memcpy(r->query, q + 1, qlen);
    }
    r->keep_alive = sp2[8] == '1';   /* HTTP/1.1 keeps alive by default */

    char conn_hdr[128] = "", upgrade_hdr[64] = "", tmp[32];
    line = eol + 2;
    while (line < hend) {
        eol = memchr(line, '\r', (size_t)(hend - line) + 1);
        size_t n = (size_t)(eol - line);
        if (header_is(line, n, "Connection")) header_value(line, n, "Connection", conn_hdr, sizeof conn_hdr);
        else if (header_is(line, n, "Upgrade")) header_value(line, n, "Upgrade", upgrade_hdr, sizeof upgrade_hdr);
        else if (header_is(line, n, "Sec-WebSocket-Key")) header_value(line, n, "Sec-WebSocket-Key", r->ws_key, sizeof r->ws_key);
        else if (header_is(line, n, "Range")) header_value(line, n, "Range", r->range, sizeof r->range);
        else if (header_is(line, n, "Transfer-Encoding")) r->chunked = 1;
        else if (header_is(line, n, "Content-Length")) {
            header_value(line, n, "Content-Length", tmp, sizeof tmp);
            char *end;
            unsigned long v = strtoul(tmp, &end, 10);
            if (*end || v > HTTP_IBUF) return -1;
            r->content_length = v;
        }
        line = eol + 2;
    }
    if (r->chunked) return -1;                           /* no chunked request bodies */
    if (contains_token(conn_hdr, "close")) r->keep_alive = 0;
    if (contains_token(conn_hdr, "keep-alive")) r->keep_alive = 1;
    r->upgrade_ws = contains_token(upgrade_hdr, "websocket") && contains_token(conn_hdr, "upgrade");

    size_t head = (size_t)(hend - s) + 4;
    if (head + r->content_length > HTTP_IBUF) return -1;
    if (len < head + r->content_length) return 0;
    r->body = buf + head;
    return (long)(head + r->content_length);
}

/* ---------- output queue ---------- */

static int queue(http_conn_t *c, const void *data, size_t n) {
    size_t pending = c->olen - c->ooff;
    if (pending + n > HTTP_OBUF_MAX) return -1;
    if (c->ooff > 0 && c->olen + n > c->ocap) {        /* compact before growing */
        memmove(c->obuf, c->obuf + c->ooff, pending);
        c->olen = pending;
        c->ooff = 0;
    }
    if (c->olen + n > c->ocap) {
        size_t cap = c->ocap ? c->ocap : 16384;
        while (cap < c->olen + n) cap *= 2;
        if (cap > HTTP_OBUF_MAX) cap = HTTP_OBUF_MAX;   /* olen + n <= HTTP_OBUF_MAX here */
        uint8_t *nb = realloc(c->obuf, cap);
        if (!nb) return -1;
        c->obuf = nb;
        c->ocap = cap;
    }
    memcpy(c->obuf + c->olen, data, n);
    c->olen += n;
    return 0;
}

static void end_file_body(http_conn_t *c) {
    if (c->file_fd >= 0) close(c->file_fd);
    c->file_fd = -1;
    free(c->ext);
    c->ext = NULL;
    c->n_ext = c->next_ext = 0;
    c->file_rem = 0;
}

/* Send file extents after the in-memory part, at most one HTTP_FILE_CHUNK per call so a fast client
 * cannot keep the main loop reading the card; POLLOUT brings the next chunk.
 * Returns 1 when done, 0 to wait for POLLOUT. */
static int flush_file(http_conn_t *c) {
    while (c->next_ext < c->n_ext) {
        if (c->file_fd < 0) {
            const extent_t *e = &c->ext[c->next_ext];
            c->file_fd = open(e->path, O_RDONLY | O_CLOEXEC);
            if (c->file_fd < 0) { c->closing = 1; return 0; }   /* headers are out: can only abort */
            c->file_off = e->off;
            c->file_rem = e->len;
        }
        int sent_chunk = 0;
        if (c->file_rem > 0) {
            off_t off = (off_t)c->file_off;
            size_t chunk = c->file_rem > HTTP_FILE_CHUNK ? HTTP_FILE_CHUNK : (size_t)c->file_rem;
            ssize_t w = sendfile(c->fd, c->file_fd, &off, chunk);
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
            if (w <= 0) { c->closing = 1; return 0; }    /* peer gone, or the file shrank */
            c->file_off += (uint64_t)w;
            c->file_rem -= (uint64_t)w;
            c->sent = 1;
            if (c->file_rem > 0) return 0;
            sent_chunk = 1;
        }
        close(c->file_fd);
        c->file_fd = -1;
        c->next_ext++;
        if (sent_chunk && c->next_ext < c->n_ext) return 0;   /* next extent on the next POLLOUT */
    }
    end_file_body(c);
    return 1;
}

static void flush(http_conn_t *c) {
    while (c->ooff < c->olen) {
        ssize_t w = send(c->fd, c->obuf + c->ooff, c->olen - c->ooff, MSG_NOSIGNAL);
        if (w > 0) { c->ooff += (size_t)w; c->sent = 1; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        c->closing = 1;                                  /* peer gone */
        return;
    }
    c->ooff = c->olen = 0;
    if (c->ocap > HTTP_OBUF_KEEP) {                      /* don't sit on a burst-sized buffer */
        free(c->obuf);
        c->obuf = NULL;
        c->ocap = 0;
    }
    if (c->ext && !flush_file(c)) return;
    if (c->close_after_write) c->closing = 1;
}

size_t http_conn_backlog(const http_conn_t *c) { return c->olen - c->ooff; }

int http_conn_busy(const http_conn_t *c) { return http_conn_backlog(c) > 0 || c->ext != NULL; }

static const char *reason(int status) {
    switch (status) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 206: return "Partial Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 416: return "Range Not Satisfiable";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

static int queue_head(http_conn_t *c, int status, const char *content_type, const char *extra, uint64_t len) {
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\n%sConnection: %s\r\n\r\n",
                     status, reason(status), content_type, (unsigned long long)len,
                     extra ? extra : "Cache-Control: no-store\r\n", c->keep_alive ? "keep-alive" : "close");
    if (n < 0 || (size_t)n >= sizeof head) return -1;
    return queue(c, head, (size_t)n);
}

void http_respond_ex(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                     const void *body, size_t len) {
    if (queue_head(c, status, content_type, extra_headers, len) != 0 || (len && queue(c, body, len) != 0)) {
        c->closing = 1;
        return;
    }
    if (!c->keep_alive) c->close_after_write = 1;
    flush(c);
}

void http_respond(http_conn_t *c, int status, const char *content_type, const void *body, size_t len) {
    http_respond_ex(c, status, content_type, NULL, body, len);
}

void http_respond_extents(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                          const extent_t *ext, size_t n, uint64_t total) {
    if (n == 0 && total > 0) { c->closing = 1; return; }   /* caller bug: the header would promise unsent bytes */
    if (queue_head(c, status, content_type, extra_headers, total) != 0) { c->closing = 1; return; }
    if (n > 0 && total > 0) {
        c->ext = malloc(n * sizeof *ext);
        if (!c->ext) { c->closing = 1; return; }
        memcpy(c->ext, ext, n * sizeof *ext);
        c->n_ext = n;
        c->next_ext = 0;
        c->file_fd = -1;
    }
    if (!c->keep_alive) c->close_after_write = 1;
    flush(c);
}

int http_parse_range(const char *range, uint64_t total, uint64_t *start, uint64_t *end) {
    if (strncmp(range, "bytes=", 6) != 0 || strchr(range, ',')) return 0;
    const char *p = range + 6;
    char *e;
    if (*p == '-') {                                     /* suffix: last N bytes */
        unsigned long long n = strtoull(p + 1, &e, 10);
        if (e == p + 1 || *e) return 0;
        if (n == 0 || total == 0) return -1;
        *start = n >= total ? 0 : total - n;
        *end = total - 1;
        return 1;
    }
    unsigned long long a = strtoull(p, &e, 10);
    if (e == p || *e != '-') return 0;
    if (a >= total) return -1;
    const char *q = e + 1;
    if (*q == '\0') { *start = a; *end = total - 1; return 1; }
    unsigned long long b = strtoull(q, &e, 10);
    if (*e || b < a) return 0;
    *start = a;
    *end = b >= total ? total - 1 : b;
    return 1;
}

int http_ws_accept(http_conn_t *c, const http_req_t *r) {
    if (!r->upgrade_ws || !r->ws_key[0]) return -1;
    char accept[29];
    ws_accept_key(r->ws_key, accept);
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (queue(c, head, (size_t)n) != 0) return -1;
    c->mode = CONN_WS;
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* A live viewer behind a slow link (the C3 WiFi path) must show up as a backlog in OUR queue, where the hub
     * drops to the next keyframe. With the default auto-tuned buffer the kernel swallows megabytes first and the
     * picture falls seconds behind without camd noticing. */
    int sndbuf = 32 * 1024;
    setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
    flush(c);
    return 0;
}

int http_ws_send(http_conn_t *c, int opcode, const void *data, size_t len) {
    uint8_t h[10];
    if (c->close_after_write || c->closing) return -1;   /* nothing after a CLOSE / on a dying conn */
    size_t hl = ws_frame_header(h, opcode, len);
    if (http_conn_backlog(c) + hl + len > HTTP_WS_OBUF_MAX) return -1;
    if (queue(c, h, hl) != 0 || queue(c, data, len) != 0) { c->closing = 1; return -1; }
    flush(c);
    return 0;
}

int http_server_ws_count(const http_server_t *s) {
    int n = 0;
    for (int i = 0; i < HTTP_MAX_CONNS; i++) n += s->conns[i].mode == CONN_WS;
    return n;
}

/* ---------- server ---------- */

int http_server_init(http_server_t *s, const char *bind_ip, int port, http_request_fn on_request,
                     http_ws_message_fn on_ws, http_close_fn on_close, void *ctx) {
    memset(s, 0, sizeof *s);
    s->on_request = on_request;
    s->on_ws_message = on_ws;
    s->on_close = on_close;
    s->ctx = ctx;
    for (int i = 0; i < HTTP_MAX_CONNS; i++) s->conns[i].fd = -1;
    s->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->listen_fd < 0) return -1;
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (inet_pton(AF_INET, bind_ip, &a.sin_addr) != 1 ||
        bind(s->listen_fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(s->listen_fd, 16) != 0) {
        close(s->listen_fd);
        s->listen_fd = -1;
        return -1;
    }
    return 0;
}

int http_server_port(const http_server_t *s) {
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    if (getsockname(s->listen_fd, (struct sockaddr *)&a, &l) != 0) return -1;
    return ntohs(a.sin_port);
}

static void conn_free(http_server_t *s, http_conn_t *c) {
    if (c->mode == CONN_FREE) return;
    if (s->on_close) s->on_close(s->ctx, c);
    close(c->fd);
    free(c->obuf);
    if (c->ext) end_file_body(c);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

void http_server_free(http_server_t *s) {
    for (int i = 0; i < HTTP_MAX_CONNS; i++) conn_free(s, &s->conns[i]);
    if (s->listen_fd >= 0) close(s->listen_fd);
    s->listen_fd = -1;
}

size_t http_server_pollfds(http_server_t *s, struct pollfd *pfd, size_t max) {
    size_t n = 0;
    if (max == 0) return 0;
    pfd[n] = (struct pollfd){ .fd = s->listen_fd, .events = POLLIN };
    s->pfd_conn[n++] = -1;
    for (int i = 0; i < HTTP_MAX_CONNS && n < max; i++) {
        http_conn_t *c = &s->conns[i];
        if (c->mode == CONN_FREE) continue;
        /* One response in flight per HTTP connection: stop reading while it is queued, so
         * TCP backpressure reaches the client. Nothing more is read once we are closing. */
        short ev = 0;
        int pending = http_conn_busy(c);
        if (!c->close_after_write && (c->mode == CONN_WS || !pending)) ev |= POLLIN;
        if (pending) ev |= POLLOUT;
        pfd[n] = (struct pollfd){ .fd = c->fd, .events = ev };
        s->pfd_conn[n++] = i;
    }
    return n;
}

static void accept_all(http_server_t *s, uint64_t now_ms) {
    for (;;) {
        int fd = accept4(s->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        http_conn_t *slot = NULL;
        for (int i = 0; i < HTTP_MAX_CONNS; i++)
            if (s->conns[i].mode == CONN_FREE) { slot = &s->conns[i]; break; }
        if (!slot) {
            static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ssize_t ignored = send(fd, busy, sizeof busy - 1, MSG_NOSIGNAL);
            (void)ignored;
            close(fd);
            continue;
        }
        memset(slot, 0, sizeof *slot);
        slot->fd = fd;
        slot->file_fd = -1;
        slot->mode = CONN_HTTP;
        slot->last_activity_ms = now_ms;
    }
}

static void handle_http_input(http_server_t *s, http_conn_t *c) {
    while (c->ilen > 0 && c->mode == CONN_HTTP && !c->closing && !c->close_after_write &&
           !http_conn_busy(c)) {                         /* next request only after this response */
        http_req_t r;
        long used = http_parse_request(c->ibuf, c->ilen, &r);
        if (used == 0) return;
        if (used < 0) {
            c->keep_alive = 0;
            http_respond(c, 400, "text/plain", "bad request\n", 12);
            c->ilen = 0;
            return;
        }
        c->keep_alive = r.keep_alive;
        s->on_request(s->ctx, s, c, &r);
        memmove(c->ibuf, c->ibuf + used, c->ilen - (size_t)used);
        c->ilen -= (size_t)used;
    }
}

static void handle_ws_input(http_server_t *s, http_conn_t *c) {
    while (c->ilen > 0 && !c->closing) {
        ws_frame_t f;
        long used = ws_parse_frame(c->ibuf, c->ilen, &f);
        if (used == 0) return;
        if (used < 0) { c->closing = 1; return; }
        if (f.opcode == WS_CLOSE) {
            uint8_t h[10];
            size_t hl = ws_frame_header(h, WS_CLOSE, 0);
            queue(c, h, hl);
            c->close_after_write = 1;
            flush(c);
        } else if (f.opcode == WS_PING) {
            http_ws_send(c, WS_PONG, f.payload, f.len);
        } else if (s->on_ws_message && (f.opcode == WS_TEXT || f.opcode == WS_BINARY)) {
            s->on_ws_message(s->ctx, c, f.opcode, f.payload, f.len);
        }
        memmove(c->ibuf, c->ibuf + used, c->ilen - (size_t)used);
        c->ilen -= (size_t)used;
    }
}

static void handle_input(http_server_t *s, http_conn_t *c) {
    if (c->mode == CONN_HTTP) handle_http_input(s, c);
    if (c->mode == CONN_WS && c->ilen > 0 && !c->closing) handle_ws_input(s, c);
}

void http_server_handle(http_server_t *s, const struct pollfd *pfd, size_t n, uint64_t now_ms) {
    for (size_t k = 0; k < n; k++) {
        int idx = s->pfd_conn[k];
        if (idx < 0) {
            if (pfd[k].revents & POLLIN) accept_all(s, now_ms);
            continue;
        }
        http_conn_t *c = &s->conns[idx];
        if (c->mode == CONN_FREE || c->fd != pfd[k].fd) continue;
        if (pfd[k].revents & (POLLERR | POLLNVAL)) c->closing = 1;
        if (!c->closing && (pfd[k].events & POLLIN) && (pfd[k].revents & (POLLIN | POLLHUP))) {
            ssize_t r = recv(c->fd, c->ibuf + c->ilen, sizeof c->ibuf - c->ilen, 0);
            if (r > 0) {
                c->ilen += (size_t)r;
                c->last_activity_ms = now_ms;
                handle_input(s, c);
            } else if (r == 0) {                         /* peer half-closed */
                if (http_conn_busy(c)) c->close_after_write = 1;      /* deliver what is queued */
                else c->closing = 1;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                c->closing = 1;
            }
        }
        /* POLLHUP without reading: flush to find out whether the peer is gone (send fails). */
        if (!c->closing && (pfd[k].revents & (POLLOUT | POLLHUP))) {
            flush(c);
            /* the response is out: answer the next pipelined request */
            if (!c->closing && c->mode == CONN_HTTP && c->ilen > 0 && !http_conn_busy(c)) handle_input(s, c);
        }
        if (c->sent) { c->last_activity_ms = now_ms; c->sent = 0; }
        if (c->closing) conn_free(s, c);
    }
    /* connections closed by a send failure while serving another connection */
    for (int i = 0; i < HTTP_MAX_CONNS; i++)
        if (s->conns[i].mode != CONN_FREE && s->conns[i].closing) conn_free(s, &s->conns[i]);
}

void http_server_tick(http_server_t *s, uint64_t now_ms) {
    for (int i = 0; i < HTTP_MAX_CONNS; i++) {
        http_conn_t *c = &s->conns[i];
        if (c->mode == CONN_FREE) continue;
        if (c->sent) { c->last_activity_ms = now_ms; c->sent = 0; }   /* sends made outside handle() */
        uint64_t limit = c->mode == CONN_WS ? HTTP_WS_IDLE_MS : HTTP_IDLE_MS;
        if (c->closing || now_ms - c->last_activity_ms > limit) conn_free(s, c);
    }
}
