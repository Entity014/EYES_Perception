/* WebSocket (RFC 6455) pieces: handshake key, server frame headers, client frame parsing. */
#pragma once
#include <stddef.h>
#include <stdint.h>

enum { WS_CONT = 0, WS_TEXT = 1, WS_BINARY = 2, WS_CLOSE = 8, WS_PING = 9, WS_PONG = 10 };

#define WS_MAX_CLIENT_PAYLOAD 4096

void sha1(const uint8_t *data, size_t len, uint8_t out[20]);

/* NUL-terminated output. Returns the encoded length, or 0 if cap is too small. */
size_t base64_encode(const uint8_t *in, size_t n, char *out, size_t cap);

/* Decodes standard base64 (padding optional). Returns bytes written, or -1 on bad input / small cap. */
long base64_decode(const char *in, size_t n, uint8_t *out, size_t cap);

/* Sec-WebSocket-Accept for a Sec-WebSocket-Key. out: 28 chars + NUL. */
void ws_accept_key(const char *client_key, char out[29]);

/* Header of an unmasked server frame with FIN set. Returns its length: 2, 4 or 10. */
size_t ws_frame_header(uint8_t out[10], int opcode, uint64_t payload_len);

typedef struct {
    int fin;
    int opcode;
    uint8_t *payload;   /* points into the parsed buffer, already unmasked */
    size_t len;
} ws_frame_t;

/* Parse one client->server frame at the start of buf. Returns bytes consumed (> 0),
 * 0 if more data is needed, -1 on a protocol error (unmasked or oversized frame). */
long ws_parse_frame(uint8_t *buf, size_t len, ws_frame_t *f);
