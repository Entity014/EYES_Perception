#include "test.h"
#include "api.h"
#include "fixture.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static char rec_dir[64];
static int64_t fake_wall = 0;                 /* "1970": clock not set */
static int64_t set_calls_value = -1;
static int64_t wall(void) { return fake_wall; }
static int set_wall(int64_t t) { set_calls_value = t; fake_wall = t; return 0; }
static uint64_t free_fn(const char *d) { (void)d; return 1ull << 40; }

static cfg_t cfg;
static recorder_t rec;
static api_t api;
static http_server_t srv;

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)ctx; (void)s;
    if (!api_request(&api, c, r, 0)) http_respond(c, 404, "text/plain", "nope\n", 5);
}

static void pump(int rounds) {
    for (int i = 0; i < rounds; i++) {
        struct pollfd pfd[HTTP_MAX_CONNS + 1];
        size_t n = http_server_pollfds(&srv, pfd, HTTP_MAX_CONNS + 1);
        if (poll(pfd, n, 2) > 0) http_server_handle(&srv, pfd, n, 0);
    }
}

typedef struct { int status; char head[2048]; uint8_t *body; size_t body_len; } resp_t;

/* One request on a fresh connection (Connection: close), full response read. */
static resp_t req(const char *method, const char *path, const char *extra, const char *body) {
    resp_t out = { 0 };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)http_server_port(&srv)) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(fd, (struct sockaddr *)&a, sizeof a);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    char r[1024];
    int n = snprintf(r, sizeof r, "%s %s HTTP/1.1\r\nConnection: close\r\n%sContent-Length: %zu\r\n\r\n%s", method, path,
                     extra ? extra : "", body ? strlen(body) : 0, body ? body : "");
    send(fd, r, (size_t)n, 0);
    size_t cap = 8 << 20, got = 0;
    uint8_t *buf = malloc(cap);
    for (int i = 0; i < 100000; i++) {
        pump(1);
        ssize_t k = recv(fd, buf + got, cap - got, 0);
        if (k > 0) got += (size_t)k;
        else if (k == 0) break;
    }
    close(fd);
    uint8_t *sep = memmem(buf, got, "\r\n\r\n", 4);
    if (!sep) { free(buf); return out; }
    size_t hl = (size_t)(sep - buf);
    memcpy(out.head, buf, hl < sizeof out.head - 1 ? hl : sizeof out.head - 1);
    out.status = atoi(out.head + 9);
    out.body_len = got - hl - 4;
    out.body = malloc(out.body_len + 1);
    memcpy(out.body, sep + 4, out.body_len);
    out.body[out.body_len] = 0;
    free(buf);
    return out;
}

static void feed(size_t from, size_t to) {
    for (size_t i = from; i < to; i++) {
        au_t au = { fx_samples[i].data, fx_samples[i].len, (uint32_t)i * 3000, fx_samples[i].key };
        rec_on_au(&rec, &au, &fx_params, 0);
    }
}

static int has(const resp_t *r, const char *s) { return r->body && strstr((const char *)r->body, s) != NULL; }

static void status_and_start_guards(void) {
    resp_t r = req("GET", "/api/status", NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"recording\":false"));
    CHECK(has(&r, "\"clock_set\":false"));
    CHECK(has(&r, "\"segment_sec\":1"));
    free(r.body);
    r = req("POST", "/api/record/start", NULL, NULL);    /* no camera stream yet */
    CHECK_EQ(r.status, 409);
    CHECK(has(&r, "no_stream"));
    free(r.body);
    r = req("GET", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 405);
    free(r.body);
    r = req("GET", "/api/nothing", NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
}

static void sets_clock_from_browser(void) {
    resp_t r = req("POST", "/api/time", NULL, "{\"epoch_ms\":1794238212000}");
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"changed\":true"));
    CHECK_EQ(set_calls_value, 1794238212000LL);
    free(r.body);
    set_calls_value = -1;
    r = req("POST", "/api/time", NULL, "{\"epoch_ms\": 1794238213000}");   /* 1 s off: leave it */
    CHECK(has(&r, "\"changed\":false"));
    CHECK_EQ(set_calls_value, -1);
    free(r.body);
    r = req("POST", "/api/time", NULL, "{\"epoch_ms\":5}");
    CHECK_EQ(r.status, 400);
    free(r.body);
    r = req("POST", "/api/time", NULL, "garbage");
    CHECK_EQ(r.status, 400);
    free(r.body);
    int64_t t;
    CHECK_EQ(api_parse_epoch_ms("{\"epoch_ms\":42}", 15, &t), 0);
    CHECK_EQ(t, 42);
}

static char id[STORE_ID_LEN];

