#include "test.h"
#include "fixture.h"
#include "recorder.h"
#include "config.h"

#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

static char rec[64];
static uint64_t fake_free = 1ull << 40;
static uint64_t free_fn(const char *dir) { (void)dir; return fake_free; }

static void feed(recorder_t *r, const h264_params_t *p, size_t from, size_t to) {
    for (size_t i = from; i < to; i++) {
        au_t au = { fx_samples[i].data, fx_samples[i].len, 0xfffff000u + (uint32_t)i * 3000, fx_samples[i].key };
        rec_on_au(r, &au, p, 1000 + i);
    }
}

static void wipe(void) {
    store_session_t *s; size_t n;
    store_list(rec, NULL, &s, &n);
    for (size_t i = 0; i < n; i++) store_delete_session(rec, s[i].id);
    store_list_free(s, n);
}

static uint64_t part_ticks(const char *id, int n, uint64_t *init_len) {
    char p[256];
    uint64_t il = 0, t = 0;
    store_part_path(p, sizeof p, rec, id, n);
    if (fmp4_probe_file(p, &il, &t, NULL) != 0) return (uint64_t)-1;
    if (init_len) *init_len = il;
    return t;
}

static void starts_at_keyframe_rotates_and_joins(void) {
    recorder_t r;
    CHECK_EQ(rec_init(&r, rec, 1, 0, 1000, free_fn, REC_QUEUE_MAX), 0);
    feed(&r, &fx_params, 0, 5);                         /* idle: nothing happens */
    CHECK_EQ(rec_start(&r, 1794238212000LL, 0), 0);
    CHECK_EQ(r.state, REC_ARMED);
    feed(&r, &fx_params, 5, 29);                        /* armed, mid-GOP: still waiting */
    CHECK_EQ(r.state, REC_ARMED);
    feed(&r, &fx_params, 29, 120);                      /* starts at the IDR at frame 30 */
    CHECK_EQ(r.state, REC_RECORDING);
    CHECK_STR(r.id, "00001_20261109-153012");
    CHECK_EQ(r.part, 3);                                /* 1 s segments: 30-59, 60-89, 90-... */
    CHECK_EQ(rec_session_ms(&r), 3000);
    rec_stop(&r, 2000);
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_USER);
    writer_wait_idle(&r.writer);
    CHECK_EQ(writer_error(&r.writer), 0);
    uint64_t il1, il2, il3;
    CHECK_EQ(part_ticks(r.id, 1, &il1), 90000);
    CHECK_EQ(part_ticks(r.id, 2, &il2), 90000);
    CHECK_EQ(part_ticks(r.id, 3, &il3), 90000);
    CHECK_EQ(il1, il2); CHECK_EQ(il2, il3);
    store_session_t *s; size_t n;
    store_list(rec, NULL, &s, &n);
    CHECK_EQ(n, 1);
    CHECK_EQ(s[0].nparts, 3);
    CHECK_EQ(s[0].duration_ms, 3000);                   /* from the index lines */
    CHECK_EQ(s[0].parts[2].duration_ms, 1000);
    store_list_free(s, n);
    /* the session joins into one continuous stream */
    extent_t *ext; size_t ne; uint64_t total;
    CHECK_EQ(store_concat(rec, "00001_20261109-153012", &ext, &ne, &total), 0);
    char joined[256];
    snprintf(joined, sizeof joined, "%s/joined.mp4", rec);
    FILE *o = fopen(joined, "wb");
    for (size_t i = 0; i < ne; i++) {
        FILE *f = fopen(ext[i].path, "rb");
        fseek(f, (long)ext[i].off, SEEK_SET);
        uint8_t *b = malloc(ext[i].len);
        fwrite(b, 1, fread(b, 1, ext[i].len, f), o);
        free(b); fclose(f);
    }
    fclose(o);
    free(ext);
    uint64_t il, t;
    CHECK_EQ(fmp4_probe_file(joined, &il, &t, NULL), 0);
    CHECK_EQ(t, 270000);
    char cmd[512];
    snprintf(cmd, sizeof cmd, "ffprobe -v error -count_frames -select_streams v:0 "
             "-show_entries stream=nb_read_frames -of csv=p=0 %s", joined);
    FILE *pp = popen(cmd, "r");
    char line[64] = "";
    if (pp) { if (!fgets(line, sizeof line, pp)) line[0] = 0; pclose(pp); }
    CHECK_EQ(atoi(line), 90);                           /* frames 30..119 */
    unlink(joined);
    rec_free(&r);
    wipe();
}

static void stop_mid_gop_keeps_partial_gop(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 45);
    CHECK_EQ(rec_part_ms(&r), 1500);
    rec_stop(&r, 0);
    writer_wait_idle(&r.writer);
    CHECK_STR(r.id, "00001_notime");
    CHECK_EQ(part_ticks(r.id, 1, NULL), 45 * 3000);
    rec_free(&r);
    wipe();
}

static void new_parameters_start_a_new_session(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    rec_start(&r, 1794238212000LL, 0);
    feed(&r, &fx_params, 0, 60);
    h264_params_t p2 = fx_params;
    p2.version = 2;
    feed(&r, &p2, 60, 120);                             /* frame 60 is an IDR */
    CHECK_STR(r.id, "00002_20261109-153014");           /* started 2 s later */
    rec_stop(&r, 0);
    writer_wait_idle(&r.writer);
    CHECK_EQ(part_ticks("00001_20261109-153012", 1, NULL), 60 * 3000);
    CHECK_EQ(part_ticks("00002_20261109-153014", 1, NULL), 60 * 3000);
    rec_free(&r);
    wipe();
}

