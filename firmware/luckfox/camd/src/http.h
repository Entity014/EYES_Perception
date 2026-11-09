/* Single-threaded HTTP/1.1 + WebSocket server driven by poll().
 * At most HTTP_MAX_CONNS connections; output is queued per connection and flushed on POLLOUT. */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#include "extent.h"

#define HTTP_MAX_CONNS 8
#define HTTP_IBUF 8192                      /* max request header + body */
#define HTTP_OBUF_MAX (2u * 1024u * 1024u)  /* absolute ceiling of queued output per connection */
#define HTTP_OBUF_KEEP (64u * 1024u)        /* a drained output buffer larger than this is freed */
#define HTTP_FILE_CHUNK (256u * 1024u)      /* most file bytes sent per flush (one SD read per POLLOUT) */
/* Queued-output cap for WebSocket connections, checked by http_ws_send(). The live hub stops
 * sending to a viewer whose backlog exceeds HUB_BACKLOG_MAX (192 KiB), so the most a viewer
 * can hold is that plus one maximum fragment (RTP_H264_AU_MAX, 1 MiB) plus meta, init and
 * frame headers (< 4 KiB). Written as a number so http.c does not depend on the hub;
 * main.c checks it against the hub constants at compile time. */
#define HTTP_WS_OBUF_MAX ((192u + 1024u + 4u) * 1024u)
#define HTTP_IDLE_MS 15000                  /* HTTP connection with no traffic is closed */
#define HTTP_WS_IDLE_MS 60000               /* WebSocket with no traffic (sends count) is closed */

typedef struct {
    char method[8];
    char path[256];        /* without the query string */
    char query[256];
    char ws_key[64];
    char range[64];
    int upgrade_ws;        /* Upgrade: websocket */
    int chunked;           /* Transfer-Encoding present: rejected by the parser */
    int keep_alive;
    size_t content_length;
    const uint8_t *body;   /* points into the connection's input buffer */
} http_req_t;

typedef enum { CONN_FREE = 0, CONN_HTTP, CONN_WS } conn_mode_t;

typedef struct {
    int fd;
    conn_mode_t mode;
    uint8_t ibuf[HTTP_IBUF];
    size_t ilen;
    uint8_t *obuf;
    size_t olen, ooff, ocap;
    int close_after_write;
    int closing;
    int keep_alive;        /* of the request currently being answered */
    uint64_t last_activity_ms;   /* accept, or the last recv/send progress */
    int sent;              /* send progress not yet stamped into last_activity_ms */
    /* file body still to send after obuf drains (http_respond_extents) */
    extent_t *ext;
    size_t n_ext, next_ext;
    int file_fd;           /* open file of ext[next_ext], or -1 */
    uint64_t file_off, file_rem;
} http_conn_t;

typedef struct http_server http_server_t;
typedef void (*http_request_fn)(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r);
typedef void (*http_ws_message_fn)(void *ctx, http_conn_t *c, int opcode, const uint8_t *data, size_t len);
typedef void (*http_close_fn)(void *ctx, http_conn_t *c);

struct http_server {
    int listen_fd;
    http_conn_t conns[HTTP_MAX_CONNS];
    int pfd_conn[HTTP_MAX_CONNS + 1];   /* pollfd slot -> conn index (-1 = listener) */
    http_request_fn on_request;
    http_ws_message_fn on_ws_message;  /* may be NULL */
    http_close_fn on_close;            /* may be NULL; called before a WS/HTTP conn is freed */
    void *ctx;
};

/* Parse a request at the start of buf. Returns bytes consumed (headers + body),
 * 0 if incomplete, -1 if malformed or too large. */
long http_parse_request(const uint8_t *buf, size_t len, http_req_t *r);

/* port 0 = pick a free port (tests); see http_server_port(). Returns 0 or -1. */
int http_server_init(http_server_t *s, const char *bind_ip, int port, http_request_fn on_request,
                     http_ws_message_fn on_ws, http_close_fn on_close, void *ctx);
int http_server_port(const http_server_t *s);
void http_server_free(http_server_t *s);

/* Fill pollfds (listener + live connections). Returns the number used (<= HTTP_MAX_CONNS + 1). */
size_t http_server_pollfds(http_server_t *s, struct pollfd *pfd, size_t max);
/* Process results for the entries filled by the last http_server_pollfds(). now_ms: monotonic clock. */
void http_server_handle(http_server_t *s, const struct pollfd *pfd, size_t n, uint64_t now_ms);
/* Close connections idle longer than HTTP_IDLE_MS (HTTP) or HTTP_WS_IDLE_MS (WebSocket).
 * Call once per main-loop iteration. */
void http_server_tick(http_server_t *s, uint64_t now_ms);

/* Queue a complete response. Connection is kept alive unless the request asked to close.
 * Sends "Cache-Control: no-store". */
void http_respond(http_conn_t *c, int status, const char *content_type, const void *body, size_t len);
/* Same, with extra header lines (each ending in \r\n) replacing the default Cache-Control. */
void http_respond_ex(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                     const void *body, size_t len);
/* Respond with a body read from files with sendfile(): ext[0..n) are copied, total is their sum.
 * Files are opened when their turn comes; a file that cannot be read aborts the connection. */
void http_respond_extents(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                          const extent_t *ext, size_t n, uint64_t total);
/* Range header for a body of `total` bytes. Returns 0 if absent or not usable (send everything),
 * 1 for a satisfiable single range [*start, *end] (inclusive), -1 if unsatisfiable (416). */
int http_parse_range(const char *range, uint64_t total, uint64_t *start, uint64_t *end);

/* Switch to WebSocket (sends 101). Returns 0, or -1 if the request is not a valid upgrade. */
int http_ws_accept(http_conn_t *c, const http_req_t *r);
/* Queue one WS message. Returns 0, or -1 (nothing queued) if it would exceed HTTP_WS_OBUF_MAX
 * or the connection is closing. */
int http_ws_send(http_conn_t *c, int opcode, const void *data, size_t len);
/* Bytes queued in memory but not yet written to the socket (file bodies not included). */
size_t http_conn_backlog(const http_conn_t *c);
/* A response (memory or file body) is still being sent. */
int http_conn_busy(const http_conn_t *c);
/* Number of connections in WebSocket mode. */
int http_server_ws_count(const http_server_t *s);