static void records_lists_and_serves(void) {
    api.rtsp_connected = 1;
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"armed\":true"));
    free(r.body);
    feed(0, 120);                                        /* 1 s parts: 0-29, 30-59, 60-89, 90-... */
    snprintf(id, sizeof id, "%s", rec.id);
    CHECK_STR(id, "00001_20261109-153012");              /* named from the clock set above */
    r = req("GET", "/api/status", NULL, NULL);
    CHECK(has(&r, "\"recording\":true"));
    CHECK(has(&r, "\"part\":4"));
    free(r.body);
    writer_wait_idle(&rec.writer);
    r = req("GET", "/api/sessions", NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"id\":\"00001_20261109-153012\""));
    CHECK(has(&r, "\"start_ms\":1794238212000"));
    CHECK(has(&r, "{\"n\":4,"));
    CHECK(has(&r, "\"recording\":true}]"));              /* last part is the live one */
    free(r.body);

    char path[128];
    snprintf(path, sizeof path, "/files/%s.mp4", id);
    r = req("GET", path, NULL, NULL);
    CHECK_EQ(r.status, 409);                             /* whole session while recording */
    free(r.body);
    snprintf(path, sizeof path, "/files/%s/004.mp4", id);
    r = req("GET", path, NULL, NULL);
    CHECK_EQ(r.status, 409);                             /* the live part */
    free(r.body);
    snprintf(path, sizeof path, "/files/%s/001.mp4", id);
    r = req("GET", path, NULL, NULL);                    /* a finished part of the live session is fine */
    CHECK_EQ(r.status, 200);
    CHECK(strstr(r.head, "Accept-Ranges: bytes") != NULL);
    CHECK(strstr(r.head, "Content-Disposition: inline; filename=\"00001_20261109-153012_001.mp4\"") != NULL);
    CHECK(r.body_len > 1000 && !memcmp(r.body + 4, "ftyp", 4));
    free(r.body);
    r = req("GET", path, "Range: bytes=4-7\r\n", NULL);
    CHECK_EQ(r.status, 206);
    CHECK_EQ(r.body_len, 4);
    CHECK(!memcmp(r.body, "ftyp", 4));
    free(r.body);
    r = req("GET", path, "Range: bytes=99999999-\r\n", NULL);
    CHECK_EQ(r.status, 416);
    free(r.body);

    r = req("POST", "/api/record/stop", NULL, NULL);
    CHECK(has(&r, "\"recording\":false"));
    CHECK(has(&r, "\"stop_reason\":\"user\""));
    free(r.body);
    writer_wait_idle(&rec.writer);
    snprintf(path, sizeof path, "/files/%s.mp4?dl=1", id);
    r = req("GET", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(strstr(r.head, "attachment; filename=\"00001_20261109-153012.mp4\"") != NULL);
    char out[128];
    snprintf(out, sizeof out, "%s/download.mp4", rec_dir);
    FILE *f = fopen(out, "wb"); fwrite(r.body, 1, r.body_len, f); fclose(f);
    uint64_t il, ticks;
    CHECK_EQ(fmp4_probe_file(out, &il, &ticks, NULL), 0);
    CHECK_EQ(ticks, 120 * 3000);                         /* all four parts, joined */
    unlink(out);
    free(r.body);
    snprintf(path, sizeof path, "/files/%s.mp4", id);
    r = req("GET", path, "Range: bytes=-100\r\n", NULL); /* tail of the joined stream */
    CHECK_EQ(r.status, 206);
    CHECK_EQ(r.body_len, 100);
    free(r.body);
}

