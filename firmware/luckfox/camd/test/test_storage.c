#include "test.h"
#include "fixture.h"
#include "storage.h"

#include <sys/stat.h>
#include <unistd.h>

static char rec[64];

static void mkpath(const char *id) {
    char p[256];
    snprintf(p, sizeof p, "%s/%s", rec, id);
    mkdir(p, 0755);
}

static size_t part(const char *id, int n, size_t from, size_t to, uint32_t *seq, uint64_t *dts) {
    char p[256];
    size_t il;
    store_part_path(p, sizeof p, rec, id, n);
    return fx_write_part(p, from, to, seq, dts, &il);
}

static void append_index(const char *id, int n, uint32_t ms) {
    char p[256], line[32];
    store_index_path(p, sizeof p, rec, id);
    store_index_line(line, sizeof line, n, ms);
    FILE *f = fopen(p, "a"); fputs(line, f); fclose(f);
}

static void names(void) {
    CHECK(store_valid_id("00042_20261109-153012"));
    CHECK(store_valid_id("00001_notime"));
    CHECK(!store_valid_id("0042_20261109-153012"));
    CHECK(!store_valid_id("00042_20261109_153012"));
    CHECK(!store_valid_id("../etc"));
    CHECK(!store_valid_id("00042_notime/../x"));
    CHECK(!store_valid_id(""));
    CHECK_EQ(store_parse_part("001"), 1);
    CHECK_EQ(store_parse_part("999"), 999);
    CHECK_EQ(store_parse_part("000"), -1);
    CHECK_EQ(store_parse_part("01"), -1);
    CHECK_EQ(store_parse_part("001.mp4"), -1);
    CHECK_EQ(store_parse_part("1a2"), -1);
    char id[STORE_ID_LEN];
    store_make_id(id, 42, 1794238212000LL);              /* 2026-11-09 15:30:12 UTC */
    CHECK_STR(id, "00042_20261109-153012");
    CHECK_EQ(store_id_start_ms(id), 1794238212000LL);
    store_make_id(id, 7, -1);
    CHECK_STR(id, "00007_notime");
    CHECK_EQ(store_id_start_ms(id), -1);
}

static void next_seq(void) {
    CHECK_EQ(store_next_seq("/nonexistent/rec"), 1);
    CHECK_EQ(store_next_seq(rec), 1);
    mkpath("00003_notime");
    mkpath("00010_20261109-000000");
    mkpath("junk");
    CHECK_EQ(store_next_seq(rec), 11);
    char p[256];
    snprintf(p, sizeof p, "%s/00003_notime", rec); rmdir(p);
    snprintf(p, sizeof p, "%s/00010_20261109-000000", rec); rmdir(p);
    snprintf(p, sizeof p, "%s/junk", rec); rmdir(p);
}

static void lists_sessions_and_parts(void) {
    const char *a = "00001_20261109-100000", *b = "00002_notime";
    mkpath(a); mkpath(b);
    uint32_t seq = 1; uint64_t dts = 0;
    size_t a1 = part(a, 1, 0, 60, &seq, &dts);
    size_t a2 = part(a, 2, 60, 120, &seq, &dts);
    append_index(a, 1, 2000);                            /* part 2 closed by a "crash": no index line */
    seq = 1; dts = 0;
    size_t b1 = part(b, 1, 0, 30, &seq, &dts);
    size_t b2 = part(b, 2, 30, 60, &seq, &dts);          /* being recorded */
    append_index(b, 1, 1000);
    store_active_t act = { b, 2, 1234 };
    store_session_t *s; size_t n;
    CHECK_EQ(store_list(rec, &act, &s, &n), 0);
    CHECK_EQ(n, 2);
    CHECK_STR(s[0].id, b);                               /* newest first */
    CHECK_EQ(s[0].recording, 1);
    CHECK_EQ(s[0].nparts, 2);
    CHECK_EQ(s[0].parts[1].recording, 1);
    CHECK_EQ(s[0].parts[1].duration_ms, 1234);
    CHECK_EQ(s[0].duration_ms, 2234);
    CHECK_EQ(s[0].start_ms, -1);
    CHECK_STR(s[1].id, a);
    CHECK_EQ(s[1].recording, 0);
    CHECK_EQ(s[1].nparts, 2);
    CHECK_EQ(s[1].parts[0].n, 1);
    CHECK_EQ(s[1].parts[0].duration_ms, 2000);
    CHECK_EQ(s[1].parts[1].duration_ms, 2000);           /* probed: 60 frames */
    CHECK_EQ(s[1].parts[0].bytes, a1);
    CHECK_EQ(s[1].bytes, a1 + a2);
    CHECK_EQ(store_total_bytes(s, n), a1 + a2 + b1 + b2);
    store_list_free(s, n);
}

