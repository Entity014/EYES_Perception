#include "api.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "storage.h"

/* ---------- small JSON builder ---------- */

typedef struct {
    char *p;
    size_t len, cap;
    int oom;
} jb_t;

static void jb(jb_t *b, const char *fmt, ...) {
    if (b->oom) return;
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? b->cap - b->len : 0, fmt, ap);
        va_end(ap);
        if (n < 0) { b->oom = 1; return; }
        if (b->p && b->len + (size_t)n < b->cap) { b->len += (size_t)n; return; }
        size_t cap = b->cap ? b->cap * 2 : 1024;
        while (cap < b->len + (size_t)n + 1) cap *= 2;
        char *np = realloc(b->p, cap);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = cap;
    }
}

static void send_json(http_conn_t *c, int status, jb_t *b) {
    if (b->oom) http_respond(c, 500, "application/json", "{\"error\":\"oom\"}", 15);
    else http_respond(c, status, "application/json", b->p, b->len);
    free(b->p);
}

static void send_error(http_conn_t *c, int status, const char *code) {
    jb_t b = { 0 };
    jb(&b, "{\"error\":\"%s\"}", code);
    send_json(c, status, &b);
}

/* ---------- status ---------- */

static int clock_set(api_t *a) { return a->wall_ms() >= API_CLOCK_VALID_MS; }

static void status_json(api_t *a, jb_t *b, uint64_t now_ms) {
    recorder_t *r = a->rec;
    uint64_t free_bytes = r->free_bytes(r->rec_dir);
    (void)now_ms;
    jb(b, "{\"rtsp_connected\":%s,\"fps\":%.1f,\"bitrate_kbps\":%.0f,\"live_clients\":%d,\"lost_packets\":%llu,",
       a->rtsp_connected ? "true" : "false", a->fps, a->kbps, a->live_clients, (unsigned long long)a->lost_packets);
    jb(b, "\"recording\":%s,\"armed\":%s,\"session\":\"%s\",\"part\":%d,\"rec_ms\":%u,\"part_ms\":%u,"
          "\"stop_reason\":\"%s\",\"gaps\":%llu,",
       r->state == REC_RECORDING ? "true" : "false", r->state == REC_ARMED ? "true" : "false",
       r->state == REC_RECORDING ? r->id : "", r->state == REC_RECORDING ? r->part : 0,
       rec_session_ms(r), rec_part_ms(r), rec_stop_reason_name(r->stop_reason), (unsigned long long)r->gaps);
    jb(b, "\"free_bytes\":%llu,\"used_bytes\":%llu,\"cap_bytes\":%llu,\"min_free_bytes\":%llu,"
          "\"segment_sec\":%d,\"clock_set\":%s}",
       (unsigned long long)free_bytes, (unsigned long long)r->used, (unsigned long long)r->max_used,
       (unsigned long long)r->min_free, a->cfg->segment_sec, clock_set(a) ? "true" : "false");
}

static void h_status(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)rest;
    jb_t b = { 0 };
    status_json(a, &b, now);
    send_json(c, 200, &b);
}

/* ---------- recording ---------- */

static void h_start(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)rest;
    if (!a->rtsp_connected && a->rec->state == REC_IDLE) { send_error(c, 409, "no_stream"); return; }
    int64_t wall = a->wall_ms();
    if (rec_start(a->rec, wall >= API_CLOCK_VALID_MS ? wall : -1, now) != 0) {
        send_error(c, 409, rec_stop_reason_name(a->rec->stop_reason));
        return;
    }
    h_status(a, c, r, rest, now);
}

static void h_stop(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    int was_recording = a->rec->state == REC_RECORDING;
    rec_stop(a->rec, now);
    if (was_recording) {
        /* Wait a little so a healthy card finishes the CLOSE and nothing is left unindexed. A stalled
         * card must not freeze live view and the API: then the repair waits for api_tick. */
        if (writer_wait_idle_ms(&a->rec->writer, API_STOP_WAIT_MS) == 0) store_repair_index(a->rec->rec_dir, NULL);
        else a->repair_pending = 1;
    }
    h_status(a, c, r, rest, now);
}

void api_tick(api_t *a) {
    if (!a->repair_pending || !writer_idle(&a->rec->writer)) return;
    a->repair_pending = 0;
    /* A new recording may have started meanwhile: never touch the session being written. While ARMED
     * rec->id is still the stopped session and nothing is queued yet, so it is repaired. */
    store_repair_index(a->rec->rec_dir, a->rec->state == REC_RECORDING ? a->rec->id : NULL);
}

