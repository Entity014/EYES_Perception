/* Live view fan-out: turns access units into one-frame fMP4 fragments and sends them
 * to up to HUB_MAX_CLIENTS WebSocket clients.
 *
 * A client receives: a JSON text message {"type":"meta",...}, the init segment, then
 * fragments, always starting at a keyframe. A client whose output backlog grows past
 * HUB_BACKLOG_MAX is skipped until the next keyframe (and re-sent meta + init). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "rtp_h264.h"

#define HUB_MAX_CLIENTS 3
#define HUB_BACKLOG_MAX (96u * 1024u)    /* ~0.25 s at the C3 link's 390 kB/s. Measured 2026-12-04: IDR 8-10 KB, P frames 4 KB (max 25 KB) at 1.1 Mbps; a 2 Mbps CBR burst stays well below this */

typedef struct {
    /* returns 0 if queued, -1 if not */
    int (*send)(void *conn, int binary, const void *data, size_t len);
    size_t (*backlog)(void *conn);
} hub_io_t;

typedef enum { HUB_FREE = 0, HUB_WAITING_KEY, HUB_STREAMING } hub_state_t;

typedef struct {
    void *conn;
    hub_state_t state;
    uint64_t skipped;          /* fragments not sent because the client was behind */
} hub_client_t;

typedef struct {
    hub_io_t io;
    hub_client_t clients[HUB_MAX_CLIENTS];
    uint8_t init[1024];
    size_t init_len;
    uint32_t params_version;
    char meta[192];
    /* one access unit held back until the next one tells us its duration */
    uint8_t *pend;
    size_t pend_len;
    uint32_t pend_ts;
    int pend_key;
    int have_pend;
    uint8_t *frag;
    uint32_t seq;
    uint64_t dts;
} live_hub_t;

int hub_init(live_hub_t *h, hub_io_t io);      /* 0, or -1 out of memory */
void hub_free(live_hub_t *h);
int hub_add(live_hub_t *h, void *conn);        /* 0, or -1 if HUB_MAX_CLIENTS reached */
void hub_remove(live_hub_t *h, void *conn);
int hub_count(const live_hub_t *h);
/* Feed every access unit; p is the depacketizer's current SPS/PPS. */
void hub_on_au(live_hub_t *h, const au_t *au, const h264_params_t *p);
/* Forget the held-back frame (call when the RTSP stream restarts). */
void hub_reset_stream(live_hub_t *h);
