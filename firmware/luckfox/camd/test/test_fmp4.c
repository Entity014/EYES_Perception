#include "test.h"
#include "annexb.h"
#include "fmp4.h"
#include <unistd.h>

#define FIXTURE "test/fixtures/testsrc_640x360_30fps_4s.h264"

static annexb_t fx;
static h264_params_t params;
static fmp4_sample_t samples[200];
static uint8_t *sample_buf[200];
static size_t nsamples;

static void load(void) {
    if (annexb_load(FIXTURE, &fx) != 0) { fprintf(stderr, "missing %s\n", FIXTURE); exit(1); }
    uint8_t *cur = malloc(fx.size); size_t cur_len = 0;
    for (size_t i = 0; i < fx.count; i++) {
        const nal_ref_t *n = &fx.nals[i];
        int t = n->p[0] & 0x1f;
        if (t == 7 && !params.sps_len) { memcpy(params.sps, n->p, n->len); params.sps_len = n->len; continue; }
        if (t == 8 && !params.pps_len) { memcpy(params.pps, n->p, n->len); params.pps_len = n->len; continue; }
        if (t == 7 || t == 8 || t == 9) continue;
        uint8_t *o = cur + cur_len;
        o[0] = (uint8_t)(n->len >> 24); o[1] = (uint8_t)(n->len >> 16); o[2] = (uint8_t)(n->len >> 8); o[3] = (uint8_t)n->len;
        memcpy(o + 4, n->p, n->len);
        cur_len += 4 + n->len;
        if (t == 1 || t == 5) {
            sample_buf[nsamples] = cur;
            samples[nsamples] = (fmp4_sample_t){ cur, cur_len, FMP4_DEFAULT_DURATION, t == 5 };
            nsamples++;
            cur = malloc(fx.size); cur_len = 0;
        }
    }
    free(cur);
}

/* Write frames [from, to) as fragments of one GOP each, continuing seq/dts. */
static size_t write_part(uint8_t *out, size_t cap, size_t from, size_t to, uint32_t *seq, uint64_t *dts,
                         size_t *init_len) {
    size_t len = fmp4_init_segment(out, cap, &params);
    *init_len = len;
    size_t i = from;
    while (i < to) {
        size_t j = i + 1;
        while (j < to && !samples[j].key) j++;
        size_t n = fmp4_fragment(out + len, cap - len, (*seq)++, *dts, &samples[i], j - i);
        if (n == 0) return 0;
        len += n;
        for (size_t k = i; k < j; k++) *dts += samples[k].duration;
        i = j;
    }
    return len;
}

static void save(const char *path, const uint8_t *p, size_t n) {
    FILE *f = fopen(path, "wb"); fwrite(p, 1, n, f); fclose(f);
}

/* Runs ffprobe; fills frames, width, height, duration_ms. Returns 0 if ffprobe ran. */
static int probe(const char *path, long *frames, long *w, long *h, long *dur_ms) {
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "ffprobe -v error -count_frames -select_streams v:0 "
             "-show_entries stream=nb_read_frames,width,height:format=duration -of default=nw=1 %s", path);
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    char line[256];
    *frames = *w = *h = *dur_ms = -1;
    while (fgets(line, sizeof line, p)) {
        if (!strncmp(line, "nb_read_frames=", 15)) *frames = atol(line + 15);
        else if (!strncmp(line, "width=", 6)) *w = atol(line + 6);
        else if (!strncmp(line, "height=", 7)) *h = atol(line + 7);
        else if (!strncmp(line, "duration=", 9)) *dur_ms = (long)(atof(line + 9) * 1000 + 0.5);
    }
    return pclose(p) == 0 ? 0 : -1;
}

/* ffmpeg full decode; returns number of bytes ffmpeg printed (0 = clean). */
static long decode_errors(const char *path) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "ffmpeg -nostdin -v error -i %s -f null - 2>&1", path);
    FILE *p = popen(cmd, "r");
    long n = 0; int c;
    while ((c = fgetc(p)) != EOF) { n++; fputc(c, stderr); }
    pclose(p);
    return n;
}

static void init_segment_rejects_missing_params(void) {
    uint8_t buf[1024];
    h264_params_t empty = { 0 };
    CHECK_EQ(fmp4_init_segment(buf, sizeof buf, &empty), 0);
    CHECK_EQ(fmp4_init_segment(buf, 100, &params), 0);   /* cap too small */
}

