#include "recorder.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>

#include "config.h"
#include "fmp4.h"

static uint64_t statvfs_free(const char *dir) {
    struct statvfs v;
    if (statvfs(dir, &v) != 0) return 0;
    return (uint64_t)v.f_bavail * (uint64_t)v.f_frsize;
}

int rec_init(recorder_t *r, const char *rec_dir, int segment_sec, int min_free_mb, int max_used_mb,
             rec_free_fn free_fn, size_t queue_max) {
    if (strlen(rec_dir) > CFG_REC_DIR_MAX) return -1;
    memset(r, 0, sizeof *r);
    snprintf(r->rec_dir, sizeof r->rec_dir, "%s", rec_dir);
    r->segment_ticks = (uint64_t)segment_sec * FMP4_TIMESCALE;
    r->min_free = (uint64_t)min_free_mb << 20;
    r->max_used = (uint64_t)max_used_mb << 20;
    r->free_bytes = free_fn ? free_fn : statvfs_free;
    r->gop = malloc(REC_GOP_MAX);
    if (!r->gop) return -1;
    store_used_bytes(rec_dir, &r->used);               /* stays 0 if rec_dir is unreadable */
    return writer_start(&r->writer, queue_max, REC_SYNC_MS);
}

void rec_free(recorder_t *r) {
    rec_stop(r, 0);
    writer_stop(&r->writer);
    free(r->gop);
    r->gop = NULL;
}

void rec_set_used(recorder_t *r, uint64_t bytes) { r->used = bytes; }

const char *rec_stop_reason_name(rec_stop_t s) {
    switch (s) {
    case REC_STOP_USER: return "user";
    case REC_STOP_DISK_FULL: return "disk_full";
    case REC_STOP_QUOTA: return "quota";
    case REC_STOP_WRITE_ERROR: return "write_error";
    default: return "";
    }
}

static uint64_t free_now(recorder_t *r, uint64_t now_ms) {
    if (!r->have_free || now_ms - r->free_checked_ms >= 1000) {
        r->free_cache = r->free_bytes(r->rec_dir);
        r->free_checked_ms = now_ms;
        r->have_free = 1;
    }
    return r->free_cache;
}

/* Space check before writing `more` bytes. Sets stop_reason and returns -1 when out of room. */
static int room_for(recorder_t *r, uint64_t more, uint64_t now_ms) {
    if (free_now(r, now_ms) < r->min_free + more) { r->stop_reason = REC_STOP_DISK_FULL; return -1; }
    if (r->used + more > r->max_used) { r->stop_reason = REC_STOP_QUOTA; return -1; }
    return 0;
}

int rec_start(recorder_t *r, int64_t epoch_ms, uint64_t now_ms) {
    if (r->state != REC_IDLE) return 0;
    r->have_free = 0;                                   /* fresh reading */
    if (room_for(r, 0, now_ms) != 0) return -1;
    writer_clear_error(&r->writer);
    r->stop_reason = REC_STOP_NONE;
    r->start_epoch_ms = epoch_ms;
    r->state = REC_ARMED;
    return 0;
}

/* ---------- parts ---------- */

static void part_failed(recorder_t *r) {
    if (r->stop_reason == REC_STOP_NONE) r->stop_reason = REC_STOP_WRITE_ERROR;
    r->state = REC_IDLE;
    r->nframes = 0;
    r->gop_len = 0;
}

static void open_part(recorder_t *r) {
    char dir[EXTENT_PATH_MAX], path[EXTENT_PATH_MAX];
    store_session_dir(dir, sizeof dir, r->rec_dir, r->id);
    store_part_path(path, sizeof path, r->rec_dir, r->id, r->part);
    if (writer_open(&r->writer, dir, path, r->init, r->init_len) != 0) { part_failed(r); return; }
    r->used += r->init_len;
    r->part_start_dts = r->dts;
}

static void close_part(recorder_t *r) {
    char idx[EXTENT_PATH_MAX], line[64];
    store_index_path(idx, sizeof idx, r->rec_dir, r->id);
    store_index_line(line, sizeof line, r->part, (uint32_t)((r->dts - r->part_start_dts) / 90));
    if (writer_close(&r->writer, idx, line) != 0) part_failed(r);
}

/* Write the collected GOP as one fragment. last_duration: duration of its final frame. */
static void flush_gop(recorder_t *r, uint32_t last_duration, uint64_t now_ms) {
    if (r->nframes == 0) return;
    fmp4_sample_t s[256];
    uint64_t total = 0;
    for (size_t i = 0; i < r->nframes; i++) {
        uint32_t d = i + 1 < r->nframes ? fmp4_ts_delta(r->frames[i].ts, r->frames[i + 1].ts) : last_duration;
        s[i] = (fmp4_sample_t){ r->gop + r->frames[i].off, r->frames[i].len, d, r->frames[i].key };
        total += d;
    }
    size_t need = fmp4_fragment_size(s, r->nframes);
    uint8_t *buf = r->gop_dropped ? NULL : malloc(need);
    int written = 0;
    if (buf && room_for(r, need, now_ms) == 0) {
        size_t n = fmp4_fragment(buf, need, r->seq, r->dts, s, r->nframes);
        if (n && writer_write(&r->writer, buf, n) == 0) {
            r->used += n;
            written = 1;
        }
    }
    if (!written) {
        free(buf);
        if (r->stop_reason == REC_STOP_NONE) r->gaps++;   /* dropped (queue full / GOP too big) */
    }
    r->seq++;                                           /* keep numbering and time continuous */
    r->dts += total;
    r->nframes = 0;
    r->gop_len = 0;
    r->gop_dropped = 0;
}

