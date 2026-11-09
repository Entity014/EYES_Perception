#include "rtp_h264.h"

#include <stdlib.h>
#include <string.h>

int rtp_h264_init(rtp_h264_t *r, au_cb_t cb, void *ctx) {
    memset(r, 0, sizeof *r);
    r->cb = cb;
    r->ctx = ctx;
    r->buf = malloc(RTP_H264_AU_MAX);
    r->drop_until_idr = 1;   /* never start mid-GOP */
    return r->buf ? 0 : -1;
}

void rtp_h264_free(rtp_h264_t *r) {
    free(r->buf);
    r->buf = NULL;
}

void rtp_h264_set_param(rtp_h264_t *r, const uint8_t *nal, size_t len) {
    if (len == 0) return;
    int type = nal[0] & 0x1f;
    if (type == 7 && len <= sizeof r->params.sps) {
        if (len != r->params.sps_len || memcmp(r->params.sps, nal, len) != 0) {
            memcpy(r->params.sps, nal, len);
            r->params.sps_len = len;
            r->params.version++;
        }
    } else if (type == 8 && len <= sizeof r->params.pps) {
        if (len != r->params.pps_len || memcmp(r->params.pps, nal, len) != 0) {
            memcpy(r->params.pps, nal, len);
            r->params.pps_len = len;
            r->params.version++;
        }
    }
}

static void reset_au(rtp_h264_t *r) {
    r->len = 0;
    r->key = 0;
    r->in_fu = 0;
    r->au_broken = 0;
}

void rtp_h264_restart(rtp_h264_t *r) {
    reset_au(r);
    r->have_seq = 0;
    r->have_ts = 0;
    r->drop_until_idr = 1;
}

static void flush_au(rtp_h264_t *r) {
    if (r->in_fu) r->au_broken = 1;   /* a fragmented NAL never got its end */
    if (r->au_broken) r->drop_until_idr = 1;   /* later P-frames reference the broken frame */
    if (r->len > 0 && !r->au_broken) {
        if (r->drop_until_idr && r->key && r->params.sps_len && r->params.pps_len)
            r->drop_until_idr = 0;
        if (!r->drop_until_idr) {
            au_t au = { r->buf, r->len, r->ts, r->key };
            r->cb(r->ctx, &au);
        } else {
            r->dropped_aus++;
        }
    } else if (r->len > 0) {
        r->dropped_aus++;
    }
    reset_au(r);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* Append one complete NAL to the current AU (or into params). */
static void add_nal(rtp_h264_t *r, const uint8_t *nal, size_t len) {
    if (len == 0) return;
    int type = nal[0] & 0x1f;
    if (type == 7 || type == 8) { rtp_h264_set_param(r, nal, len); return; }
    if (type == 9) return;  /* access unit delimiter */
    if (r->len + 4 + len > RTP_H264_AU_MAX) { r->au_broken = 1; return; }
    put_be32(r->buf + r->len, (uint32_t)len);
    memcpy(r->buf + r->len + 4, nal, len);
    r->len += 4 + len;
    if (type == 5) r->key = 1;
}

int rtp_h264_push(rtp_h264_t *r, const uint8_t *pkt, size_t len) {
    if (len < 12 || (pkt[0] >> 6) != 2) return -1;
    size_t hdr = 12 + (size_t)(pkt[0] & 0x0f) * 4;
    if (pkt[0] & 0x10) {                       /* header extension */
        if (len < hdr + 4) return -1;
        hdr += 4 + (size_t)((pkt[hdr + 2] << 8) | pkt[hdr + 3]) * 4;
    }
    if (hdr >= len) return -1;                 /* CSRC list / extension ran past the end */
    size_t end = len;
    if (pkt[0] & 0x20) {                       /* padding */
        uint8_t pad = pkt[len - 1];
        if (pad == 0 || pad > len - hdr) return -1;
        end -= pad;
    }
    if (hdr >= end) return -1;

    int marker = pkt[1] >> 7;
    uint16_t seq = (uint16_t)((pkt[2] << 8) | pkt[3]);
    uint32_t ts = ((uint32_t)pkt[4] << 24) | ((uint32_t)pkt[5] << 16) | ((uint32_t)pkt[6] << 8) | pkt[7];

    int lost = r->have_seq && seq != r->next_seq;
    if (lost) {
        r->lost_packets += (uint16_t)(seq - r->next_seq);
        r->au_broken = 1;          /* the frame being built is incomplete */
        r->drop_until_idr = 1;     /* later P-frames reference what was lost */
    }
    r->next_seq = (uint16_t)(seq + 1);
    r->have_seq = 1;

    if (r->have_ts && ts != r->ts) {
        flush_au(r);               /* previous frame ended without a marker */
        r->au_broken = lost;       /* the lost packet may have been this frame's first */
    }
    r->ts = ts;
    r->have_ts = 1;

    const uint8_t *p = pkt + hdr;
    size_t n = end - hdr;
    int type = p[0] & 0x1f;

    if (type >= 1 && type <= 23) {
        add_nal(r, p, n);
    } else if (type == 24) {                   /* STAP-A */
        size_t i = 1;
        while (i + 2 <= n) {
            size_t sz = (size_t)((p[i] << 8) | p[i + 1]);
            i += 2;
            if (sz == 0 || i + sz > n) { r->au_broken = 1; return -1; }
            add_nal(r, p + i, sz);
            i += sz;
        }
    } else if (type == 28) {                   /* FU-A */
        if (n < 2) { r->au_broken = 1; return -1; }
        int start = p[1] >> 7, stop = (p[1] >> 6) & 1;
        uint8_t nal_hdr = (uint8_t)((p[0] & 0xe0) | (p[1] & 0x1f));
        if (start) {
            if (r->in_fu) {                    /* previous fragment never ended: discard its bytes */
                r->len = r->fu_start;
                r->au_broken = 1;
            }
            if (r->len + 5 > RTP_H264_AU_MAX) { r->au_broken = 1; return 0; }
            r->fu_start = r->len;
            r->buf[r->len + 4] = nal_hdr;
            r->len += 5;
            r->in_fu = 1;
        } else if (!r->in_fu) {
            r->au_broken = 1;                  /* middle of a fragment we never saw start */
            return 0;
        }
        if (r->len + (n - 2) > RTP_H264_AU_MAX) { r->au_broken = 1; r->in_fu = 0; return 0; }
        memcpy(r->buf + r->len, p + 2, n - 2);
        r->len += n - 2;
        if (stop) {
            size_t nal_len = r->len - r->fu_start - 4;
            uint8_t *nal = r->buf + r->fu_start + 4;
            int t = nal[0] & 0x1f;
            r->in_fu = 0;
            if (t == 7 || t == 8 || t == 9) {  /* parameter set / AUD: not part of the AU */
                if (t != 9) rtp_h264_set_param(r, nal, nal_len);
                r->len = r->fu_start;
            } else {
                put_be32(r->buf + r->fu_start, (uint32_t)nal_len);
                if (t == 5) r->key = 1;
            }
        }
    } else {
        r->au_broken = 1;                      /* this frame's data is lost */
        return -1;                             /* STAP-B, MTAP, FU-B: not used by rkipc */
    }

    if (marker) flush_au(r);
    return 0;
}
