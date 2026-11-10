#include "storage.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fmp4.h"

/* ---------- names ---------- */

static int digits(const char *s, int n) {
    for (int i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) return 0;
    return 1;
}

int store_valid_id(const char *id) {
    size_t len = strlen(id);
    if (len < 7 || !digits(id, 5) || id[5] != '_') return 0;
    if (len == 12 && !strcmp(id + 6, "notime")) return 1;
    return len == 21 && digits(id + 6, 8) && id[14] == '-' && digits(id + 15, 6);
}

int store_parse_part(const char *name) {
    if (strlen(name) != 3 || !digits(name, 3)) return -1;
    int n = atoi(name);
    return n >= 1 ? n : -1;
}

void store_make_id(char out[STORE_ID_LEN], int seq, int64_t epoch_ms) {
    if (epoch_ms < 0) { snprintf(out, STORE_ID_LEN, "%05d_notime", seq % 100000); return; }
    time_t t = (time_t)(epoch_ms / 1000);
    struct tm tm;
    gmtime_r(&t, &tm);
    char tmp[64];                                       /* wide enough for any int; fields are bounded */
    snprintf(tmp, sizeof tmp, "%05d_%04d%02d%02d-%02d%02d%02d", seq % 100000, (tm.tm_year + 1900) % 10000,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    snprintf(out, STORE_ID_LEN, "%.21s", tmp);
}

int64_t store_id_start_ms(const char *id) {
    if (!store_valid_id(id) || strlen(id) != 21) return -1;
    struct tm tm = { 0 };
    char b[5] = { 0 };
    memcpy(b, id + 6, 4); tm.tm_year = atoi(b) - 1900;
    b[2] = 0;
    memcpy(b, id + 10, 2); tm.tm_mon = atoi(b) - 1;
    memcpy(b, id + 12, 2); tm.tm_mday = atoi(b);
    memcpy(b, id + 15, 2); tm.tm_hour = atoi(b);
    memcpy(b, id + 17, 2); tm.tm_min = atoi(b);
    memcpy(b, id + 19, 2); tm.tm_sec = atoi(b);
    return (int64_t)timegm(&tm) * 1000;
}

int store_next_seq(const char *rec_dir) {
    DIR *d = opendir(rec_dir);
    if (!d) return 1;
    int max = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!store_valid_id(e->d_name)) continue;
        int seq = atoi(e->d_name);
        if (seq > max) max = seq;
    }
    closedir(d);
    return max + 1;
}

/* ---------- paths ---------- */

static int fit(int n, size_t cap) { return n < 0 || (size_t)n >= cap ? -1 : 0; }

int store_session_dir(char *out, size_t cap, const char *rec_dir, const char *id) {
    return fit(snprintf(out, cap, "%s/%s", rec_dir, id), cap);
}

int store_part_path(char *out, size_t cap, const char *rec_dir, const char *id, int n) {
    return fit(snprintf(out, cap, "%s/%s/%03d.mp4", rec_dir, id, n), cap);
}

int store_index_path(char *out, size_t cap, const char *rec_dir, const char *id) {
    return fit(snprintf(out, cap, "%s/%s/index", rec_dir, id), cap);
}

int store_index_line(char *out, size_t cap, int n, uint32_t duration_ms) {
    return fit(snprintf(out, cap, "%03d %u\n", n, duration_ms), cap);
}

/* ---------- listing ---------- */

/* Durations recorded in index: dur[n] for n in 1..STORE_MAX_PARTS, UINT32_MAX = not listed. */
/* Next complete "NNN ms\n" line of an index. A torn last line (crash mid-append, no newline) or any
 * other unparsable line is skipped, so its duration is never trusted. */
static int next_index_line(FILE *f, int *n, unsigned *ms) {
    char line[64];
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        if (len == 0 || line[len - 1] != '\n') {      /* torn, or longer than the buffer: drop the rest */
            if (len == sizeof line - 1) {
                int c;
                do c = fgetc(f); while (c != '\n' && c != EOF);
            }
            continue;
        }
        if (sscanf(line, "%d %u", n, ms) == 2) return 1;
    }
    return 0;
}

static void read_index(const char *rec_dir, const char *id, uint32_t *dur) {
    for (int i = 0; i <= STORE_MAX_PARTS; i++) dur[i] = UINT32_MAX;
    char path[EXTENT_PATH_MAX];
    if (store_index_path(path, sizeof path, rec_dir, id) != 0) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    int n;
    unsigned ms;
    while (next_index_line(f, &n, &ms))
        if (n >= 1 && n <= STORE_MAX_PARTS) dur[n] = ms;
    fclose(f);
}

static int cmp_part(const void *a, const void *b) {
    return ((const store_part_t *)a)->n - ((const store_part_t *)b)->n;
}

/* probe: measure parts that have no index line (crash-cut). Only the listing does; deleting, joining and
 * counting bytes never walk part files. */