static void back_to_back_sessions_get_distinct_numbers(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    writer_hold(&r.writer, 1);                          /* no folder exists yet when session 2 starts */
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 30);
    rec_stop(&r, 0);
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 30, 60);
    CHECK_STR(r.id, "00002_notime");
    rec_stop(&r, 0);
    writer_hold(&r.writer, 0);
    writer_wait_idle(&r.writer);
    CHECK_EQ(part_ticks("00001_notime", 1, NULL), 30 * 3000);
    CHECK_EQ(part_ticks("00002_notime", 1, NULL), 30 * 3000);
    rec_free(&r);
    wipe();
}

static void full_queue_drops_gops_but_file_stays_valid(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, 20000);   /* queue smaller than one IDR GOP */
    writer_hold(&r.writer, 1);                          /* card stalls */
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 120);
    rec_stop(&r, 0);
    CHECK(r.gaps > 0);
    writer_hold(&r.writer, 0);
    writer_wait_idle(&r.writer);
    uint64_t t = part_ticks(r.id, 1, NULL);
    CHECK(t != (uint64_t)-1);                           /* still a readable fMP4 */
    CHECK(t < 120 * 3000);
    rec_free(&r);
    wipe();
}

static void space_guards(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 200, 1000, free_fn, REC_QUEUE_MAX);
    fake_free = 100ull << 20;                           /* below min_free (200 MiB) */
    CHECK_EQ(rec_start(&r, -1, 0), -1);
    CHECK_EQ(r.stop_reason, REC_STOP_DISK_FULL);
    CHECK_EQ(r.state, REC_IDLE);
    fake_free = 1ull << 40;
    CHECK_EQ(rec_start(&r, -1, 10000), 0);
    feed(&r, &fx_params, 0, 60);
    fake_free = 100ull << 20;                           /* card fills up while recording */
    for (size_t i = 60; i < 120; i++) {
        au_t au = { fx_samples[i].data, fx_samples[i].len, 0xfffff000u + (uint32_t)i * 3000, fx_samples[i].key };
        rec_on_au(&r, &au, &fx_params, 20000 + i);      /* > 1 s later: free space re-read */
    }
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_DISK_FULL);
    writer_wait_idle(&r.writer);
    /* GOP 0-29 was written; GOP 30-59 was due at frame 60, when the card was already full */
    CHECK_EQ(part_ticks(r.id, 1, NULL), 30 * 3000);
    fake_free = 1ull << 40;
    rec_free(&r);
    wipe();

    rec_init(&r, rec, 300, 0, 0, free_fn, REC_QUEUE_MAX); /* max_used 0 MiB: quota exhausted */
    CHECK_EQ(rec_start(&r, -1, 0), 0);                  /* nothing used yet */
    feed(&r, &fx_params, 0, 30);
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_QUOTA);
    rec_free(&r);
    wipe();
}

static void write_errors_stop_recording(void) {
    recorder_t r;
    rec_init(&r, "/proc/camd-cannot-write", 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 31);
    writer_wait_idle(&r.writer);
    rec_tick(&r, 0);
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_WRITE_ERROR);
    CHECK_STR(rec_stop_reason_name(r.stop_reason), "write_error");
    rec_free(&r);
}

/* M3: a full card is reported as disk_full, not as a generic write error. */
static void enospc_is_disk_full(void) {
    recorder_t r;
    CHECK_EQ(rec_init(&r, rec, 300, 0, 1000, free_fn, REC_QUEUE_MAX), 0);
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 31);
    CHECK_EQ(r.state, REC_RECORDING);
    writer_wait_idle(&r.writer);
    pthread_mutex_lock(&r.writer.mu);
    r.writer.error = ENOSPC;                            /* what write() returns on a full card */
    pthread_mutex_unlock(&r.writer.mu);
    rec_tick(&r, 0);
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_DISK_FULL);
    rec_free(&r);
    wipe();
}

static void rejects_overlong_rec_dir(void) {
    recorder_t r;
    char dir[CFG_REC_DIR_MAX + 2];
    memset(dir, 'a', CFG_REC_DIR_MAX + 1);
    dir[0] = '/';
    dir[CFG_REC_DIR_MAX + 1] = 0;                       /* 161 characters */
    CHECK_EQ(rec_init(&r, dir, 300, 0, 1000, free_fn, REC_QUEUE_MAX), -1);
}

TEST_MAIN(fx_load(); snprintf(rec, sizeof rec, "/tmp/camd-rec-XXXXXX"); if (!mkdtemp(rec)) return 1;
          RUN(starts_at_keyframe_rotates_and_joins); RUN(stop_mid_gop_keeps_partial_gop);
          RUN(new_parameters_start_a_new_session); RUN(back_to_back_sessions_get_distinct_numbers);
          RUN(full_queue_drops_gops_but_file_stays_valid);
          RUN(space_guards); RUN(write_errors_stop_recording); RUN(enospc_is_disk_full);
          RUN(rejects_overlong_rec_dir); rmdir(rec); fx_free())
