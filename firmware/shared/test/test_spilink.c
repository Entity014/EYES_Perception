#include "test.h"
#include "bus.h"

#include <stdlib.h>
#include <string.h>

#define NCH 4

typedef struct {
    sl_t l;
    uint32_t rng;
    int busy_pct;                      /* on_msg answers "busy" this often */
    uint32_t tx[NCH], rx[NCH];         /* stream offset per channel */
    uint32_t resets, bad, msgs;
} end_t;

static uint8_t stream_byte(int ch, uint32_t i) { return (uint8_t)(i * 31u + (uint32_t)ch * 7u + (i >> 8)); }

static int on_msg(void *ctx, int type, int chan, const uint8_t *d, size_t len) {
    end_t *e = ctx;
    if (e->busy_pct && (int)(rnd(&e->rng) % 100) < e->busy_pct) return -1;
    if (type != SL_DATA || chan < 0 || chan >= NCH) { e->bad++; return 0; }
    for (size_t j = 0; j < len; j++)
        if (d[j] != stream_byte(chan, e->rx[chan] + (uint32_t)j)) { e->bad++; break; }
    e->rx[chan] += (uint32_t)len;
    e->msgs++;
    return 0;
}
static void on_reset(void *ctx) {
    end_t *e = ctx;
    memset(e->tx, 0, sizeof e->tx);
    memset(e->rx, 0, sizeof e->rx);
    e->resets++;
}
static void end_init(end_t *e, uint8_t seed, uint32_t now) {
    uint32_t resets = e->resets;
    memset(e, 0, sizeof *e);
    e->rng = seed * 7919u + 1;
    e->resets = resets;
    sl_init(&e->l, e, on_msg, on_reset, seed, now);
}
/* queue stream data on all channels, up to `total` bytes per channel */
static void feed(end_t *e, uint32_t total) {
    for (int c = 0; c < NCH; c++)
        while (e->tx[c] < total && sl_space(&e->l) > 0) {
            uint8_t buf[SL_MAX_PAYLOAD];
            uint32_t n = 1 + rnd(&e->rng) % SL_MAX_PAYLOAD;
            if (n > total - e->tx[c]) n = total - e->tx[c];
            for (uint32_t j = 0; j < n; j++) buf[j] = stream_byte(c, e->tx[c] + j);
            if (sl_send(&e->l, SL_DATA, c, buf, n) != 0) break;
            e->tx[c] += n;
        }
}

/* one SPI transaction: a = master, b = slave */
static void xfer(end_t *a, end_t *b, fault_t *fa, fault_t *fb, uint32_t now) {
    uint8_t ta[SL_FRAME], tb[SL_FRAME];
    sl_prepare(&a->l, ta);
    sl_prepare(&b->l, tb);
    fault(fa, ta);
    fault(fb, tb);
    sl_receive(&b->l, ta, now);
    sl_receive(&a->l, tb, now);
}

static int done(end_t *a, end_t *b, uint32_t total) {
    for (int c = 0; c < NCH; c++)
        if (a->rx[c] != total || b->rx[c] != total) return 0;
    return 1;
}

/* both directions, NCH channels, `total` bytes per channel and direction; returns the transaction count or -1 */
static long run(end_t *a, end_t *b, fault_t *fa, fault_t *fb, uint32_t total, long max_steps) {
    uint32_t now = 1000;
    for (long s = 0; s < max_steps; s++) {
        if (sl_running(&a->l)) feed(a, total);
        if (sl_running(&b->l)) feed(b, total);
        xfer(a, b, fa, fb, now);
        now++;
        if (done(a, b, total)) return s + 1;
    }
    return -1;
}

static uint32_t g_seed;   /* varies the random streams so one test can run many scenarios */

static void setup(end_t *a, end_t *b, fault_t *fa, fault_t *fb, int drop, int corrupt, int dup) {
    memset(a, 0, sizeof *a);
    memset(b, 0, sizeof *b);
    end_init(a, (uint8_t)(11 + g_seed * 3), 1000);
    end_init(b, (uint8_t)(200 + g_seed * 5), 1000);
    memset(fa, 0, sizeof *fa);
    memset(fb, 0, sizeof *fb);
    fa->rng = 5 + g_seed * 13; fb->rng = 9 + g_seed * 17;
    fa->drop = fb->drop = drop;
    fa->corrupt = fb->corrupt = corrupt;
    fa->dup = fb->dup = dup;
}

static end_t A, B;
static fault_t FA, FB;

static void crc_vector(void) {
    CHECK_EQ(sl_crc16((const uint8_t *)"123456789", 9), 0x29B1);   /* CRC-16/CCITT-FALSE check value */
}

