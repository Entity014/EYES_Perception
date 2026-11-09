#include "test.h"
#include "config.h"

static void defaults_match_spec(void) {
    cfg_t c;
    cfg_defaults(&c);
    CHECK_STR(c.rtsp_url, "rtsp://127.0.0.1:554/live/0");
    CHECK_EQ(c.http_port, 80);
    CHECK_STR(c.rec_dir, "/rec");
    CHECK_EQ(c.segment_sec, 300);
    CHECK_EQ(c.min_free_mb, 200);
    CHECK_EQ(c.max_used_mb, 4500);
    CHECK_STR(c.web_dir, "");
}

static void parses_file_text(void) {
    cfg_t c;
    cfg_defaults(&c);
    CHECK_EQ(cfg_parse(&c, "# comment\n\n  http_port=8080  \nrtsp_url=rtsp://172.32.0.93/live/0\n"), 0);
    CHECK_EQ(c.http_port, 8080);
    CHECK_STR(c.rtsp_url, "rtsp://172.32.0.93/live/0");
}

static void reports_bad_line(void) {
    cfg_t c;
    cfg_defaults(&c);
    CHECK_EQ(cfg_parse(&c, "http_port=8080\nnope=1\n"), 2);
    CHECK_EQ(cfg_parse(&c, "http_port=99999\n"), 1);
    CHECK_EQ(cfg_parse(&c, "http_port=12ab\n"), 1);
    CHECK_EQ(cfg_set(&c, "segment_sec"), -1);
}

static void rec_dir_length_is_bounded(void) {
    cfg_t c;
    char kv[256], path[200];
    cfg_defaults(&c);
    /* 160 chars: "/" + 159 more, accepted */
    memset(path, 'a', sizeof path);
    path[0] = '/';
    path[160] = '\0';
    snprintf(kv, sizeof kv, "rec_dir=%s", path);
    CHECK_EQ(cfg_set(&c, kv), 0);
    CHECK_EQ(strlen(c.rec_dir), 160);
    /* 161 chars: rejected, previous value kept */
    path[161] = '\0';
    path[160] = 'a';
    snprintf(kv, sizeof kv, "rec_dir=%s", path);
    CHECK_EQ(cfg_set(&c, kv), -1);
    CHECK_EQ(strlen(c.rec_dir), 160);
}

static void missing_file_keeps_defaults(void) {
    cfg_t c;
    cfg_defaults(&c);
    CHECK_EQ(cfg_load(&c, "/nonexistent/camd.conf"), 0);
    CHECK_EQ(c.http_port, 80);
}

TEST_MAIN(RUN(defaults_match_spec); RUN(parses_file_text); RUN(reports_bad_line); RUN(rec_dir_length_is_bounded); RUN(missing_file_keeps_defaults))