static void single_file_plays(void) {
    size_t cap = fx.size * 2;
    uint8_t *buf = malloc(cap);
    uint32_t seq = 1; uint64_t dts = 0; size_t init_len;
    size_t len = write_part(buf, cap, 0, nsamples, &seq, &dts, &init_len);
    CHECK(len > 0);
    save("build/fmp4_single.mp4", buf, len);
    long frames, w, h, dur;
    CHECK_EQ(probe("build/fmp4_single.mp4", &frames, &w, &h, &dur), 0);
    CHECK_EQ(frames, 120);
    CHECK_EQ(w, 640);
    CHECK_EQ(h, 360);
    CHECK_EQ(dur, 4000);
    CHECK_EQ(decode_errors("build/fmp4_single.mp4"), 0);
    free(buf);
}

static void parts_concatenate_into_one_stream(void) {
    size_t cap = fx.size * 2;
    uint8_t *a = malloc(cap), *b = malloc(cap);
    uint32_t seq = 1; uint64_t dts = 0; size_t init_a, init_b;
    size_t la = write_part(a, cap, 0, 60, &seq, &dts, &init_a);
    size_t lb = write_part(b, cap, 60, nsamples, &seq, &dts, &init_b);
    CHECK_EQ(init_a, init_b);
    CHECK_MEM(a, b, init_a);                          /* identical init segments */
    save("build/fmp4_part2.mp4", b, lb);
    long frames, w, h, dur;
    probe("build/fmp4_part2.mp4", &frames, &w, &h, &dur);
    CHECK_EQ(frames, 60);                             /* a later part plays on its own */
    CHECK_EQ(decode_errors("build/fmp4_part2.mp4"), 0);

    memcpy(a + la, b + init_b, lb - init_b);          /* "download all": part 2 minus its init */
    save("build/fmp4_concat.mp4", a, la + lb - init_b);
    probe("build/fmp4_concat.mp4", &frames, &w, &h, &dur);
    CHECK_EQ(frames, 120);
    CHECK_EQ(dur, 4000);
    CHECK_EQ(decode_errors("build/fmp4_concat.mp4"), 0);
    free(a); free(b);
}

static void probes_init_length_and_playable_duration(void) {
    size_t cap = fx.size * 2;
    uint8_t *buf = malloc(cap);
    uint32_t seq = 1; uint64_t dts = 0; size_t init_len;
    size_t len = write_part(buf, cap, 0, nsamples, &seq, &dts, &init_len);
    save("build/fmp4_probe.mp4", buf, len);
    uint64_t il = 0, dur = 0;
    CHECK_EQ(fmp4_probe_file("build/fmp4_probe.mp4", &il, &dur, NULL), 0);
    CHECK_EQ(il, init_len);
    CHECK_EQ(dur, 120 * 3000);
    il = 0;
    CHECK_EQ(fmp4_probe_file("build/fmp4_probe.mp4", &il, NULL, NULL), 0);   /* init only */
    CHECK_EQ(il, init_len);
    save("build/fmp4_cut.mp4", buf, len - 100);         /* power cut inside the last mdat */
    CHECK_EQ(fmp4_probe_file("build/fmp4_cut.mp4", &il, &dur, NULL), 0);
    CHECK_EQ(dur, 90 * 3000);                           /* three complete GOP fragments */
    uint64_t end = 0, end_full = 0;
    CHECK_EQ(fmp4_probe_file("build/fmp4_probe.mp4", &il, NULL, &end_full), 0);
    CHECK_EQ(end_full, len);                            /* complete file: playable to the last byte */
    CHECK_EQ(fmp4_probe_file("build/fmp4_cut.mp4", &il, NULL, &end), 0);
    CHECK(end > init_len && end < len - 100);           /* stops before the torn fragment */
    save("build/fmp4_trimmed.mp4", buf, (size_t)end);
    uint64_t end2 = 0;
    CHECK_EQ(fmp4_probe_file("build/fmp4_trimmed.mp4", &il, &dur, &end2), 0);
    CHECK_EQ(dur, 90 * 3000);                           /* nothing playable was cut away */
    CHECK_EQ(end2, end);
    save("build/fmp4_initonly.mp4", buf, init_len);
    CHECK_EQ(fmp4_probe_file("build/fmp4_initonly.mp4", &il, &dur, &end), 0);
    CHECK_EQ(dur, 0);
    CHECK_EQ(end, init_len);                            /* no fragment: the init alone */
    save("build/fmp4_garbage.mp4", (const uint8_t *)"not an mp4 at all", 17);
    CHECK_EQ(fmp4_probe_file("build/fmp4_garbage.mp4", &il, &dur, NULL), -1);
    CHECK_EQ(fmp4_probe_file("build/does-not-exist.mp4", &il, &dur, NULL), -1);
    free(buf);
}

