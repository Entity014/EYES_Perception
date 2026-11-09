/* Recording sessions (spec §5.2). Runs on the main loop; all disk I/O goes through the writer thread.
 *
 * - rec_start() arms; the session begins at the next keyframe in a new folder (storage.h naming).
 * - One fMP4 fragment per GOP. A part is closed at the first keyframe after segment_sec and the
 *   next one opens with the same init segment; mfhd sequence numbers and tfdt continue across
 *   parts so the session can be joined by concatenation (store_concat).
 * - New SPS/PPS during a session ends it and starts the next session at the next keyframe.
 * - Stops on its own when free space < min_free, recorded bytes would exceed max_used, or the
 *   writer reports an error. A GOP that does not fit the writer queue is dropped and counted. */
#pragma once
#include <stdint.h>

#include "rtp_h264.h"
#include "storage.h"
#include "writer.h"

typedef enum { REC_IDLE = 0, REC_ARMED, REC_RECORDING } rec_state_t;
typedef enum { REC_STOP_NONE = 0, REC_STOP_USER, REC_STOP_DISK_FULL, REC_STOP_QUOTA, REC_STOP_WRITE_ERROR } rec_stop_t;

typedef uint64_t (*rec_free_fn)(const char *dir);      /* free bytes on the filesystem of dir */

#define REC_GOP_MAX (1024u * 1024u)                     /* one GOP larger than this is dropped */
#define REC_QUEUE_MAX (2u * 1024u * 1024u)              /* writer queue (spec: ~20 s) */
#define REC_SYNC_MS 5000

typedef struct {
    size_t off, len;
    uint32_t ts;
    int key;
} rec_frame_t;

typedef struct {
    char rec_dir[200];
    uint64_t segment_ticks, min_free, max_used;
    rec_free_fn free_bytes;
    writer_t writer;

    rec_state_t state;
    rec_stop_t stop_reason;
    char id[STORE_ID_LEN];
    int next_seq;                                       /* session folders are created asynchronously by the
                                                         * writer, so the next number is tracked here too */
    int part;
    int64_t start_epoch_ms;                             /* <0: clock not set */
    uint32_t seq;
    uint64_t dts, session_start_dts, part_start_dts;
    uint8_t init[1024];
    size_t init_len;
    uint32_t params_version;

    uint8_t *gop;                                       /* frames of the GOP being collected */
    size_t gop_len;
    rec_frame_t frames[256];
    size_t nframes;
    int gop_dropped;                                    /* collecting a GOP that will be thrown away */

    uint64_t gaps;                                      /* GOPs dropped */
    uint64_t used;                                      /* bytes under rec_dir, incl. queued */
    uint64_t free_cache, free_checked_ms;
    int have_free;
} recorder_t;

/* segment_sec, min_free_mb, max_used_mb from the config. free_fn NULL = statvfs.
 * queue_max is the writer queue size (REC_QUEUE_MAX in production). 0 or -1. */
int rec_init(recorder_t *r, const char *rec_dir, int segment_sec, int min_free_mb, int max_used_mb,
             rec_free_fn free_fn, size_t queue_max);
void rec_free(recorder_t *r);                           /* stops a recording, drains the writer */

/* Arm. epoch_ms < 0 when the clock is unset. Returns 0, or -1 with r->stop_reason telling why
 * (REC_STOP_DISK_FULL / REC_STOP_QUOTA). Arming while armed/recording is a no-op returning 0. */
int rec_start(recorder_t *r, int64_t epoch_ms, uint64_t now_ms);
void rec_stop(recorder_t *r, uint64_t now_ms);          /* finishes the GOP and closes the part */
void rec_on_au(recorder_t *r, const au_t *au, const h264_params_t *p, uint64_t now_ms);
void rec_tick(recorder_t *r, uint64_t now_ms);          /* picks up writer errors */
void rec_set_used(recorder_t *r, uint64_t bytes);       /* after deleting recordings */

uint32_t rec_session_ms(const recorder_t *r);           /* elapsed in the current session */
uint32_t rec_part_ms(const recorder_t *r);              /* elapsed in the current part */
const char *rec_stop_reason_name(rec_stop_t s);         /* "", "user", "disk_full", "quota", "write_error" */
