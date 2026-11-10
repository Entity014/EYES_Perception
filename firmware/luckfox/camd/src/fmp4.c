#include "fmp4.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "h264_sps.h"

typedef struct {
    uint8_t *p;
    size_t cap, len;
    int overflow;
} bw_t;

static void put(bw_t *w, const void *src, size_t n) {
    if (w->overflow || w->len + n > w->cap) { w->overflow = 1; return; }
    memcpy(w->p + w->len, src, n);
    w->len += n;
}
static void u8(bw_t *w, uint8_t v) { put(w, &v, 1); }
static void u16(bw_t *w, uint16_t v) { uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v }; put(w, b, 2); }
static void u32(bw_t *w, uint32_t v) {
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    put(w, b, 4);
}
static void u64(bw_t *w, uint64_t v) { u32(w, (uint32_t)(v >> 32)); u32(w, (uint32_t)v); }
static void zeros(bw_t *w, size_t n) { while (n--) u8(w, 0); }

static size_t box(bw_t *w, const char type[4]) {
    size_t at = w->len;
    u32(w, 0);
    put(w, type, 4);
    return at;
}
static size_t fullbox(bw_t *w, const char type[4], uint8_t version, uint32_t flags) {
    size_t at = box(w, type);
    u32(w, ((uint32_t)version << 24) | (flags & 0xffffff));
    return at;
}
static void end(bw_t *w, size_t at) {
    if (w->overflow) return;
    uint32_t sz = (uint32_t)(w->len - at);
    w->p[at] = (uint8_t)(sz >> 24); w->p[at + 1] = (uint8_t)(sz >> 16);
    w->p[at + 2] = (uint8_t)(sz >> 8); w->p[at + 3] = (uint8_t)sz;
}
static void matrix(bw_t *w) {
    static const uint32_t m[9] = { 0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; i++) u32(w, m[i]);
}

size_t fmp4_init_segment(uint8_t *out, size_t cap, const h264_params_t *p) {
    sps_info_t si;
    if (!p->sps_len || !p->pps_len || sps_parse(p->sps, p->sps_len, &si) != 0) return 0;
    bw_t w = { out, cap, 0, 0 };

    size_t ftyp = box(&w, "ftyp");
    put(&w, "isom", 4); u32(&w, 0x200);
    put(&w, "isomiso6avc1mp41", 16);
    end(&w, ftyp);

    size_t moov = box(&w, "moov");
    size_t mvhd = fullbox(&w, "mvhd", 0, 0);
    u32(&w, 0); u32(&w, 0); u32(&w, 1000); u32(&w, 0);    /* times, timescale, duration */
    u32(&w, 0x00010000); u16(&w, 0x0100); zeros(&w, 10);   /* rate, volume, reserved */
    matrix(&w); zeros(&w, 24); u32(&w, 2);                 /* pre_defined, next_track_ID */
    end(&w, mvhd);

    size_t trak = box(&w, "trak");
    size_t tkhd = fullbox(&w, "tkhd", 0, 3);               /* enabled | in_movie */
    u32(&w, 0); u32(&w, 0); u32(&w, 1); u32(&w, 0); u32(&w, 0);
    zeros(&w, 8); u16(&w, 0); u16(&w, 0); u16(&w, 0); u16(&w, 0);
    matrix(&w);
    u32(&w, (uint32_t)si.width << 16); u32(&w, (uint32_t)si.height << 16);
    end(&w, tkhd);

    size_t mdia = box(&w, "mdia");
    size_t mdhd = fullbox(&w, "mdhd", 0, 0);
    u32(&w, 0); u32(&w, 0); u32(&w, FMP4_TIMESCALE); u32(&w, 0);
    u16(&w, 0x55c4); u16(&w, 0);                           /* language "und" */
    end(&w, mdhd);
    size_t hdlr = fullbox(&w, "hdlr", 0, 0);
    u32(&w, 0); put(&w, "vide", 4); zeros(&w, 12); put(&w, "VideoHandler", 13);
    end(&w, hdlr);

    size_t minf = box(&w, "minf");
    size_t vmhd = fullbox(&w, "vmhd", 0, 1);
    zeros(&w, 8);
    end(&w, vmhd);
    size_t dinf = box(&w, "dinf");
    size_t dref = fullbox(&w, "dref", 0, 0);
    u32(&w, 1);
    size_t url = fullbox(&w, "url ", 0, 1);                /* self-contained */
    end(&w, url);
    end(&w, dref);
    end(&w, dinf);

    size_t stbl = box(&w, "stbl");
    size_t stsd = fullbox(&w, "stsd", 0, 0);
    u32(&w, 1);
    size_t avc1 = box(&w, "avc1");
    zeros(&w, 6); u16(&w, 1);                              /* reserved, data_reference_index */
    zeros(&w, 16);                                         /* pre_defined, reserved */
    u16(&w, (uint16_t)si.width); u16(&w, (uint16_t)si.height);
    u32(&w, 0x00480000); u32(&w, 0x00480000); u32(&w, 0);  /* 72 dpi, reserved */
    u16(&w, 1); zeros(&w, 32); u16(&w, 0x0018); u16(&w, 0xffff);
    size_t avcc = box(&w, "avcC");
    u8(&w, 1); u8(&w, p->sps[1]); u8(&w, p->sps[2]); u8(&w, p->sps[3]);
    u8(&w, 0xff);                                          /* 4-byte NAL lengths */
    u8(&w, 0xe1); u16(&w, (uint16_t)p->sps_len); put(&w, p->sps, p->sps_len);
    u8(&w, 1);    u16(&w, (uint16_t)p->pps_len); put(&w, p->pps, p->pps_len);
    end(&w, avcc);
    end(&w, avc1);
    end(&w, stsd);
    size_t stts = fullbox(&w, "stts", 0, 0); u32(&w, 0); end(&w, stts);
    size_t stsc = fullbox(&w, "stsc", 0, 0); u32(&w, 0); end(&w, stsc);
    size_t stsz = fullbox(&w, "stsz", 0, 0); u32(&w, 0); u32(&w, 0); end(&w, stsz);
    size_t stco = fullbox(&w, "stco", 0, 0); u32(&w, 0); end(&w, stco);
    end(&w, stbl);
    end(&w, minf);
    end(&w, mdia);
    end(&w, trak);

    size_t mvex = box(&w, "mvex");
    size_t trex = fullbox(&w, "trex", 0, 0);
    u32(&w, 1); u32(&w, 1); u32(&w, 0); u32(&w, 0); u32(&w, 0);
    end(&w, trex);
    end(&w, mvex);
    end(&w, moov);

    return w.overflow ? 0 : w.len;
}

