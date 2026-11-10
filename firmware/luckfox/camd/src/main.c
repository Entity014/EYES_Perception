/* camd: pulls H.264 from rkipc over RTSP; serves the web UI, live view, recording and files.
 *
 * usage: camd [-c /userdata/camd.conf] [key=value ...]
 * Command-line key=value pairs override the config file (see config.h). */
#include <errno.h>
#include <malloc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "api.h"
#include "config.h"
#include "http.h"
#include "live_hub.h"
#include "recorder.h"
#include "rtp_h264.h"
#include "rtsp_client.h"
#include "web_assets.h"
#include "ws.h"

/* http.h states the WS output cap as a number; it must hold the hub's worst case. */
_Static_assert(HTTP_WS_OBUF_MAX >= HUB_BACKLOG_MAX + RTP_H264_AU_MAX + 4096, "HTTP_WS_OBUF_MAX too small for the hub");

typedef struct {
    cfg_t cfg;
    rtsp_client_t rtsp;
    rtp_h264_t rtp;
    live_hub_t hub;
    http_server_t http;
    recorder_t rec;
    api_t api;
    uint32_t rtsp_gen;
    uint64_t now;                      /* monotonic ms of the current loop iteration */
    /* stream statistics over the last second */
    uint64_t win_start_ms, last_log_ms;
    uint32_t win_frames;
    uint64_t win_bytes;
    double fps, kbps;
} app_t;

static app_t app;   /* static: rtsp_client_t holds a 128 KiB buffer */
static volatile sig_atomic_t stop_requested;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static int64_t wall_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int set_wall_ms(int64_t epoch_ms) {
    struct timespec ts = { .tv_sec = (time_t)(epoch_ms / 1000), .tv_nsec = (long)(epoch_ms % 1000) * 1000000L };
    return clock_settime(CLOCK_REALTIME, &ts);
}

/* ---- media path ---- */

static void on_au(void *ctx, const au_t *au) {
    app_t *a = ctx;
    a->win_frames++;
    a->win_bytes += au->len;
    hub_on_au(&a->hub, au, &a->rtp.params);
    rec_on_au(&a->rec, au, &a->rtp.params, a->now);
}

static void on_rtp(void *ctx, const uint8_t *pkt, size_t len) {
    app_t *a = ctx;
    if (a->rtsp.generation != a->rtsp_gen) {           /* new RTSP session */
        a->rtsp_gen = a->rtsp.generation;
        rtp_h264_restart(&a->rtp);
        hub_reset_stream(&a->hub);
    }
    rtp_h264_push(&a->rtp, pkt, len);
}

static void on_param(void *ctx, const uint8_t *nal, size_t len) {
    rtp_h264_set_param(&((app_t *)ctx)->rtp, nal, len);
}

static int hub_send(void *conn, int binary, const void *data, size_t len) {
    return http_ws_send(conn, binary ? WS_BINARY : WS_TEXT, data, len);
}
static size_t hub_backlog(void *conn) { return http_conn_backlog(conn); }

/* ---- HTTP ---- */

static void serve_index(app_t *a, http_conn_t *c) {
    if (!a->cfg.web_dir[0]) {
        http_respond(c, 200, "text/html; charset=utf-8", web_index_html, web_index_html_len);
        return;
    }
    char path[300];
    snprintf(path, sizeof path, "%s/index.html", a->cfg.web_dir);
    FILE *f = fopen(path, "rb");
    if (!f) { http_respond(c, 404, "text/plain", "index.html not found\n", 21); return; }
    static char buf[256 * 1024];
    size_t n = fread(buf, 1, sizeof buf, f);
    fclose(f);
    http_respond(c, 200, "text/html; charset=utf-8", buf, n);
}

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)s;
    app_t *a = ctx;
    int get = strcmp(r->method, "GET") == 0;
    if (get && strcmp(r->path, "/") == 0) {
        serve_index(a, c);
    } else if (get && strcmp(r->path, "/live") == 0) {
        if (hub_count(&a->hub) >= HUB_MAX_CLIENTS) { http_respond(c, 503, "text/plain", "too many viewers\n", 17); return; }
        if (http_ws_accept(c, r) != 0) { http_respond(c, 400, "text/plain", "websocket only\n", 15); return; }
        if (hub_add(&a->hub, c) != 0) c->closing = 1;   /* no hub slot: don't keep an idle WS */
    } else {
        a->api.rtsp_connected = a->rtsp.state == RTSP_PLAYING;
        a->api.fps = a->fps;
        a->api.kbps = a->kbps;
        a->api.live_clients = hub_count(&a->hub);
        a->api.lost_packets = a->rtp.lost_packets;
        if (!api_request(&a->api, c, r, a->now)) http_respond(c, 404, "text/plain", "not found\n", 10);
    }
}

static void on_close(void *ctx, http_conn_t *c) { hub_remove(&((app_t *)ctx)->hub, c); }

/* ---- main ---- */