static void joins_parts_into_one_stream(void) {
    const char *a = "00001_20261109-100000";
    extent_t *ext; size_t n; uint64_t total;
    CHECK_EQ(store_concat(rec, a, &ext, &n, &total), 0);
    CHECK_EQ(n, 2);
    CHECK_EQ(ext[0].off, 0);
    CHECK(ext[1].off > 0);                               /* part 2 starts after its init */
    CHECK_EQ(total, ext[0].len + ext[1].len);
    /* materialise the joined stream and check it plays as 120 frames / 4 s */
    char out[256];
    snprintf(out, sizeof out, "%s/joined.mp4", rec);
    FILE *o = fopen(out, "wb");
    for (size_t i = 0; i < n; i++) {
        FILE *f = fopen(ext[i].path, "rb");
        fseek(f, (long)ext[i].off, SEEK_SET);
        uint8_t *buf = malloc(ext[i].len);
        CHECK_EQ(fread(buf, 1, ext[i].len, f), ext[i].len);
        fwrite(buf, 1, ext[i].len, o);
        free(buf);
        fclose(f);
    }
    fclose(o);
    uint64_t il, ticks;
    CHECK_EQ(fmp4_probe_file(out, &il, &ticks, NULL), 0);
    CHECK_EQ(ticks, 120 * 3000);
    unlink(out);
    free(ext);
    CHECK_EQ(store_concat(rec, "00099_notime", &ext, &n, &total), -1);
    CHECK_EQ(store_concat(rec, "../x", &ext, &n, &total), -1);
}

static void deletes(void) {
    const char *a = "00001_20261109-100000", *b = "00002_notime";
    CHECK_EQ(store_delete_part(rec, a, 2), 0);
    store_session_t *s; size_t n;
    store_list(rec, NULL, &s, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(s[1].nparts, 1);
    store_list_free(s, n);
    CHECK_EQ(store_delete_part(rec, a, 2), -1);           /* already gone */
    CHECK_EQ(store_delete_part(rec, a, 1), 0);            /* last part: session removed */
    char p[256];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", rec, a);
    CHECK(stat(p, &st) != 0);
    CHECK_EQ(store_delete_session(rec, b), 0);
    snprintf(p, sizeof p, "%s/%s", rec, b);
    CHECK(stat(p, &st) != 0);
    CHECK_EQ(store_delete_session(rec, b), -1);
    CHECK_EQ(store_delete_session(rec, "../etc"), -1);
    store_list(rec, NULL, &s, &n);
    CHECK_EQ(n, 0);
    store_list_free(s, n);
}

static void active_session_is_recording_before_its_file_exists(void) {
    const char *a = "00004_20261109-120000", *b = "00005_notime";
    mkpath(a);
    uint32_t seq = 1; uint64_t dts = 0;
    part(a, 1, 0, 60, &seq, &dts);                      /* part 1 closed, part 2 OPEN still queued */
    store_active_t act = { a, 2, 500 };
    store_session_t *s; size_t n;
    CHECK_EQ(store_list(rec, &act, &s, &n), 0);
    CHECK_EQ(n, 1);
    CHECK_EQ(s[0].recording, 1);
    CHECK_EQ(s[0].nparts, 1);
    CHECK_EQ(s[0].parts[0].recording, 0);
    store_list_free(s, n);
    mkpath(b);                                          /* a session with no part file at all */
    store_active_t act2 = { b, 1, 0 };
    CHECK_EQ(store_list(rec, &act2, &s, &n), 0);
    CHECK_EQ(n, 2);
    CHECK_STR(s[0].id, b);
    CHECK_EQ(s[0].recording, 1);
    CHECK_EQ(s[0].nparts, 0);
    CHECK_EQ(s[1].recording, 0);
    store_list_free(s, n);
    CHECK_EQ(store_delete_session(rec, a), 0);
    CHECK_EQ(store_delete_session(rec, b), 0);
}

static void torn_index_line_is_ignored(void) {
    const char *a = "00006_notime";
    mkpath(a);
    uint32_t seq = 1; uint64_t dts = 0;
    part(a, 1, 0, 60, &seq, &dts);                      /* probes to 2000 ms */
    part(a, 2, 60, 120, &seq, &dts);                    /* probes to 2000 ms */
    char p[256];
    store_index_path(p, sizeof p, rec, a);
    FILE *f = fopen(p, "w");
    fputs("001 1000\n002 99", f);                       /* last line torn: no newline */
    fclose(f);
    store_session_t *s; size_t n;
    CHECK_EQ(store_list(rec, NULL, &s, &n), 0);
    CHECK_EQ(n, 1);
    CHECK_EQ(s[0].nparts, 2);
    CHECK_EQ(s[0].parts[0].duration_ms, 1000);
    CHECK_EQ(s[0].parts[1].duration_ms, 2000);          /* probed, not 99 */
    store_list_free(s, n);
    CHECK_EQ(store_delete_session(rec, a), 0);
}

/* Materialise a joined stream; returns its size. */
static uint64_t join_to(const char *out, const extent_t *ext, size_t n) {
    FILE *o = fopen(out, "wb");
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        FILE *f = fopen(ext[i].path, "rb");
        fseek(f, (long)ext[i].off, SEEK_SET);
        uint8_t *buf = malloc(ext[i].len);
        CHECK_EQ(fread(buf, 1, ext[i].len, f), ext[i].len);
        fwrite(buf, 1, ext[i].len, o);
        sum += ext[i].len;
        free(buf);
        fclose(f);
    }
    fclose(o);
    return sum;
}

