#include "test.h"
#include "annexb.h"
#include "rtp_h264.h"

#define FIXTURE "test/fixtures/testsrc_640x360_30fps_4s.h264"
#define MTU 1200
#define MAX_FRAMES 200

/* Expected output built from the fixture: one AU per VCL NAL (x264 slices=1). */
typedef struct {
    uint8_t *avcc;
    size_t len;
    int key;
    size_t first_nal, last_nal;   /* NAL index range in the fixture (inclusive) */
} frame_t;

static annexb_t fx;
static frame_t frames[MAX_FRAMES];
static size_t nframes;
static const nal_ref_t *fx_sps, *fx_pps;

static void load_fixture(void) {
    if (annexb_load(FIXTURE, &fx) != 0) { fprintf(stderr, "missing %s\n", FIXTURE); exit(1); }
    size_t first = 0;
    for (size_t i = 0; i < fx.count; i++) {
        int t = fx.nals[i].p[0] & 0x1f;
        if (t == 7 && !fx_sps) fx_sps = &fx.nals[i];
        if (t == 8 && !fx_pps) fx_pps = &fx.nals[i];
        if (t != 1 && t != 5) continue;
        frame_t *f = &frames[nframes++];
        f->first_nal = first;
        f->last_nal = i;
        f->key = (t == 5);
        f->avcc = malloc(fx.size);
        f->len = 0;
        for (size_t k = first; k <= i; k++) {
            int kt = fx.nals[k].p[0] & 0x1f;
            if (kt == 7 || kt == 8 || kt == 9) continue;
            size_t n = fx.nals[k].len;
            uint8_t *o = f->avcc + f->len;
            o[0] = (uint8_t)(n >> 24); o[1] = (uint8_t)(n >> 16); o[2] = (uint8_t)(n >> 8); o[3] = (uint8_t)n;
            memcpy(o + 4, fx.nals[k].p, n);
            f->len += 4 + n;
        }
        first = i + 1;
    }
}

/* ---- packetizer (what a camera does) ---- */
typedef struct { uint8_t b[MTU + 32]; size_t n; } pkt_t;
static pkt_t pkts[20000];
static size_t npkts;
static size_t frame_first_pkt[MAX_FRAMES];
static uint16_t seq0 = 65500;   /* exercise sequence wrap */

static void rtp_header(pkt_t *p, int marker, uint32_t ts) {
    uint16_t seq = (uint16_t)(seq0 + npkts);
    p->b[0] = 0x80; p->b[1] = (uint8_t)((marker << 7) | 96);
    p->b[2] = (uint8_t)(seq >> 8); p->b[3] = (uint8_t)seq;
    p->b[4] = (uint8_t)(ts >> 24); p->b[5] = (uint8_t)(ts >> 16); p->b[6] = (uint8_t)(ts >> 8); p->b[7] = (uint8_t)ts;
    memset(p->b + 8, 0xab, 4);   /* SSRC */
    p->n = 12;
}

static void packetize_all(int with_marker) {
    npkts = 0;
    for (size_t fi = 0; fi < nframes; fi++) {
        frame_t *f = &frames[fi];
        uint32_t ts = 0xfffff000u + (uint32_t)fi * 3000;    /* exercise timestamp wrap */
        frame_first_pkt[fi] = npkts;
        /* collect NALs to send; SPS+PPS go in one STAP-A */
        const nal_ref_t *list[16]; size_t nl = 0;
        const nal_ref_t *sps = NULL, *pps = NULL;
        for (size_t k = f->first_nal; k <= f->last_nal; k++) {
            int t = fx.nals[k].p[0] & 0x1f;
            if (t == 7) sps = &fx.nals[k]; else if (t == 8) pps = &fx.nals[k]; else list[nl++] = &fx.nals[k];
        }
        if (sps && pps) {
            pkt_t *p = &pkts[npkts]; rtp_header(p, 0, ts); npkts++;
            p->b[p->n++] = 24;
            const nal_ref_t *ps[2] = { sps, pps };
            for (int j = 0; j < 2; j++) {
                p->b[p->n++] = (uint8_t)(ps[j]->len >> 8); p->b[p->n++] = (uint8_t)ps[j]->len;
                memcpy(p->b + p->n, ps[j]->p, ps[j]->len); p->n += ps[j]->len;
            }
        }
        for (size_t j = 0; j < nl; j++) {
            const nal_ref_t *nal = list[j];
            int last_nal = (j == nl - 1);
            if (nal->len <= MTU) {
                pkt_t *p = &pkts[npkts]; rtp_header(p, with_marker && last_nal, ts); npkts++;
                memcpy(p->b + p->n, nal->p, nal->len); p->n += nal->len;
            } else {
                size_t off = 1;
                while (off < nal->len) {
                    size_t chunk = nal->len - off > MTU ? MTU : nal->len - off;
                    int start = (off == 1), stop = (off + chunk == nal->len);
                    pkt_t *p = &pkts[npkts]; rtp_header(p, with_marker && last_nal && stop, ts); npkts++;
                    p->b[p->n++] = (uint8_t)((nal->p[0] & 0xe0) | 28);
                    p->b[p->n++] = (uint8_t)((start << 7) | (stop << 6) | (nal->p[0] & 0x1f));
                    memcpy(p->b + p->n, nal->p + off, chunk); p->n += chunk;
                    off += chunk;
                }
            }
        }
    }
}