static void handshake(void) {
    setup(&A, &B, &FA, &FB, 0, 0, 0);
    CHECK(!sl_running(&A.l) && !sl_running(&B.l));
    CHECK_EQ(sl_send(&A.l, SL_DATA, 0, "x", 1), -1);                    /* not running yet */
    int steps = 0;
    while (!(sl_running(&A.l) && sl_running(&B.l)) && steps < 10) { xfer(&A, &B, &FA, &FB, 1000); steps++; }
    CHECK(sl_running(&A.l) && sl_running(&B.l));
    CHECK(steps <= 4);
    CHECK_EQ(A.resets, 0);                                              /* a first start is not a "reset" */
}

static void one_message(void) {
    setup(&A, &B, &FA, &FB, 0, 0, 0);
    for (int i = 0; i < 6; i++) xfer(&A, &B, &FA, &FB, 1000);
    CHECK_EQ(sl_send(&A.l, SL_DATA, 1, "\x00\x00", 2), 0);              /* wrong content on purpose: counted as bad */
    for (int i = 0; i < 6; i++) xfer(&A, &B, &FA, &FB, 1000);
    CHECK_EQ(B.msgs, 1);
    CHECK_EQ(B.bad, 1);
    CHECK_EQ(sl_space(&A.l), SL_QUEUE);                                 /* acked and freed */
    CHECK(!sl_busy(&A.l));
}

static void clean_link_is_full_speed(void) {
    setup(&A, &B, &FA, &FB, 0, 0, 0);
    uint32_t total = 300000;
    long steps = run(&A, &B, &FA, &FB, total, 100000);
    CHECK(steps > 0);
    CHECK_EQ(A.bad + B.bad, 0);
    long frames = (long)(NCH * total / 507);                            /* random chunks average ~507 bytes */
    CHECK(steps < frames * 12 / 10 + 50);                               /* about one frame per transaction */
}

static void lossy_link_delivers_everything(void) {
    for (g_seed = 0; g_seed < 25; g_seed++) {
        setup(&A, &B, &FA, &FB, 10, 5, 5);
        long steps = run(&A, &B, &FA, &FB, 40000, 200000);
        CHECK(steps > 0);
        CHECK_EQ(A.bad + B.bad, 0);
        CHECK_EQ(A.resets + B.resets, 0);                               /* loss alone never restarts the link */
    }
    g_seed = 0;
}

static void busy_receiver_loses_nothing(void) {
    setup(&A, &B, &FA, &FB, 2, 1, 1);
    A.busy_pct = 40;
    B.busy_pct = 40;
    long steps = run(&A, &B, &FA, &FB, 100000, 400000);
    CHECK(steps > 0);
    CHECK_EQ(A.bad + B.bad, 0);
}

static void peer_restart_is_noticed_once(void) {
    setup(&A, &B, &FA, &FB, 3, 2, 2);
    CHECK(run(&A, &B, &FA, &FB, 60000, 100000) > 0);
    end_init(&B, 77, 2000);                                             /* the slave rebooted */
    memset(A.rx, 0, sizeof A.rx);
    uint32_t a_resets = A.resets;
    int guard = 0;
    while (!(sl_running(&A.l) && sl_running(&B.l)) && guard++ < 100) xfer(&A, &B, &FA, &FB, 2000);
    CHECK(sl_running(&A.l) && sl_running(&B.l));
    CHECK_EQ(A.resets, a_resets + 1);
    CHECK(run(&A, &B, &FA, &FB, 60000, 100000) > 0);                    /* new streams from zero on both sides */
    CHECK_EQ(A.bad + B.bad, 0);
}

static void peer_restart_is_noticed(void) {
    for (g_seed = 0; g_seed < 25; g_seed++) peer_restart_is_noticed_once();
    g_seed = 0;
}

static void master_restart_is_noticed_once(void) {
    setup(&A, &B, &FA, &FB, 3, 2, 2);
    CHECK(run(&A, &B, &FA, &FB, 40000, 100000) > 0);
    end_init(&A, 99, 2000);
    memset(B.rx, 0, sizeof B.rx);
    CHECK(run(&A, &B, &FA, &FB, 40000, 100000) > 0);
    CHECK_EQ(A.bad + B.bad, 0);
    CHECK(B.resets >= 1);
}

static void master_restart_is_noticed(void) {
    for (g_seed = 0; g_seed < 25; g_seed++) master_restart_is_noticed_once();
    g_seed = 0;
}