static int load_session(const char *rec_dir, const char *id, const store_active_t *active, int probe,
                        store_session_t *out) {
    memset(out, 0, sizeof *out);
    snprintf(out->id, sizeof out->id, "%s", id);
    out->seq = atoi(id);
    out->start_ms = store_id_start_ms(id);
    char dir[EXTENT_PATH_MAX];
    if (store_session_dir(dir, sizeof dir, rec_dir, id) != 0) return -1;
    DIR *d = opendir(dir);
    if (!d) return -1;
    uint32_t *dur = malloc((STORE_MAX_PARTS + 1) * sizeof *dur);
    if (!dur) { closedir(d); return -1; }
    read_index(rec_dir, id, dur);
    int is_active = active && active->id && !strcmp(active->id, id);
    out->recording = is_active;                         /* from the descriptor: the file may not exist yet */
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        if (len != 7 || strcmp(e->d_name + 3, ".mp4") != 0) continue;
        char num[4] = { e->d_name[0], e->d_name[1], e->d_name[2], 0 };
        int n = store_parse_part(num);
        if (n < 1) continue;
        char path[EXTENT_PATH_MAX];
        struct stat st;
        if (store_part_path(path, sizeof path, rec_dir, id, n) != 0 || stat(path, &st) != 0) continue;
        if (out->nparts == cap) {
            cap = cap ? cap * 2 : 8;
            store_part_t *np = realloc(out->parts, cap * sizeof *np);
            if (!np) break;
            out->parts = np;
        }
        store_part_t *p = &out->parts[out->nparts++];
        p->n = n;
        p->bytes = (uint64_t)st.st_size;
        p->recording = is_active && active->part == n;
        if (p->recording) {
            p->duration_ms = active->duration_ms;
        } else if (dur[n] != UINT32_MAX) {
            p->duration_ms = dur[n];
        } else if (probe) {                             /* closed by a crash: measure what is playable */
            uint64_t il, ticks = 0;
            p->duration_ms = fmp4_probe_file(path, &il, &ticks, NULL) == 0 ? (uint32_t)(ticks / 90) : 0;
        } else {
            p->duration_ms = 0;
        }
        out->bytes += p->bytes;
        out->duration_ms += p->duration_ms;
    }
    closedir(d);
    free(dur);
    if (out->nparts) qsort(out->parts, out->nparts, sizeof *out->parts, cmp_part);
    return 0;
}

static int cmp_session(const void *a, const void *b) {
    return ((const store_session_t *)b)->seq - ((const store_session_t *)a)->seq;   /* newest first */
}

static int list_sessions(const char *rec_dir, const store_active_t *active, int probe, store_session_t **out,
                         size_t *n) {
    *out = NULL;
    *n = 0;
    DIR *d = opendir(rec_dir);
    if (!d) return errno == ENOENT ? 0 : -1;
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!store_valid_id(e->d_name)) continue;
        store_session_t s;
        if (load_session(rec_dir, e->d_name, active, probe, &s) != 0) continue;
        if (s.nparts == 0 && !(active && active->id && !strcmp(active->id, s.id))) { free(s.parts); continue; }
        if (*n == cap) {
            cap = cap ? cap * 2 : 16;
            store_session_t *ns = realloc(*out, cap * sizeof *ns);
            if (!ns) { free(s.parts); break; }
            *out = ns;
        }
        (*out)[(*n)++] = s;
    }
    closedir(d);
    if (*n) qsort(*out, *n, sizeof **out, cmp_session);
    return 0;
}

int store_list(const char *rec_dir, const store_active_t *active, store_session_t **out, size_t *n) {
    return list_sessions(rec_dir, active, 1, out, n);
}

int store_used_bytes(const char *rec_dir, uint64_t *out) {
    store_session_t *s;
    size_t n;
    if (list_sessions(rec_dir, NULL, 0, &s, &n) != 0) return -1;
    *out = store_total_bytes(s, n);
    store_list_free(s, n);
    return 0;
}

void store_list_free(store_session_t *s, size_t n) {
    for (size_t i = 0; i < n; i++) free(s[i].parts);
    free(s);
}

uint64_t store_total_bytes(const store_session_t *s, size_t n) {
    uint64_t t = 0;
    for (size_t i = 0; i < n; i++) t += s[i].bytes;
    return t;
}

/* ---------- joined stream ---------- */

int store_concat(const char *rec_dir, const char *id, extent_t **ext, size_t *n, uint64_t *total) {
    *ext = NULL;
    *n = 0;
    *total = 0;
    if (!store_valid_id(id)) return -1;
    store_session_t s;
    if (load_session(rec_dir, id, NULL, 0, &s) != 0 || s.nparts == 0) { free(s.parts); return -1; }
    *ext = calloc(s.nparts, sizeof **ext);
    if (!*ext) { free(s.parts); return -1; }
    size_t k = 0;
    for (size_t i = 0; i < s.nparts; i++) {
        extent_t *e = &(*ext)[k];
        uint64_t init_len = 0, end = 0;
        if (store_part_path(e->path, sizeof e->path, rec_dir, id, s.parts[i].n) != 0) continue;
        /* Every part before the last was synced and closed before the next one was opened, so only
         * the last can end in a torn fragment: only it gets the full box walk. */
        int last = i + 1 == s.nparts;
        if (fmp4_probe_file(e->path, &init_len, NULL, last ? &end : NULL) != 0) continue;   /* crash-cut init */
        if (!last) end = s.parts[i].bytes;
        e->off = k == 0 ? 0 : init_len;               /* later parts: fragments only */
        if (end <= e->off) continue;                  /* a later part with no complete fragment */
        e->len = end - e->off;
        *total += e->len;
        k++;
    }
    free(s.parts);
    if (k == 0) { free(*ext); *ext = NULL; *total = 0; return -1; }
    *n = k;
    return 0;
}

