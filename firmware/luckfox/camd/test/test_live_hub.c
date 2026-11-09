#include "test.h"
#include "live_hub.h"

/* Fake connections record what the hub sends. */
/* Offset of the first sample's flags in a one-sample fragment:
 * moof 8 + mfhd 16 + traf 8 + tfhd 16 + tfdt 20 + trun(12 + count 4 + offset 4 + duration 4 + size 4) */
#define FIRST_SAMPLE_FLAGS 96

typedef struct {
    int texts, inits, frags;
    int after_init;      /* next fragment must be a keyframe */
    int not_key_after_init;
    size_t backlog;
    int refuse;
    char last_text[256];
} fake_conn_t;

static int fake_send(void *conn, int binary, const void *data, size_t len) {
    fake_conn_t *c = conn;
    if (c->refuse) return -1;
    const uint8_t *d = data;
    if (!binary) {
        c->texts++;
        snprintf(c->last_text, sizeof c->last_text, "%.*s", (int)len, (const char *)data);
    } else if (len >= 8 && memcmp(d + 4, "ftyp", 4) == 0) {
        c->inits++;
        c->after_init = 1;
    } else if (len > FIRST_SAMPLE_FLAGS && memcmp(d + 4, "moof", 4) == 0) {
        if (c->after_init && d[FIRST_SAMPLE_FLAGS] != 0x02) c->not_key_after_init++;
        c->after_init = 0;
        c->frags++;
    }
    return 0;
}
static size_t fake_backlog(void *conn) { return ((fake_conn_t *)conn)->backlog; }

/* Board SPS/PPS so the hub can build a real init segment. */
static h264_params_t params(void) {
    static const uint8_t sps[] = { 0x67, 0x64, 0x10, 0x28, 0xac, 0x1b, 0x1a, 0xa0, 0x78, 0x02, 0x27, 0xe5, 0x9b, 0x80, 0x80,
                                   0x80, 0xa0, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x07, 0x91, 0xe1, 0x10, 0x8d, 0x40 };
    static const uint8_t pps[] = { 0x68, 0xef, 0x31, 0xb2, 0x1b };
    h264_params_t p = { 0 };
    memcpy(p.sps, sps, sizeof sps); p.sps_len = sizeof sps;
    memcpy(p.pps, pps, sizeof pps); p.pps_len = sizeof pps;
    p.version = 1;
    return p;
}

static void feed(live_hub_t *h, const h264_params_t *p, int frame) {
    uint8_t data[16] = { 0, 0, 0, 12, (uint8_t)(frame % 30 == 0 ? 0x65 : 0x41) };
    au_t au = { data, sizeof data, (uint32_t)frame * 3000, frame % 30 == 0 };
    hub_on_au(h, &au, p);
}

static void new_client_starts_at_keyframe_with_meta_and_init(void) {
    live_hub_t h;
    CHECK_EQ(hub_init(&h, (hub_io_t){ fake_send, fake_backlog }), 0);
    h264_params_t p = params();
    fake_conn_t a = { 0 };
    for (int f = 0; f < 10; f++) feed(&h, &p, f);   /* frames 0..9; 0..8 delivered (one held back) */
    CHECK_EQ(hub_add(&h, &a), 0);
    for (int f = 10; f < 40; f++) feed(&h, &p, f);  /* delivers 9..38; first key is 30 */
    CHECK_EQ(a.texts, 1);
    CHECK_STR(a.last_text, "{\"type\":\"meta\",\"codec\":\"avc1.641028\",\"width\":1920,\"height\":1080}");
    CHECK_EQ(a.inits, 1);
    CHECK_EQ(a.frags, 9);                            /* 30..38 */
    CHECK_EQ(a.not_key_after_init, 0);
    hub_free(&h);
}

static void slow_client_skips_to_next_keyframe(void) {
    live_hub_t h;
    hub_init(&h, (hub_io_t){ fake_send, fake_backlog });
    h264_params_t p = params();
    fake_conn_t a = { 0 };
    hub_add(&h, &a);
    for (int f = 0; f < 11; f++) feed(&h, &p, f);   /* delivers 0..9 */
    CHECK_EQ(a.frags, 10);
    a.backlog = HUB_BACKLOG_MAX + 1;                  /* client falls behind */
    for (int f = 11; f < 21; f++) feed(&h, &p, f);  /* 10..19 skipped */
    CHECK_EQ(a.frags, 10);
    a.backlog = 0;                                   /* caught up */
    for (int f = 21; f < 32; f++) feed(&h, &p, f);  /* 20..29 skipped (not key), 30 restarts */
    CHECK_EQ(a.frags, 11);
    CHECK_EQ(a.inits, 2);                            /* re-sent with the keyframe */
    CHECK_EQ(a.texts, 2);
    CHECK_EQ(a.not_key_after_init, 0);
    hub_free(&h);
}

static void limits_clients_and_removes(void) {
    live_hub_t h;
    hub_init(&h, (hub_io_t){ fake_send, fake_backlog });
    fake_conn_t c[4] = { 0 };
    for (int i = 0; i < 3; i++) CHECK_EQ(hub_add(&h, &c[i]), 0);
    CHECK_EQ(hub_add(&h, &c[3]), -1);
    CHECK_EQ(hub_count(&h), 3);
    hub_remove(&h, &c[1]);
    CHECK_EQ(hub_count(&h), 2);
    CHECK_EQ(hub_add(&h, &c[3]), 0);
    hub_free(&h);
}

static void new_parameters_resend_init(void) {
    live_hub_t h;
    hub_init(&h, (hub_io_t){ fake_send, fake_backlog });
    h264_params_t p = params();
    fake_conn_t a = { 0 };
    hub_add(&h, &a);
    for (int f = 0; f < 31; f++) feed(&h, &p, f);
    CHECK_EQ(a.inits, 1);
    p.version = 2;                                   /* camera reconfigured */
    for (int f = 31; f < 61; f++) feed(&h, &p, f);  /* waits for key 60 */
    CHECK_EQ(a.inits, 1);
    feed(&h, &p, 61);
    CHECK_EQ(a.inits, 2);
    hub_free(&h);
}

TEST_MAIN(RUN(new_client_starts_at_keyframe_with_meta_and_init); RUN(slow_client_skips_to_next_keyframe);
          RUN(limits_clients_and_removes); RUN(new_parameters_resend_init))