/* moof = 8 + mfhd 16 + traf(8 + tfhd 16 + tfdt 20 + trun 20 + 12n) ; mdat = 8 + data */
static size_t moof_size(size_t n) { return 8 + 16 + 8 + 16 + 20 + 20 + 12 * n; }

size_t fmp4_fragment_size(const fmp4_sample_t *s, size_t n) {
    size_t data = 0;
    for (size_t i = 0; i < n; i++) data += s[i].len;
    return moof_size(n) + 8 + data;
}

size_t fmp4_fragment(uint8_t *out, size_t cap, uint32_t seq, uint64_t base_dts,
                     const fmp4_sample_t *s, size_t n) {
    bw_t w = { out, cap, 0, 0 };
    if (n == 0 || fmp4_fragment_size(s, n) > cap) return 0;

    size_t moof = box(&w, "moof");
    size_t mfhd = fullbox(&w, "mfhd", 0, 0); u32(&w, seq); end(&w, mfhd);
    size_t traf = box(&w, "traf");
    size_t tfhd = fullbox(&w, "tfhd", 0, 0x020000); u32(&w, 1); end(&w, tfhd);   /* default-base-is-moof */
    size_t tfdt = fullbox(&w, "tfdt", 1, 0); u64(&w, base_dts); end(&w, tfdt);
    size_t trun = fullbox(&w, "trun", 0, 0x000701);   /* data-offset, duration, size, flags */
    u32(&w, (uint32_t)n);
    u32(&w, (uint32_t)(moof_size(n) + 8));            /* first sample right after the mdat header */
    for (size_t i = 0; i < n; i++) {
        u32(&w, s[i].duration);
        u32(&w, (uint32_t)s[i].len);
        u32(&w, s[i].key ? 0x02000000u : 0x01010000u);   /* sync / non-sync, depends-on */
    }
    end(&w, trun);
    end(&w, traf);
    end(&w, moof);

    size_t mdat = box(&w, "mdat");
    for (size_t i = 0; i < n; i++) put(&w, s[i].data, s[i].len);
    end(&w, mdat);
    return w.overflow ? 0 : w.len;
}

uint32_t fmp4_ts_delta(uint32_t prev_ts, uint32_t ts) {
    uint32_t d = ts - prev_ts;
    if (d == 0 || d > 10u * FMP4_TIMESCALE) return FMP4_DEFAULT_DURATION;
    return d;
}

