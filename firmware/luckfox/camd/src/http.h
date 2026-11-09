/* Single-threaded HTTP/1.1 + WebSocket server driven by poll().
 * At most HTTP_MAX_CONNS connections; output is queued per connection and flushed on POLLOUT. */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#define HTTP_MAX_CONNS 8
#define HTTP_IBUF 8192                      /* max request header + body */
#define HTTP_OBUF_MAX (2u * 1024u * 1024u)  /* max queued output per connection */

typedef struct {
    char method[8];
    char path[256];        /* without the query string */
    char query[256];
    char ws_key[64];
    char range[64];
    int upgrade_ws;        /* Upgrade: websocket */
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
/* Process results for the entries filled by the last http_server_pollfds(). */
void http_server_handle(http_server_t *s, const struct pollfd *pfd, size_t n);

/* Queue a complete response. Connection is kept alive unless the request asked to close. */
void http_respond(http_conn_t *c, int status, const char *content_type, const void *body, size_t len);

/* Switch to WebSocket (sends 101). Returns 0, or -1 if the request is not a valid upgrade. */
int http_ws_accept(http_conn_t *c, const http_req_t *r);
/* Queue one WS message. Returns 0, or -1 if it would exceed HTTP_OBUF_MAX (nothing queued). */
int http_ws_send(http_conn_t *c, int opcode, const void *data, size_t len);
/* Bytes queued but not yet written to the socket. */
size_t http_conn_backlog(const http_conn_t *c);
/* Number of connections in WebSocket mode. */
int http_server_ws_count(const http_server_t *s);