/* ---- sink ---- */
typedef struct { size_t count; size_t match; size_t keys; uint32_t ts[MAX_FRAMES]; size_t idx[MAX_FRAMES]; } sink_t;

static size_t frame_for_ts(uint32_t ts) { return (size_t)(uint32_t)(ts - 0xfffff000u) / 3000; }

static void on_au(void *ctx, const au_t *au) {
    sink_t *s = ctx;
    size_t fi = frame_for_ts(au->ts90k);
    if (s->count < MAX_FRAMES) { s->ts[s->count] = au->ts90k; s->idx[s->count] = fi; }
    s->count++;
    if (au->key) s->keys++;
    if (fi < nframes && au->len == frames[fi].len && memcmp(au->data, frames[fi].avcc, au->len) == 0 &&
        au->key == frames[fi].key)
        s->match++;
}

static void recovers_every_frame(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    CHECK_EQ(rtp_h264_init(&r, on_au, &s), 0);
    for (size_t i = 0; i < npkts; i++) CHECK_EQ(rtp_h264_push(&r, pkts[i].b, pkts[i].n), 0);
    CHECK_EQ(nframes, 120);
    CHECK_EQ(s.count, 120);
    CHECK_EQ(s.match, 120);
    CHECK_EQ(s.keys, 4);
    CHECK_EQ(r.lost_packets, 0);
    CHECK_EQ(r.params.sps_len, fx_sps->len);
    CHECK_MEM(r.params.sps, fx_sps->p, fx_sps->len);
    CHECK_EQ(r.params.pps_len, fx_pps->len);
    CHECK_MEM(r.params.pps, fx_pps->p, fx_pps->len);
    rtp_h264_free(&r);
}

static void loss_drops_until_next_idr(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    size_t victim = frame_first_pkt[40];          /* frame 40 is a P-frame; IDRs are 0,30,60,90 */
    for (size_t i = 0; i < npkts; i++) if (i != victim) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 100);                       /* 0..39 and 60..119 */
    CHECK_EQ(s.match, 100);
    CHECK_EQ(r.lost_packets, 1);
    CHECK_EQ(s.idx[40], 60);
    rtp_h264_free(&r);
}

static void flushes_on_timestamp_change_without_marker(void) {
    packetize_all(0);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    for (size_t i = 0; i < npkts; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 119);                       /* the last frame is still waiting for its end */
    CHECK_EQ(s.match, 119);
    rtp_h264_free(&r);
}

static void waits_for_idr_when_joining_mid_gop(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    for (size_t i = frame_first_pkt[10]; i < npkts; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 90);                        /* 30..119 */
    CHECK_EQ(s.idx[0], 30);
    rtp_h264_free(&r);
}

static void restart_resyncs_without_counting_loss(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    for (size_t i = 0; i < frame_first_pkt[45]; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 45);
    rtp_h264_restart(&r);                         /* new RTSP session jumps to frame 70 */
    for (size_t i = frame_first_pkt[70]; i < npkts; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(r.lost_packets, 0);
    CHECK_EQ(s.count, 45 + 30);                   /* resumes at IDR 90 */
    CHECK_EQ(s.idx[45], 90);
    rtp_h264_free(&r);
}

static void rejects_garbage(void) {
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    uint8_t short_pkt[5] = { 0x80, 96, 0, 1, 0 };
    CHECK_EQ(rtp_h264_push(&r, short_pkt, sizeof short_pkt), -1);
    uint8_t bad_stap[15] = { 0x80, 96, 0, 1, 0, 0, 0, 0, 1, 2, 3, 4, 24, 0x10, 0x00 };
    CHECK_EQ(rtp_h264_push(&r, bad_stap, sizeof bad_stap), -1);
    rtp_h264_free(&r);
}

TEST_MAIN(load_fixture(); RUN(recovers_every_frame); RUN(loss_drops_until_next_idr);
          RUN(flushes_on_timestamp_change_without_marker); RUN(waits_for_idr_when_joining_mid_gop);
          RUN(restart_resyncs_without_counting_loss); RUN(rejects_garbage);
          for (size_t i = 0; i < nframes; i++) free(frames[i].avcc); annexb_free(&fx))
