/* camd configuration: key=value lines in /userdata/camd.conf, overridable on the command line. */
#pragma once

/* Longest accepted rec_dir. Storage builds "<rec_dir>/<22-char id>/NNN.mp4" into EXTENT_PATH_MAX
 * (192) buffers, so the directory must leave room for "/" + id + "/" + "NNN.mp4" (33 bytes). */
#define CFG_REC_DIR_MAX 160

typedef struct {
    char rtsp_url[256];
    int http_port;
    char web_dir[256];     /* if set, serve index.html from this directory instead of the embedded copy */
    char rec_dir[256];
    int segment_sec;
    int min_free_mb;
    int max_used_mb;
} cfg_t;

void cfg_defaults(cfg_t *c);

/* Apply one "key=value". Returns 0, or -1 for an unknown key or bad value. */
int cfg_set(cfg_t *c, const char *kv);

/* Parse a whole file's text: blank lines and lines starting with '#' are ignored.
 * Returns 0, or the 1-based number of the first bad line. */
int cfg_parse(cfg_t *c, const char *text);

/* Load a file. A missing file is not an error (defaults stay). Returns 0 or the bad line number. */
int cfg_load(cfg_t *c, const char *path);