static void write_bytes(const char *id, int n, const void *data, size_t len) {
    char p[256];
    store_part_path(p, sizeof p, rec, id, n);
    FILE *f = fopen(p, "wb"); if (len) fwrite(data, 1, len, f); fclose(f);
}

static void concat_skips_parts_that_do_not_probe(void) {
    const char *a = "00007_notime";
    mkpath(a);
    uint32_t seq = 1; uint64_t dts = 0;
    write_bytes(a, 1, "", 0);                           /* power cut right after creating part 1 */
    part(a, 2, 0, 60, &seq, &dts);
    part(a, 3, 60, 120, &seq, &dts);
    extent_t *ext; size_t n; uint64_t total;
    CHECK_EQ(store_concat(rec, a, &ext, &n, &total), 0);
    CHECK_EQ(n, 2);
    if (n != 2) { free(ext); store_delete_session(rec, a); return; }
    CHECK_EQ(ext[0].off, 0);                            /* first good part brings its init */
    CHECK(strstr(ext[0].path, "/002.mp4") != NULL);
    CHECK(ext[1].off > 0);
    char out[256];
    snprintf(out, sizeof out, "%s/joined.mp4", rec);
    CHECK_EQ(join_to(out, ext, n), total);
    uint64_t il, ticks;
    CHECK_EQ(fmp4_probe_file(out, &il, &ticks, NULL), 0);
    CHECK_EQ(ticks, 120 * 3000);
    unlink(out);
    free(ext);
    CHECK_EQ(store_delete_session(rec, a), 0);
}