/* Big-endian helpers for hand-built boxes. */
static void be32_put(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static size_t box_hdr(uint8_t *p, uint32_t size, const char type[4]) {
    be32_put(p, size);
    memcpy(p + 4, type, 4);
    return 8;
}

static void probe_survives_hostile_boxes(void) {
    alarm(5);                                           /* a hang fails the suite instead of stalling it */
    size_t cap = fx.size + 4096;
    uint8_t *buf = malloc(cap);
    size_t init = fmp4_init_segment(buf, cap, &params);
    CHECK(init > 0);
    uint64_t il = 0, dur = 99;

    /* 64-bit largesize far past the end of the file */
    size_t n = init;
    n += box_hdr(buf + n, 1, "mdat");
    memset(buf + n, 0xff, 8); buf[n + 7] = 0xf0; n += 8;    /* largesize 0xFFFFFFFFFFFFFFF0 */
    save("build/fmp4_hostile1.mp4", buf, n);
    CHECK_EQ(fmp4_probe_file("build/fmp4_hostile1.mp4", &il, &dur, NULL), 0);
    CHECK_EQ(dur, 0);
    CHECK_EQ(il, init);

    /* largesize that wraps pos + bs back to 0: an unchecked parser re-reads the file forever */
    n = init;
    n += box_hdr(buf + n, 1, "mdat");
    uint64_t wrap = (uint64_t)0 - (uint64_t)init;           /* pos + wrap == 0 (mod 2^64) */
    for (int i = 0; i < 8; i++) buf[n + i] = (uint8_t)(wrap >> (56 - 8 * i));
    n += 8;
    save("build/fmp4_hostile3.mp4", buf, n);
    dur = 99;
    CHECK_EQ(fmp4_probe_file("build/fmp4_hostile3.mp4", &il, &dur, NULL), 0);
    CHECK_EQ(dur, 0);

    /* trun with no per-sample fields and 4e9 claimed samples, then a complete mdat */
    n = init;
    n += box_hdr(buf + n, 32, "moof");
    n += box_hdr(buf + n, 24, "traf");
    n += box_hdr(buf + n, 16, "trun");
    memset(buf + n, 0, 4); n += 4;                          /* version 0, flags 0 */
    be32_put(buf + n, 0xffffffffu); n += 4;                 /* sample_count */
    n += box_hdr(buf + n, 12, "mdat");
    memcpy(buf + n, "abcd", 4); n += 4;
    save("build/fmp4_hostile2.mp4", buf, n);
    dur = 99;
    CHECK_EQ(fmp4_probe_file("build/fmp4_hostile2.mp4", &il, &dur, NULL), 0);
    CHECK_EQ(dur, 0);

    alarm(0);
    free(buf);
}

static void fragment_size_is_exact(void) {
    size_t need = fmp4_fragment_size(samples, 30);
    uint8_t *buf = malloc(need);
    CHECK_EQ(fmp4_fragment(buf, need, 1, 0, samples, 30), need);
    CHECK_EQ(fmp4_fragment(buf, need - 1, 1, 0, samples, 30), 0);
    free(buf);
}

static void ts_delta_handles_wrap_and_jumps(void) {
    CHECK_EQ(fmp4_ts_delta(1000, 4000), 3000);
    CHECK_EQ(fmp4_ts_delta(0xffffff00u, 0x00000b00u), 3072);   /* 32-bit wrap */
    CHECK_EQ(fmp4_ts_delta(5000, 5000), FMP4_DEFAULT_DURATION);
    CHECK_EQ(fmp4_ts_delta(5000, 4000), FMP4_DEFAULT_DURATION); /* backwards */
    CHECK_EQ(fmp4_ts_delta(0, 11 * 90000), FMP4_DEFAULT_DURATION);
}

TEST_MAIN(load(); RUN(init_segment_rejects_missing_params); RUN(single_file_plays);
          RUN(parts_concatenate_into_one_stream); RUN(probes_init_length_and_playable_duration); RUN(probe_survives_hostile_boxes);
          RUN(fragment_size_is_exact); RUN(ts_delta_handles_wrap_and_jumps);
          for (size_t i = 0; i < nsamples; i++) free(sample_buf[i]); annexb_free(&fx))