/* ---------- reading ---------- */

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Sum of sample durations in one moof (box payload, after its 8-byte header). */
static uint64_t moof_duration(const uint8_t *p, size_t n) {
    uint64_t total = 0;
    for (size_t i = 0; i + 8 <= n;) {                   /* children of moof */
        uint32_t sz = rd32(p + i);
        if (sz < 8 || i + sz > n) break;
        if (!memcmp(p + i + 4, "traf", 4)) {
            uint32_t default_dur = 0;
            for (size_t j = i + 8; j + 8 <= i + sz;) {  /* children of traf */
                uint32_t bs = rd32(p + j);
                if (bs < 8 || j + bs > i + sz) break;
                const uint8_t *b = p + j + 8;
                size_t bl = bs - 8;
                if (!memcmp(p + j + 4, "tfhd", 4) && bl >= 8) {
                    uint32_t fl = rd32(b) & 0xffffff;
                    size_t o = 8;                       /* version/flags + track_ID */
                    if (fl & 0x01) o += 8;
                    if (fl & 0x02) o += 4;
                    if ((fl & 0x08) && o + 4 <= bl) default_dur = rd32(b + o);
                } else if (!memcmp(p + j + 4, "trun", 4) && bl >= 8) {
                    uint32_t fl = rd32(b) & 0xffffff;
                    uint32_t count = rd32(b + 4);
                    size_t o = 8;
                    if (fl & 0x001) o += 4;
                    if (fl & 0x004) o += 4;
                    size_t per = (size_t)(((fl & 0x100) != 0) + ((fl & 0x200) != 0) + ((fl & 0x400) != 0) +
                                          ((fl & 0x800) != 0)) * 4;
                    if (per == 0) {                     /* no per-sample fields: every sample has default_dur */
                        if (count <= 1000000u) total += (uint64_t)default_dur * count;
                    } else {
                        uint64_t fit = o <= bl ? (bl - o) / per : 0;   /* samples the box can hold */
                        if (count > fit) count = (uint32_t)fit;
                        for (uint32_t k = 0; k < count; k++, o += per)
                            total += (fl & 0x100) ? rd32(b + o) : default_dur;
                    }
                }
                j += bs;
            }
        }
        i += sz;
    }
    return total;
}

int fmp4_probe_file(const char *path, uint64_t *init_len, uint64_t *duration, uint64_t *playable_end) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    uint64_t size = (uint64_t)st.st_size, pos = 0, total = 0, pending = 0, end = 0;
    int seen = 0, ok = -1;                              /* boxes seen: ftyp=1, moov=2 */
    uint8_t *moof = NULL;
    while (pos + 8 <= size) {
        uint8_t h[16];
        if (pread(fd, h, 16 <= size - pos ? 16 : 8, (off_t)pos) < 8) break;
        uint64_t bs = rd32(h), hl = 8;
        if (bs == 1) { if (size - pos < 16) break; bs = ((uint64_t)rd32(h + 8) << 32) | rd32(h + 12); hl = 16; }
        else if (bs == 0) bs = size - pos;
        /* pos < size here, so size - pos cannot wrap; bs is file-controlled and may not. */
        if (bs < hl || bs > size - pos) break;          /* header lies, or the box runs past EOF */
        if (seen < 2) {
            if (memcmp(h + 4, seen == 0 ? "ftyp" : "moov", 4) != 0) break;
            if (++seen == 2) {
                *init_len = end = pos + bs;
                ok = 0;
                if (!duration && !playable_end) break;  /* only the init was asked for */
            }
        } else if (!memcmp(h + 4, "moof", 4)) {
            if (bs > 1u << 20) break;
            if (duration) {                             /* only the box walk is needed for playable_end */
                uint8_t *nb = realloc(moof, (size_t)bs);
                if (!nb) break;
                moof = nb;
                if (pread(fd, moof, (size_t)bs, (off_t)pos) != (ssize_t)bs) break;
                pending = moof_duration(moof + hl, (size_t)(bs - hl));
            }
        } else if (!memcmp(h + 4, "mdat", 4)) {
            total += pending;                           /* bs already checked: the mdat is complete */
            pending = 0;
            end = pos + bs;
        }
        pos += bs;                                      /* cannot wrap: bs <= size - pos */
    }
    free(moof);
    close(fd);
    if (ok == 0 && duration) *duration = total;
    if (ok == 0 && playable_end) *playable_end = end;
    return ok;
}