static void concat_drops_a_torn_tail(void) {
    const char *a = "00008_notime";
    mkpath(a);
    uint32_t seq = 1; uint64_t dts = 0;
    part(a, 1, 0, 60, &seq, &dts);
    append_index(a, 1, 2000);
    size_t len2 = part(a, 2, 60, 120, &seq, &dts);
    char p[256];
    store_part_path(p, sizeof p, rec, a, 2);
    CHECK_EQ(truncate(p, (off_t)(len2 - 100)), 0);       /* power cut inside its last mdat */
    extent_t *ext; size_t n; uint64_t total;
    CHECK_EQ(store_concat(rec, a, &ext, &n, &total), 0);
    CHECK_EQ(n, 2);
    if (n != 2) { free(ext); store_delete_session(rec, a); return; }
    CHECK_EQ(total, ext[0].len + ext[1].len);
    char out[256];
    snprintf(out, sizeof out, "%s/joined.mp4", rec);
    CHECK_EQ(join_to(out, ext, n), total);
    uint64_t il, ticks, end;
    CHECK_EQ(fmp4_probe_file(out, &il, &ticks, &end), 0);
    CHECK_EQ(ticks, 90 * 3000);                         /* part 1 + part 2's one complete GOP */
    CHECK_EQ(end, total);                               /* no torn bytes at the end */
    unlink(out);
    free(ext);
    CHECK_EQ(store_delete_session(rec, a), 0);
}

static void concat_fails_when_no_part_is_good(void) {
    const char *a = "00009_notime";
    mkpath(a);
    write_bytes(a, 1, "", 0);
    write_bytes(a, 2, "garbage, not an mp4", 19);
    extent_t *ext; size_t n; uint64_t total;
    CHECK_EQ(store_concat(rec, a, &ext, &n, &total), -1);
    CHECK(ext == NULL);
    CHECK_EQ(store_delete_session(rec, a), 0);
}

static int index_has(const char *id, const char *line) {
    char p[256], buf[256] = { 0 };
    store_index_path(p, sizeof p, rec, id);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    size_t k = fread(buf, 1, sizeof buf - 1, f);
    buf[k] = 0;
    fclose(f);
    return strstr(buf, line) != NULL;
}

static void repairs_index_of_crash_cut_parts(void) {
    const char *a = "00010_notime", *b = "00011_notime";
    mkpath(a); mkpath(b);
    uint32_t seq = 1; uint64_t dts = 0;
    part(a, 1, 0, 60, &seq, &dts);
    append_index(a, 1, 2000);
    part(a, 2, 60, 120, &seq, &dts);                    /* no index line: crash */
    write_bytes(a, 3, "", 0);                           /* empty: crash right after the OPEN */
    char p[256];
    store_index_path(p, sizeof p, rec, a);
    FILE *f = fopen(p, "a"); fputs("003 77", f); fclose(f);   /* torn line: never trusted */
    seq = 1; dts = 0;
    part(b, 1, 0, 30, &seq, &dts);                      /* the active session: left alone */
    CHECK_EQ(store_repair_index(rec, b), 2);
    CHECK(index_has(a, "001 2000\n"));
    CHECK(index_has(a, "002 2000\n"));
    CHECK(index_has(a, "003 0\n"));
    CHECK(!index_has(a, "77"));
    CHECK(!index_has(b, "001"));
    CHECK_EQ(store_repair_index(rec, b), 0);            /* nothing left to probe */
    CHECK_EQ(store_repair_index(rec, NULL), 1);         /* b once it is no longer recording */
    CHECK(index_has(b, "001 1000\n"));
    CHECK_EQ(store_repair_index(rec, NULL), 0);
    store_session_t *s; size_t n;
    CHECK_EQ(store_list(rec, NULL, &s, &n), 0);
    CHECK_EQ(n, 2);
    CHECK_EQ(s[1].duration_ms, 4000);
    uint64_t used = 0;
    CHECK_EQ(store_used_bytes(rec, &used), 0);
    CHECK_EQ(used, store_total_bytes(s, n));
    store_list_free(s, n);
    CHECK_EQ(store_delete_session(rec, a), 0);
    CHECK_EQ(store_delete_session(rec, b), 0);
}

TEST_MAIN(fx_load(); snprintf(rec, sizeof rec, "/tmp/camd-store-XXXXXX"); if (!mkdtemp(rec)) return 1;
          RUN(names); RUN(next_seq); RUN(lists_sessions_and_parts); RUN(joins_parts_into_one_stream); RUN(deletes);
          RUN(active_session_is_recording_before_its_file_exists); RUN(torn_index_line_is_ignored);
          RUN(concat_skips_parts_that_do_not_probe); RUN(concat_drops_a_torn_tail);
          RUN(concat_fails_when_no_part_is_good); RUN(repairs_index_of_crash_cut_parts);
          rmdir(rec); fx_free())