static void deletes_parts_and_sessions(void) {
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s/002", id);
    resp_t r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    r = req("GET", "/api/sessions", NULL, NULL);
    CHECK(!has(&r, "{\"n\":2,"));
    CHECK(has(&r, "{\"n\":3,"));
    free(r.body);
    snprintf(path, sizeof path, "/api/sessions/%s", id);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
    r = req("DELETE", "/api/sessions/../etc", NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
    r = req("GET", "/files/../../etc/passwd", NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
    r = req("GET", "/api/sessions", NULL, NULL);
    CHECK_STR((const char *)r.body, "[]");
    free(r.body);
    CHECK_EQ(rec.used, 0);
}

/* I1: a quota stop must not stick once space has been freed. */
static void quota_stop_clears_after_delete(void) {
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    feed(0, 60);
    CHECK_EQ(rec.state, REC_RECORDING);
    char sid[STORE_ID_LEN];
    snprintf(sid, sizeof sid, "%s", rec.id);
    uint64_t max_used = rec.max_used;
    rec.max_used = 1;                                    /* the card quota is reached mid-session */
    feed(60, 120);
    CHECK_EQ(rec.state, REC_IDLE);
    r = req("GET", "/api/status", NULL, NULL);
    CHECK(has(&r, "\"stop_reason\":\"quota\""));
    free(r.body);
    rec.max_used = max_used;
    writer_wait_idle(&rec.writer);
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s", sid);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    r = req("GET", "/api/status", NULL, NULL);
    CHECK(has(&r, "\"stop_reason\":\"\""));          /* space freed: no "Stopped: quota" any more */
    free(r.body);
}

/* M1: deleting a session whose CLOSE is still queued is refused until the writer is done. */
static void delete_waits_for_the_writer(void) {
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    feed(0, 60);
    CHECK_EQ(rec.state, REC_RECORDING);
    char sid[STORE_ID_LEN];
    snprintf(sid, sizeof sid, "%s", rec.id);
    writer_hold(&rec.writer, 1);                         /* a slow card */
    rec_stop(&rec, 0);                                   /* CLOSE queued behind the hold */
    CHECK(!writer_idle(&rec.writer));
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s", sid);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 409);
    CHECK(has(&r, "\"error\":\"busy\""));
    free(r.body);
    writer_hold(&rec.writer, 0);
    writer_wait_idle(&rec.writer);
    CHECK(writer_idle(&rec.writer));
    CHECK_EQ(writer_error(&rec.writer), 0);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    r = req("GET", "/api/sessions", NULL, NULL);
    CHECK_STR((const char *)r.body, "[]");
    free(r.body);
}

static long ms_since(const struct timespec *t0) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (long)(t1.tv_sec - t0->tv_sec) * 1000L + (t1.tv_nsec - t0->tv_nsec) / 1000000L;
}

/* A healthy card: Stop waits for the writer and repairs at once; nothing is left pending. */
static void stop_repairs_at_once(void) {
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    feed(0, 60);
    CHECK_EQ(rec.state, REC_RECORDING);
    char sid[STORE_ID_LEN];
    snprintf(sid, sizeof sid, "%s", rec.id);
    r = req("POST", "/api/record/stop", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    CHECK_EQ(api.repair_pending, 0);
    CHECK(writer_idle(&rec.writer));
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s", sid);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
}

/* A stalled card: Stop answers after at most API_STOP_WAIT_MS and the index repair runs later,
 * from api_tick, once the writer is idle. */
static void stop_is_bounded_on_a_stalled_card(void) {
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    feed(0, 60);
    CHECK_EQ(rec.state, REC_RECORDING);
    char sid[STORE_ID_LEN];
    snprintf(sid, sizeof sid, "%s", rec.id);
    writer_hold(&rec.writer, 1);                          /* the card stops answering */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    r = req("POST", "/api/record/stop", NULL, NULL);
    long ms = ms_since(&t0);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"recording\":false"));
    free(r.body);
    CHECK(ms >= API_STOP_WAIT_MS - 50);
    CHECK(ms < API_STOP_WAIT_MS + 1000);
    CHECK_EQ(api.repair_pending, 1);
    api_tick(&api);                                      /* writer still held: nothing to do yet */
    CHECK_EQ(api.repair_pending, 1);
    writer_hold(&rec.writer, 0);
    writer_wait_idle(&rec.writer);
    api_tick(&api);
    CHECK_EQ(api.repair_pending, 0);
    CHECK_EQ(store_repair_index(rec_dir, NULL), 0);      /* every closed part has its index line */
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s", sid);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
}

/* Stop on a stalled card, then Start again before the repair ran: the state is ARMED, rec->id is still
 * the stopped session and api_tick must clear the flag without crashing. */
static void tick_while_armed(void) {
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    feed(0, 60);
    char sid[STORE_ID_LEN];
    snprintf(sid, sizeof sid, "%s", rec.id);
    writer_hold(&rec.writer, 1);
    r = req("POST", "/api/record/stop", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    CHECK_EQ(api.repair_pending, 1);
    r = req("POST", "/api/record/start", NULL, NULL);    /* ARMED, nothing fed yet */
    CHECK_EQ(r.status, 200);
    free(r.body);
    writer_hold(&rec.writer, 0);
    writer_wait_idle(&rec.writer);
    api_tick(&api);
    CHECK_EQ(api.repair_pending, 0);
    r = req("POST", "/api/record/stop", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s", sid);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
}

static void setup(void) {
    fx_load();
    snprintf(rec_dir, sizeof rec_dir, "/tmp/camd-api-XXXXXX");
    if (!mkdtemp(rec_dir)) exit(1);
    cfg_defaults(&cfg);
    snprintf(cfg.rec_dir, sizeof cfg.rec_dir, "%s", rec_dir);
    cfg.segment_sec = 1;
    rec_init(&rec, rec_dir, 1, 0, 1000, free_fn, REC_QUEUE_MAX);
    api = (api_t){ .cfg = &cfg, .rec = &rec, .wall_ms = wall, .set_wall_ms = set_wall };
    http_server_init(&srv, "127.0.0.1", 0, on_request, NULL, NULL, NULL);
}

static void teardown(void) {
    http_server_free(&srv);
    rec_free(&rec);
    rmdir(rec_dir);
    fx_free();
}

TEST_MAIN(setup(); RUN(status_and_start_guards); RUN(sets_clock_from_browser); RUN(records_lists_and_serves);
          RUN(deletes_parts_and_sessions); RUN(quota_stop_clears_after_delete); RUN(delete_waits_for_the_writer);
          RUN(stop_repairs_at_once); RUN(stop_is_bounded_on_a_stalled_card);
          RUN(tick_while_armed);
          teardown())