static void end_session(recorder_t *r, uint32_t last_duration, uint64_t now_ms) {
    flush_gop(r, last_duration, now_ms);
    close_part(r);
    r->state = REC_IDLE;
}

void rec_stop(recorder_t *r, uint64_t now_ms) {
    if (r->state == REC_RECORDING) {
        uint32_t last = r->nframes >= 2 ? fmp4_ts_delta(r->frames[r->nframes - 2].ts, r->frames[r->nframes - 1].ts)
                                        : FMP4_DEFAULT_DURATION;
        end_session(r, last, now_ms);
        if (r->stop_reason == REC_STOP_NONE) r->stop_reason = REC_STOP_USER;
    }
    r->state = REC_IDLE;
}

static void begin_session(recorder_t *r, const h264_params_t *p) {
    int on_disk = store_next_seq(r->rec_dir);
    if (on_disk > r->next_seq) r->next_seq = on_disk;
    store_make_id(r->id, r->next_seq++, r->start_epoch_ms);
    r->part = 1;
    r->seq = 1;
    r->dts = 0;
    r->session_start_dts = 0;
    r->params_version = p->version;
    r->state = REC_RECORDING;
    open_part(r);
}

static void add_frame(recorder_t *r, const au_t *au) {
    const size_t max = sizeof r->frames / sizeof r->frames[0];
    if (r->nframes == max) {                            /* absurdly long GOP: keep timing, drop data */
        r->gop_dropped = 1;
        r->frames[max - 1].ts = au->ts90k;
        return;
    }
    rec_frame_t *f = &r->frames[r->nframes++];
    f->ts = au->ts90k;
    f->key = au->key;
    f->off = r->gop_len;
    f->len = 0;
    if (r->gop_dropped || r->gop_len + au->len > REC_GOP_MAX) { r->gop_dropped = 1; return; }
    f->len = au->len;
    memcpy(r->gop + r->gop_len, au->data, au->len);
    r->gop_len += au->len;
}

void rec_on_au(recorder_t *r, const au_t *au, const h264_params_t *p, uint64_t now_ms) {
    if (r->state == REC_IDLE) return;
    if (r->state == REC_RECORDING && p->version != r->params_version) {
        /* camera reconfigured: close this session, continue in a new one */
        uint32_t last = r->nframes ? fmp4_ts_delta(r->frames[r->nframes - 1].ts, au->ts90k) : FMP4_DEFAULT_DURATION;
        end_session(r, last, now_ms);
        if (r->stop_reason != REC_STOP_NONE) return;
        if (r->start_epoch_ms >= 0) r->start_epoch_ms += (int64_t)((r->dts - r->session_start_dts) / 90);
        r->state = REC_ARMED;
    }
    if (r->state == REC_ARMED) {
        if (!au->key) return;
        r->init_len = fmp4_init_segment(r->init, sizeof r->init, p);
        if (!r->init_len) return;
        if (room_for(r, r->init_len, now_ms) != 0) { r->state = REC_IDLE; return; }
        begin_session(r, p);
        if (r->state == REC_RECORDING) add_frame(r, au);
        return;
    }
    /* recording */
    if (au->key && r->nframes) {
        flush_gop(r, fmp4_ts_delta(r->frames[r->nframes - 1].ts, au->ts90k), now_ms);
        if (r->stop_reason != REC_STOP_NONE) {          /* ran out of room while writing */
            close_part(r);
            r->state = REC_IDLE;
            return;
        }
        if (r->dts - r->part_start_dts >= r->segment_ticks && r->part < STORE_MAX_PARTS) {
            close_part(r);
            if (r->state != REC_RECORDING) return;
            r->part++;
            open_part(r);
            if (r->state != REC_RECORDING) return;
        }
    }
    add_frame(r, au);
}

void rec_tick(recorder_t *r, uint64_t now_ms) {
    (void)now_ms;
    int err = r->state != REC_IDLE ? writer_error(&r->writer) : 0;
    if (err) {
        r->stop_reason = err == ENOSPC || err == EDQUOT ? REC_STOP_DISK_FULL : REC_STOP_WRITE_ERROR;
        r->nframes = 0;
        r->gop_len = 0;
        if (r->state == REC_RECORDING) close_part(r);
        r->state = REC_IDLE;
    }
}

static uint32_t pending_ticks(const recorder_t *r) {
    if (r->nframes == 0) return 0;
    return (uint32_t)(r->frames[r->nframes - 1].ts - r->frames[0].ts) + FMP4_DEFAULT_DURATION;
}

uint32_t rec_session_ms(const recorder_t *r) {
    if (r->state != REC_RECORDING) return 0;
    return (uint32_t)((r->dts - r->session_start_dts + pending_ticks(r)) / 90);
}

uint32_t rec_part_ms(const recorder_t *r) {
    if (r->state != REC_RECORDING) return 0;
    return (uint32_t)((r->dts - r->part_start_dts + pending_ticks(r)) / 90);
}