int api_parse_epoch_ms(const char *body, size_t len, int64_t *out) {
    char buf[256];
    if (len >= sizeof buf) return -1;
    memcpy(buf, body, len);
    buf[len] = '\0';
    const char *k = strstr(buf, "\"epoch_ms\"");
    if (!k) return -1;
    k += 10;
    while (*k == ' ' || *k == ':') k++;
    char *end;
    long long v = strtoll(k, &end, 10);
    if (end == k) return -1;
    *out = v;
    return 0;
}

static void h_time(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)rest; (void)now;
    int64_t t;
    if (api_parse_epoch_ms((const char *)r->body, r->content_length, &t) != 0 || t < API_CLOCK_VALID_MS) {
        send_error(c, 400, "bad_time");
        return;
    }
    int64_t diff = t - a->wall_ms();
    int changed = 0;
    if (diff >= 2000 || diff <= -2000) {
        if (a->set_wall_ms(t) != 0) { send_error(c, 500, "set_time_failed"); return; }
        changed = 1;
    }
    jb_t b = { 0 };
    jb(&b, "{\"ok\":true,\"changed\":%s}", changed ? "true" : "false");
    send_json(c, 200, &b);
}

/* ---------- recordings ---------- */

static store_active_t active_of(const recorder_t *r) {
    store_active_t act = { NULL, 0, 0 };
    if (r->state == REC_RECORDING) { act.id = r->id; act.part = r->part; act.duration_ms = rec_part_ms(r); }
    return act;
}

static void h_sessions(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)rest; (void)now;
    store_active_t act = active_of(a->rec);
    store_session_t *s;
    size_t n;
    if (store_list(a->rec->rec_dir, &act, &s, &n) != 0) { send_error(c, 500, "storage"); return; }
    jb_t b = { 0 };
    jb(&b, "[");
    for (size_t i = 0; i < n; i++) {
        jb(&b, "%s{\"id\":\"%s\",\"start_ms\":%lld,\"duration_ms\":%u,\"bytes\":%llu,\"recording\":%s,\"parts\":[",
           i ? "," : "", s[i].id, (long long)s[i].start_ms, s[i].duration_ms, (unsigned long long)s[i].bytes,
           s[i].recording ? "true" : "false");
        for (size_t k = 0; k < s[i].nparts; k++)
            jb(&b, "%s{\"n\":%d,\"duration_ms\":%u,\"bytes\":%llu,\"recording\":%s}", k ? "," : "", s[i].parts[k].n,
               s[i].parts[k].duration_ms, (unsigned long long)s[i].parts[k].bytes,
               s[i].parts[k].recording ? "true" : "false");
        jb(&b, "]}");
    }
    jb(&b, "]");
    store_list_free(s, n);
    send_json(c, 200, &b);
}

/* rest = "<id>" or "<id>/<NNN>" (with or without ".mp4" as given by want_ext). Returns 0 and fills id/part
 * (part 0 = whole session), or -1. */
static int parse_target(const char *rest, int want_ext, char id[STORE_ID_LEN], int *part) {
    char buf[64];
    size_t len = strlen(rest);
    if (len >= sizeof buf) return -1;
    memcpy(buf, rest, len + 1);
    if (want_ext) {
        if (len < 5 || strcmp(buf + len - 4, ".mp4") != 0) return -1;
        buf[len - 4] = '\0';
    }
    char *slash = strchr(buf, '/');
    *part = 0;
    if (slash) {
        *slash = '\0';
        if ((*part = store_parse_part(slash + 1)) < 1) return -1;
    }
    if (!store_valid_id(buf)) return -1;
    memcpy(id, buf, strlen(buf) + 1);
    return 0;
}

