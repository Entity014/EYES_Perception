#include "fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "annexb.h"

h264_params_t fx_params;
fmp4_sample_t fx_samples[256];
size_t fx_count;
static annexb_t fx;
static uint8_t *bufs[256];

void fx_load(void) {
    if (annexb_load(FX_PATH, &fx) != 0) { fprintf(stderr, "missing %s\n", FX_PATH); exit(1); }
    uint8_t *cur = malloc(fx.size);
    size_t cl = 0;
    for (size_t i = 0; i < fx.count && fx_count < 256; i++) {
        const nal_ref_t *n = &fx.nals[i];
        int t = n->p[0] & 0x1f;
        if (t == 7 && !fx_params.sps_len) { memcpy(fx_params.sps, n->p, n->len); fx_params.sps_len = n->len; continue; }
        if (t == 8 && !fx_params.pps_len) { memcpy(fx_params.pps, n->p, n->len); fx_params.pps_len = n->len; continue; }
        if (t == 7 || t == 8 || t == 9) continue;
        uint8_t *o = cur + cl;
        o[0] = (uint8_t)(n->len >> 24); o[1] = (uint8_t)(n->len >> 16); o[2] = (uint8_t)(n->len >> 8); o[3] = (uint8_t)n->len;
        memcpy(o + 4, n->p, n->len);
        cl += 4 + n->len;
        if (t == 1 || t == 5) {
            bufs[fx_count] = cur;
            fx_samples[fx_count++] = (fmp4_sample_t){ cur, cl, FMP4_DEFAULT_DURATION, t == 5 };
            cur = malloc(fx.size);
            cl = 0;
        }
    }
    free(cur);
    fx_params.version = 1;
}

void fx_free(void) {
    for (size_t i = 0; i < fx_count; i++) free(bufs[i]);
    fx_count = 0;
    annexb_free(&fx);
}

size_t fx_write_part(const char *path, size_t from, size_t to, uint32_t *seq, uint64_t *dts, size_t *init_len) {
    size_t cap = fx.size * 2 + 4096;
    uint8_t *buf = malloc(cap);
    size_t len = fmp4_init_segment(buf, cap, &fx_params);
    *init_len = len;
    for (size_t i = from; i < to;) {
        size_t j = i + 1;
        while (j < to && !fx_samples[j].key) j++;
        size_t n = fmp4_fragment(buf + len, cap - len, (*seq)++, *dts, &fx_samples[i], j - i);
        if (!n) { free(buf); return 0; }
        len += n;
        for (size_t k = i; k < j; k++) *dts += fx_samples[k].duration;
        i = j;
    }
    FILE *f = fopen(path, "wb");
    if (!f) { free(buf); return 0; }
    fwrite(buf, 1, len, f);
    fclose(f);
    free(buf);
    return len;
}
