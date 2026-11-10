/* Recordings on disk (spec §7):
 *   <rec_dir>/<id>/001.mp4, 002.mp4, ...   one 5-minute part each
 *   <rec_dir>/<id>/index                   "NNN duration_ms" per closed part
 * id = "NNNNN_YYYYMMDD-HHMMSS" (session counter + UTC start) or "NNNNN_notime".
 * Only names matching these patterns are ever turned into paths. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "extent.h"

#define STORE_ID_LEN 22          /* "00042_20261109-153012" + NUL */
#define STORE_MAX_PARTS 999

typedef struct {
    int n;                       /* 1..999 */
    uint64_t bytes;
    uint32_t duration_ms;
    int recording;               /* the part being written right now */
} store_part_t;

typedef struct {
    char id[STORE_ID_LEN];
    int seq;
    int64_t start_ms;            /* epoch ms (UTC), -1 if the clock was not set */
    store_part_t *parts;         /* ascending */
    size_t nparts;
    uint64_t bytes;
    uint32_t duration_ms;
    int recording;
} store_session_t;

/* What the recorder is writing now; parts it describes are not probed on disk. */
typedef struct {
    const char *id;              /* NULL when not recording */
    int part;
    uint32_t duration_ms;
} store_active_t;

int store_valid_id(const char *id);                 /* 1 or 0 */
int store_parse_part(const char *name);             /* "007" -> 7; "007.mp4" is not accepted; -1 if invalid */
void store_make_id(char out[STORE_ID_LEN], int seq, int64_t epoch_ms);   /* epoch_ms < 0: "notime" */
int64_t store_id_start_ms(const char *id);          /* -1 for notime or invalid */
int store_next_seq(const char *rec_dir);            /* highest existing seq + 1, or 1 */

/* Paths. Return 0, or -1 if the result does not fit. */
int store_session_dir(char *out, size_t cap, const char *rec_dir, const char *id);
int store_part_path(char *out, size_t cap, const char *rec_dir, const char *id, int n);
int store_index_path(char *out, size_t cap, const char *rec_dir, const char *id);
/* The line the recorder appends to index when part n closes. */
int store_index_line(char *out, size_t cap, int n, uint32_t duration_ms);

/* All sessions, newest first. Returns 0 or -1 (rec_dir unreadable; a missing rec_dir is empty).
 * A closed part with no index line (crash-cut) is probed for its playable duration; run
 * store_repair_index() once so that this does not happen on every listing. */
int store_list(const char *rec_dir, const store_active_t *active, store_session_t **out, size_t *n);
/* Bytes of every part under rec_dir, without probing any file. 0, or -1 if rec_dir is unreadable. */
int store_used_bytes(const char *rec_dir, uint64_t *out);
void store_list_free(store_session_t *s, size_t n);
uint64_t store_total_bytes(const store_session_t *s, size_t n);

/* One playable stream for a whole session (spec §5.3): the first readable part in full, later parts
 * without their init segment. Parts whose init is missing or cut (power loss right after a rotation)
 * are skipped, and the last part stops at its last complete fragment. *ext is malloc'd.
 * Returns 0, or -1 (unknown session, or no readable part). */
int store_concat(const char *rec_dir, const char *id, extent_t **ext, size_t *n, uint64_t *total);

/* Make sure every closed part has an index line ("NNN duration_ms"), probing each missing part
 * once, in every session except skip_id (the one being recorded; NULL = all). The index is
 * rewritten atomically (tmp + fdatasync + rename), which also drops a torn last line. The writer
 * must not be working on these sessions. Returns the number of lines added. */
int store_repair_index(const char *rec_dir, const char *skip_id);

/* Return 0, or -1 (not found / I/O error). Deleting the last part removes the session. */
int store_delete_session(const char *rec_dir, const char *id);
int store_delete_part(const char *rec_dir, const char *id, int n);