static void h_files(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)now;
    char id[STORE_ID_LEN];
    int part;
    if (parse_target(rest, 1, id, &part) != 0) { send_error(c, 404, "not_found"); return; }
    const recorder_t *rec = a->rec;
    int active = rec->state == REC_RECORDING && !strcmp(rec->id, id);
    if (active && (part == 0 || part == rec->part)) { send_error(c, 409, "recording"); return; }

    extent_t *ext = NULL, one;
    size_t n = 0;
    uint64_t total = 0;
    if (part == 0) {
        if (store_concat(rec->rec_dir, id, &ext, &n, &total) != 0) { send_error(c, 404, "not_found"); return; }
    } else {
        struct stat st;
        if (store_part_path(one.path, sizeof one.path, rec->rec_dir, id, part) != 0 || stat(one.path, &st) != 0) {
            send_error(c, 404, "not_found");
            return;
        }
        one.off = 0;
        one.len = (uint64_t)st.st_size;
        ext = &one;
        n = 1;
        total = one.len;
    }

    char name[48];
    if (part) snprintf(name, sizeof name, "%s_%03d.mp4", id, part);
    else snprintf(name, sizeof name, "%s.mp4", id);
    const char *disp = strstr(r->query, "dl=1") ? "attachment" : "inline";
    char head[384];
    uint64_t start, end;
    int rr = r->range[0] ? http_parse_range(r->range, total, &start, &end) : 0;
    if (rr < 0) {
        snprintf(head, sizeof head, "Content-Range: bytes */%llu\r\n", (unsigned long long)total);
        http_respond_ex(c, 416, "text/plain", head, "", 0);
    } else if (rr == 1) {
        extent_t *slice = malloc(n * sizeof *slice);
        size_t sn = slice ? extent_slice(ext, n, start, end, slice) : 0;
        snprintf(head, sizeof head,
                 "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
                 "Content-Disposition: %s; filename=\"%s\"\r\nCache-Control: no-cache\r\n",
                 (unsigned long long)start, (unsigned long long)end, (unsigned long long)total, disp, name);
        if (slice) http_respond_extents(c, 206, "video/mp4", head, slice, sn, end - start + 1);
        else send_error(c, 500, "oom");
        free(slice);
    } else {
        snprintf(head, sizeof head, "Accept-Ranges: bytes\r\nContent-Disposition: %s; filename=\"%s\"\r\n"
                 "Cache-Control: no-cache\r\n", disp, name);
        http_respond_extents(c, 200, "video/mp4", head, ext, n, total);
    }
    if (ext != &one) free(ext);
}

static void refresh_used(recorder_t *r) {
    uint64_t used;
    if (store_used_bytes(r->rec_dir, &used) == 0) rec_set_used(r, used);
}

static void h_delete(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)now;
    char id[STORE_ID_LEN];
    int part;
    if (parse_target(rest, 0, id, &part) != 0) { send_error(c, 404, "not_found"); return; }
    recorder_t *rec = a->rec;
    if (rec->state == REC_RECORDING && !strcmp(rec->id, id)) { send_error(c, 409, "recording"); return; }
    /* Not recording: anything the writer still holds belongs to the session that just stopped (its
     * last fragments and CLOSE). While recording, the writer works on the live session only, which
     * is refused above, so deleting older sessions stays possible. */
    if (rec->state != REC_RECORDING && (writer_queued(&rec->writer) > 0 || !writer_idle(&rec->writer))) {
        send_error(c, 409, "busy");
        return;
    }
    int rc = part ? store_delete_part(rec->rec_dir, id, part) : store_delete_session(rec->rec_dir, id);
    if (rc != 0) { send_error(c, 404, "not_found"); return; }
    refresh_used(rec);
    if (rec->state == REC_IDLE && (rec->stop_reason == REC_STOP_DISK_FULL || rec->stop_reason == REC_STOP_QUOTA))
        rec->stop_reason = REC_STOP_NONE;               /* space was freed: the stop no longer applies */
    http_respond(c, 200, "application/json", "{\"ok\":true}", 11);
}

/* ---------- routing ---------- */

typedef void (*handler_fn)(api_t *, http_conn_t *, const http_req_t *, const char *rest, uint64_t now);

static const struct {
    const char *method;
    const char *path;
    int prefix;                 /* path is a prefix; the remainder is passed as `rest` */
    handler_fn fn;
} routes[] = {
    { "GET", "/api/status", 0, h_status },
    { "POST", "/api/record/start", 0, h_start },
    { "POST", "/api/record/stop", 0, h_stop },
    { "POST", "/api/time", 0, h_time },
    { "GET", "/api/sessions", 0, h_sessions },
    { "DELETE", "/api/sessions/", 1, h_delete },
    { "GET", "/files/", 1, h_files },
};

int api_request(api_t *a, http_conn_t *c, const http_req_t *r, uint64_t now_ms) {
    int path_known = 0;
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        size_t pl = strlen(routes[i].path);
        int match = routes[i].prefix ? strncmp(r->path, routes[i].path, pl) == 0 && r->path[pl]
                                     : strcmp(r->path, routes[i].path) == 0;
        if (!match) continue;
        path_known = 1;
        if (strcmp(r->method, routes[i].method) != 0) continue;
        routes[i].fn(a, c, r, routes[i].prefix ? r->path + pl : "", now_ms);
        return 1;
    }
    if (path_known) { send_error(c, 405, "method_not_allowed"); return 1; }
    return 0;
}