static void update_stats(app_t *a, uint64_t now) {
    if (now - a->win_start_ms < 1000) return;
    double secs = (double)(now - a->win_start_ms) / 1000.0;
    a->fps = a->win_frames / secs;
    a->kbps = (double)a->win_bytes * 8.0 / 1000.0 / secs;
    a->win_frames = 0;
    a->win_bytes = 0;
    a->win_start_ms = now;
    if (now - a->last_log_ms >= 10000) {
        a->last_log_ms = now;
        fprintf(stderr, "camd: rtsp=%s fps=%.1f kbps=%.0f viewers=%d lost=%llu dropped=%llu rec=%s gaps=%llu\n",
                a->rtsp.state == RTSP_PLAYING ? "playing" : "down", a->fps, a->kbps, hub_count(&a->hub),
                (unsigned long long)a->rtp.lost_packets, (unsigned long long)a->rtp.dropped_aus,
                a->rec.state == REC_RECORDING ? a->rec.id : "-", (unsigned long long)a->rec.gaps);
    }
}

int main(int argc, char **argv) {
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__)
    /* GOP buffers (up to 1 MiB) and other big blocks come from mmap and go back to the kernel on
     * free; the writer thread shares the main arena. Keeps RSS near the working set (spec A7). */
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);
    mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#endif
    app_t *a = &app;
    cfg_defaults(&a->cfg);
    const char *conf = "/userdata/camd.conf";
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-c") && i + 1 < argc) conf = argv[++i];
    int bad = cfg_load(&a->cfg, conf);
    if (bad) { fprintf(stderr, "camd: %s line %d: bad setting\n", conf, bad); return 2; }
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-c")) { i++; continue; }
        if (cfg_set(&a->cfg, argv[i]) != 0) { fprintf(stderr, "camd: bad argument '%s'\n", argv[i]); return 2; }
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { .sa_handler = on_signal };
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (rtp_h264_init(&a->rtp, on_au, a) != 0 || hub_init(&a->hub, (hub_io_t){ hub_send, hub_backlog }) != 0) {
        fprintf(stderr, "camd: out of memory\n");
        return 1;
    }
    if (mkdir(a->cfg.rec_dir, 0755) != 0 && errno != EEXIST)
        fprintf(stderr, "camd: cannot create %s: %s (recording will fail)\n", a->cfg.rec_dir, strerror(errno));
    if (rec_init(&a->rec, a->cfg.rec_dir, a->cfg.segment_sec, a->cfg.min_free_mb, a->cfg.max_used_mb, NULL,
                 REC_QUEUE_MAX) != 0) {
        fprintf(stderr, "camd: cannot start the recorder\n");
        return 1;
    }
    int repaired = store_repair_index(a->cfg.rec_dir, NULL);   /* crash-cut parts: probe once, not per listing */
    if (repaired > 0) fprintf(stderr, "camd: indexed %d part(s) closed by a power cut\n", repaired);
    a->api = (api_t){ .cfg = &a->cfg, .rec = &a->rec, .wall_ms = wall_ms, .set_wall_ms = set_wall_ms };
    if (rtsp_client_init(&a->rtsp, a->cfg.rtsp_url, on_rtp, on_param, a) != 0) {
        fprintf(stderr, "camd: bad rtsp_url '%s' (numeric IPv4 only)\n", a->cfg.rtsp_url);
        return 2;
    }
    if (http_server_init(&a->http, "0.0.0.0", a->cfg.http_port, on_request, NULL, on_close, a) != 0) {
        fprintf(stderr, "camd: cannot listen on port %d: %s\n", a->cfg.http_port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "camd: http on :%d, camera %s, recordings in %s\n", a->cfg.http_port, a->cfg.rtsp_url,
            a->cfg.rec_dir);

    a->win_start_ms = a->last_log_ms = now_ms();
    while (!stop_requested) {
        uint64_t now = a->now = now_ms();
        rtsp_client_tick(&a->rtsp, now);
        struct pollfd pfd[HTTP_MAX_CONNS + 2];
        size_t n = 0;
        int have_rtsp = rtsp_client_pollfd(&a->rtsp, &pfd[0]);
        if (have_rtsp) n = 1;
        size_t hn = http_server_pollfds(&a->http, pfd + n, HTTP_MAX_CONNS + 1);
        int r = poll(pfd, n + hn, 50);
        if (r < 0 && errno != EINTR) { perror("camd: poll"); break; }
        now = a->now = now_ms();
        if (r > 0) {
            if (have_rtsp && pfd[0].revents) rtsp_client_handle(&a->rtsp, pfd[0].revents, now);
            http_server_handle(&a->http, pfd + n, hn, now);
        }
        http_server_tick(&a->http, now);
        rec_tick(&a->rec, now);
        api_tick(&a->api);
        update_stats(a, now);
    }

    fprintf(stderr, "camd: stopping\n");
    rec_free(&a->rec);                                  /* closes the current part cleanly */
    http_server_free(&a->http);
    rtsp_client_close(&a->rtsp, now_ms());
    hub_free(&a->hub);
    rtp_h264_free(&a->rtp);
    return 0;
}