/* ---------- index repair ---------- */

/* Give every part of one session an index line, probing the ones that have none. Returns lines added. */
static int repair_session(const char *rec_dir, const char *id) {
    store_session_t s;
    if (load_session(rec_dir, id, NULL, 0, &s) != 0) return 0;
    uint32_t *dur = malloc((STORE_MAX_PARTS + 1) * sizeof *dur);
    if (!dur) { free(s.parts); return 0; }
    read_index(rec_dir, id, dur);
    int added = 0;
    for (size_t i = 0; i < s.nparts; i++) {
        int pn = s.parts[i].n;
        if (dur[pn] != UINT32_MAX) continue;
        char path[EXTENT_PATH_MAX];
        uint64_t il, ticks = 0;
        if (store_part_path(path, sizeof path, rec_dir, id, pn) != 0) continue;
        dur[pn] = fmp4_probe_file(path, &il, &ticks, NULL) == 0 ? (uint32_t)(ticks / 90) : 0;
        added++;
    }
    free(s.parts);
    if (added) {                                      /* rewrite whole: drops a torn last line too */
        char path[EXTENT_PATH_MAX], tmp[EXTENT_PATH_MAX + 8];
        FILE *out = NULL;
        if (store_index_path(path, sizeof path, rec_dir, id) == 0) {
            snprintf(tmp, sizeof tmp, "%s.tmp", path);
            out = fopen(tmp, "w");
        }
        if (!out) { free(dur); return 0; }
        for (int pn = 1; pn <= STORE_MAX_PARTS; pn++)
            if (dur[pn] != UINT32_MAX) fprintf(out, "%03d %u\n", pn, dur[pn]);
        int ok = fflush(out) == 0 && fdatasync(fileno(out)) == 0;
        if (fclose(out) != 0) ok = 0;
        if (!ok || rename(tmp, path) != 0) { unlink(tmp); added = 0; }
    }
    free(dur);
    return added;
}

int store_repair_index(const char *rec_dir, const char *skip_id) {
    DIR *d = opendir(rec_dir);
    if (!d) return 0;
    int added = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!store_valid_id(e->d_name) || (skip_id && !strcmp(skip_id, e->d_name))) continue;
        added += repair_session(rec_dir, e->d_name);
    }
    closedir(d);
    return added;
}

/* ---------- deleting ---------- */

static int remove_index_entry(const char *rec_dir, const char *id, int n) {
    char path[EXTENT_PATH_MAX], tmp[EXTENT_PATH_MAX + 8];
    if (store_index_path(path, sizeof path, rec_dir, id) != 0) return -1;
    FILE *in = fopen(path, "r");
    if (!in) return 0;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *out = fopen(tmp, "w");
    if (!out) { fclose(in); return -1; }
    int pn;
    unsigned ms;
    while (next_index_line(in, &pn, &ms))
        if (pn != n) fprintf(out, "%03d %u\n", pn, ms);
    fclose(in);
    if (fclose(out) != 0) return -1;
    return rename(tmp, path);
}

static int remove_session_dir(const char *rec_dir, const char *id) {
    char path[EXTENT_PATH_MAX];
    if (store_index_path(path, sizeof path, rec_dir, id) == 0) unlink(path);
    if (store_session_dir(path, sizeof path, rec_dir, id) != 0) return -1;
    return rmdir(path);
}

int store_delete_part(const char *rec_dir, const char *id, int n) {
    if (!store_valid_id(id) || n < 1 || n > STORE_MAX_PARTS) return -1;
    char path[EXTENT_PATH_MAX];
    if (store_part_path(path, sizeof path, rec_dir, id, n) != 0 || unlink(path) != 0) return -1;
    remove_index_entry(rec_dir, id, n);
    store_session_t s;
    if (load_session(rec_dir, id, NULL, 0, &s) == 0) {
        size_t left = s.nparts;
        free(s.parts);
        if (left == 0) remove_session_dir(rec_dir, id);
    }
    return 0;
}

int store_delete_session(const char *rec_dir, const char *id) {
    if (!store_valid_id(id)) return -1;
    store_session_t s;
    if (load_session(rec_dir, id, NULL, 0, &s) != 0) return -1;
    for (size_t i = 0; i < s.nparts; i++) {
        char path[EXTENT_PATH_MAX];
        if (store_part_path(path, sizeof path, rec_dir, id, s.parts[i].n) == 0) unlink(path);
    }
    free(s.parts);
    return remove_session_dir(rec_dir, id);
}
