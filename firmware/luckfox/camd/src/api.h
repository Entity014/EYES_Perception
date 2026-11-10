/* HTTP API (spec §6) except "/" and "/live", which main.c serves:
 *   GET    /api/status                      camera + recording + storage state
 *   POST   /api/record/start | /stop        409 {"error":"no_stream"|"disk_full"|"quota"} when it cannot start
 *   POST   /api/time  {"epoch_ms":N}        sets the clock if it is off by >= 2 s
 *   GET    /api/sessions                    recordings, newest first
 *   GET    /files/<id>.mp4[?dl=1]           whole session joined (409 while recording)
 *   GET    /files/<id>/<NNN>.mp4[?dl=1]     one part (409 for the part being recorded)
 *   DELETE /api/sessions/<id>[/<NNN>]       409 while recording that session */
#pragma once
#include <stdint.h>

#include "config.h"
#include "http.h"
#include "recorder.h"

typedef struct {
    const cfg_t *cfg;
    recorder_t *rec;
    /* filled in by main before each request */
    int rtsp_connected;
    double fps, kbps;
    int live_clients;
    uint64_t lost_packets;
    int repair_pending;          /* a Stop timed out waiting for the writer: api_tick repairs later */
    /* clocks, injectable for tests */
    int64_t (*wall_ms)(void);               /* CLOCK_REALTIME in ms */
    int (*set_wall_ms)(int64_t epoch_ms);   /* 0 or -1 */
} api_t;

#define API_CLOCK_VALID_MS 1704067200000LL /* 2024-01-01T00:00:00Z: earlier means "not set" */
#define API_STOP_WAIT_MS 1500  /* longest a Stop request waits for the card */

/* Handle a request. Returns 1 if the path belongs to the API (a response was sent), 0 if not. */
int api_request(api_t *a, http_conn_t *c, const http_req_t *r, uint64_t now_ms);

/* Call once per loop iteration: runs a deferred index repair once the writer is idle. */
void api_tick(api_t *a);

/* Exposed for tests. */
int api_parse_epoch_ms(const char *body, size_t len, int64_t *out);   /* 0 or -1 */
