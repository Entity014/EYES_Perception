/* Non-blocking RTSP client: OPTIONS -> DESCRIBE -> SETUP (TCP interleaved) -> PLAY,
 * then hands every RTP packet on channel 0 to a callback. Reconnects on its own. */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    RTSP_IDLE = 0,       /* waiting to (re)connect */
    RTSP_CONNECTING,
    RTSP_OPTIONS,
    RTSP_DESCRIBE,
    RTSP_SETUP,
    RTSP_PLAY,
    RTSP_PLAYING,
} rtsp_state_t;

typedef struct {
    int status;
    int cseq;
    char session[128];       /* without ";timeout=..." */
    char content_base[256];
    const char *body;        /* points into the parsed buffer */
    size_t body_len;
} rtsp_resp_t;

typedef struct {
    char control[300];       /* absolute URL for SETUP */
    int payload_type;
    char sprop[512];         /* sprop-parameter-sets value, may be empty */
} sdp_info_t;

typedef void (*rtsp_rtp_fn)(void *ctx, const uint8_t *pkt, size_t len);
typedef void (*rtsp_param_fn)(void *ctx, const uint8_t *nal, size_t len);   /* from SDP sprop */

#define RTSP_IBUF (128 * 1024)

typedef struct {
    char url[256];
    char host[64];
    int port;
    int fd;
    rtsp_state_t state;
    int cseq;
    char session[128];
    sdp_info_t sdp;
    uint8_t ibuf[RTSP_IBUF];
    size_t ilen;
    char obuf[1024];
    size_t olen, ooff;
    uint64_t retry_at_ms, last_keepalive_ms, last_rtp_ms;
    int backoff_ms;
    uint32_t generation;     /* incremented every time PLAY succeeds */
    rtsp_rtp_fn on_rtp;
    rtsp_param_fn on_param;
    void *ctx;
} rtsp_client_t;

/* Pure helpers (unit-tested) */
int rtsp_parse_url(const char *url, char *host, size_t host_cap, int *port);   /* numeric IPv4 only */
long rtsp_parse_response(const uint8_t *buf, size_t len, rtsp_resp_t *r);      /* bytes, 0 = need more, -1 = bad */
int sdp_parse(const char *sdp, size_t len, const char *base_url, sdp_info_t *out);

/* Client */
int rtsp_client_init(rtsp_client_t *c, const char *url, rtsp_rtp_fn on_rtp, rtsp_param_fn on_param, void *ctx);
/* Fill one pollfd; returns 0 if there is no socket right now. */
int rtsp_client_pollfd(const rtsp_client_t *c, struct pollfd *pfd);
void rtsp_client_handle(rtsp_client_t *c, short revents, uint64_t now_ms);
/* Call at least every 100 ms: connects, retries with backoff, keepalives, detects a dead stream. */
void rtsp_client_tick(rtsp_client_t *c, uint64_t now_ms);
void rtsp_client_close(rtsp_client_t *c, uint64_t now_ms);