static void silence_restarts_the_link(void) {
    setup(&A, &B, &FA, &FB, 0, 0, 0);
    for (int i = 0; i < 6; i++) xfer(&A, &B, &FA, &FB, 1000);
    CHECK(sl_running(&A.l) && sl_running(&B.l));
    sl_tick(&A.l, 2500);                                                /* 1.5 s of silence: still fine */
    CHECK(sl_running(&A.l));
    sl_tick(&A.l, 4500);                                                /* 3.5 s: restart */
    sl_tick(&B.l, 4500);
    CHECK(!sl_running(&A.l) && !sl_running(&B.l));
    CHECK_EQ(A.resets, 1);
    CHECK_EQ(B.resets, 1);
    int guard = 0;
    while (!(sl_running(&A.l) && sl_running(&B.l)) && guard++ < 20) xfer(&A, &B, &FA, &FB, 4500);
    CHECK(sl_running(&A.l) && sl_running(&B.l));
    CHECK(run(&A, &B, &FA, &FB, 20000, 50000) > 0);
    CHECK_EQ(A.bad + B.bad, 0);
}

static void restart_with_the_same_generation(void) {
    setup(&A, &B, &FA, &FB, 0, 0, 0);
    for (int i = 0; i < 8; i++) xfer(&A, &B, &FA, &FB, 1000);
    CHECK(sl_running(&A.l) && sl_running(&B.l));
    uint32_t resets = A.resets;
    end_init(&B, (uint8_t)(200 + g_seed * 5), 2000);                    /* the same seed, so the same generation byte */
    int guard = 0;
    while (!(sl_running(&A.l) && sl_running(&B.l)) && guard++ < 100) xfer(&A, &B, &FA, &FB, 2000);
    CHECK(sl_running(&A.l) && sl_running(&B.l));                        /* it used to hang here forever */
    CHECK_EQ(A.resets, resets + 1);
    CHECK(run(&A, &B, &FA, &FB, 20000, 50000) > 0);
    CHECK_EQ(A.bad + B.bad, 0);
}

static void a_stale_reset_copy_does_not_restart_the_link(void) {
    setup(&A, &B, &FA, &FB, 0, 0, 0);
    uint8_t first[SL_FRAME], f[SL_FRAME];
    sl_prepare(&B.l, first);                                            /* a RESET without RSACK, as B sends before it knows A */
    for (int i = 0; i < 8; i++) xfer(&A, &B, &FA, &FB, 1000);
    CHECK(sl_running(&A.l));
    sl_receive(&A.l, first, 1000);                                      /* one stale copy */
    xfer(&A, &B, &FA, &FB, 1000);
    sl_receive(&A.l, first, 1000);                                      /* and another, with a good frame between */
    CHECK(sl_running(&A.l));
    CHECK_EQ(A.resets, 0);
    (void)f;
}

static void bad_frames_are_ignored(void) {
    setup(&A, &B, &FA, &FB, 0, 0, 0);
    for (int i = 0; i < 6; i++) xfer(&A, &B, &FA, &FB, 1000);
    uint8_t f[SL_FRAME];
    sl_prepare(&A.l, f);
    CHECK_EQ(sl_send(&A.l, SL_DATA, 0, "\x00", 1), 0);
    sl_prepare(&A.l, f);                                                /* a data frame, valid */
    uint8_t bad[SL_FRAME];
    memcpy(bad, f, SL_FRAME); bad[0] = 0x5A;                            /* wrong magic */
    sl_receive(&B.l, bad, 1000);
    memcpy(bad, f, SL_FRAME); bad[100] ^= 1;                            /* wrong CRC */
    sl_receive(&B.l, bad, 1000);
    memcpy(bad, f, SL_FRAME); bad[6] = 0xF7; bad[7] = 0x03;             /* len 1015 = max + 1, CRC fixed up */
    uint16_t crc = sl_crc16(bad, SL_FRAME - 2); bad[SL_FRAME - 2] = (uint8_t)(crc >> 8); bad[SL_FRAME - 1] = (uint8_t)crc;
    sl_receive(&B.l, bad, 1000);
    memset(bad, 0, SL_FRAME);
    sl_receive(&B.l, bad, 1000);
    CHECK_EQ(B.msgs, 0);
    sl_receive(&B.l, f, 1000);                                          /* the good one */
    CHECK_EQ(B.msgs, 1);
    CHECK_EQ(sl_send(&A.l, SL_DATA, 0, A.rx, SL_MAX_PAYLOAD + 1), -1);  /* payload too long */
    CHECK_EQ(sl_send(&A.l, SL_RESET, 0, "", 0), -1);                    /* link-only types cannot be sent */
}

TEST_MAIN(RUN(crc_vector); RUN(handshake); RUN(one_message); RUN(clean_link_is_full_speed);
          RUN(lossy_link_delivers_everything); RUN(busy_receiver_loses_nothing); RUN(peer_restart_is_noticed);
          RUN(master_restart_is_noticed); RUN(silence_restarts_the_link); RUN(restart_with_the_same_generation);
          RUN(a_stale_reset_copy_does_not_restart_the_link); RUN(bad_frames_are_ignored))
