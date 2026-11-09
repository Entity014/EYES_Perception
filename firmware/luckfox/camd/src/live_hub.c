#include "live_hub.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fmp4.h"
#include "h264_sps.h"

#define FRAG_MAX (RTP_H264_AU_MAX + 256)

int hub_init(live_hub_t *h, hub_io_t io) {
    memset(h, 0, sizeof *h);
    h->io = io;
    h->pend = malloc(RTP_H264_AU_MAX);
    h->frag = malloc(FRAG_MAX);
    h->seq = 1;
    return (h->pend && h->frag) ? 0 : -1;
}

void hub_free(live_hub_t *h) {
    free(h->pend);
    free(h->frag);
    h->pend = h->frag = NULL;
}

int hub_add(live_hub_t *h, void *conn) {
    for (int i = 0; i < HUB_MAX_CLIENTS; i++) {
        if (h->clients[i].state == HUB_FREE) {
            h->clients[i] = (hub_client_t){ conn, HUB_WAITING_KEY, 0 };
            return 0;
        }
    }
    return -1;
}

void hub_remove(live_hub_t *h, void *conn) {
    for (int i = 0; i < HUB_MAX_CLIENTS; i++)
        if (h->clients[i].state != HUB_FREE && h->clients[i].conn == conn)
            h->clients[i] = (hub_client_t){ 0 };
}

int hub_count(const live_hub_t *h) {
    int n = 0;
    for (int i = 0; i < HUB_MAX_CLIENTS; i++) n += h->clients[i].state != HUB_FREE;
    return n;
}

void hub_reset_stream(live_hub_t *h) { h->have_pend = 0; }

static void refresh_init(live_hub_t *h, const h264_params_t *p) {
    if (p->version == h->params_version && h->init_len) return;
    sps_info_t si = { 0 };
    if (sps_parse(p->sps, p->sps_len, &si) != 0) return;
    size_t n = fmp4_init_segment(h->init, sizeof h->init, p);
    if (n == 0) return;
    char codec[16];
    sps_codec_string(&si, codec);
    snprintf(h->meta, sizeof h->meta, "{\"type\":\"meta\",\"codec\":\"%s\",\"width\":%d,\"height\":%d}",
             codec, si.width, si.height);
    h->init_len = n;
    h->params_version = p->version;
    for (int i = 0; i < HUB_MAX_CLIENTS; i++)        /* everyone needs the new init */
        if (h->clients[i].state == HUB_STREAMING) h->clients[i].state = HUB_WAITING_KEY;
}

static void deliver(live_hub_t *h, const uint8_t *frag, size_t len, int key) {
    for (int i = 0; i < HUB_MAX_CLIENTS; i++) {
        hub_client_t *c = &h->clients[i];
        if (c->state == HUB_FREE) continue;
        if (c->state == HUB_STREAMING && h->io.backlog(c->conn) > HUB_BACKLOG_MAX) c->state = HUB_WAITING_KEY;
        if (c->state == HUB_WAITING_KEY) {
            if (!key || h->io.backlog(c->conn) > HUB_BACKLOG_MAX) { c->skipped++; continue; }
            if (h->io.send(c->conn, 0, h->meta, strlen(h->meta)) != 0 ||
                h->io.send(c->conn, 1, h->init, h->init_len) != 0) { c->skipped++; continue; }
            c->state = HUB_STREAMING;
        }
        if (h->io.send(c->conn, 1, frag, len) != 0) { c->state = HUB_WAITING_KEY; c->skipped++; }
    }
}

void hub_on_au(live_hub_t *h, const au_t *au, const h264_params_t *p) {
    /* The held-back frame was encoded with the previous parameters: send it before
     * switching to a new init segment. */
    if (h->have_pend && h->init_len) {
        uint32_t dur = fmp4_ts_delta(h->pend_ts, au->ts90k);
        fmp4_sample_t s = { h->pend, h->pend_len, dur, h->pend_key };
        size_t n = fmp4_fragment(h->frag, FRAG_MAX, h->seq++, h->dts, &s, 1);
        h->dts += dur;
        if (n) deliver(h, h->frag, n, h->pend_key);
    }
    refresh_init(h, p);
    if (au->len > RTP_H264_AU_MAX) { h->have_pend = 0; return; }
    memcpy(h->pend, au->data, au->len);
    h->pend_len = au->len;
    h->pend_ts = au->ts90k;
    h->pend_key = au->key;
    h->have_pend = 1;
}
