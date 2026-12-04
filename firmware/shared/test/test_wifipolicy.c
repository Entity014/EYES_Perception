#include "test.h"
#include "../wifipolicy/wifipolicy.h"

static void joins_home_network_first(void) {
    wp_t w;
    CHECK_EQ(wp_start(&w, 1, 1, 0), WP_STA_ONLY);
    CHECK_EQ(wp_step(&w, 1000, 0, 0), WP_NONE);
    CHECK_EQ(wp_step(&w, 3000, 1, 0), WP_NONE);          /* connected: stay a station */
    CHECK_EQ(w.state, WP_STA_UP);
}

static void own_network_when_home_network_is_missing(void) {
    wp_t w;
    wp_start(&w, 1, 1, 0);
    CHECK_EQ(wp_step(&w, WP_TRY_MS - 1, 0, 0), WP_NONE);
    CHECK_EQ(wp_step(&w, WP_TRY_MS, 0, 0), WP_AP_ONLY);
    CHECK_EQ(w.state, WP_AP);
}

static void no_home_network_set_means_own_network_forever(void) {
    wp_t w;
    CHECK_EQ(wp_start(&w, 0, 1, 0), WP_AP_ONLY);
    for (uint32_t t = 1000; t < 10 * WP_RETRY_MS; t += 1000) CHECK_EQ(wp_step(&w, t, 0, 0), WP_NONE);
}

static void short_dropout_keeps_the_station(void) {
    wp_t w;
    wp_start(&w, 1, 1, 0);
    wp_step(&w, 2000, 1, 0);
    CHECK_EQ(wp_step(&w, 3000, 0, 0), WP_NONE);          /* gone for 1 s */
    CHECK_EQ(wp_step(&w, 4000, 1, 0), WP_NONE);          /* back */
    CHECK_EQ(w.state, WP_STA_UP);
    CHECK_EQ(wp_step(&w, 4000 + WP_LOST_MS - 1, 0, 0), WP_NONE);
}

static void lost_home_network_opens_own_network(void) {
    wp_t w;
    wp_start(&w, 1, 1, 0);
    wp_step(&w, 2000, 1, 0);
    wp_step(&w, 10000, 1, 0);                            /* last seen up at 10 s */
    CHECK_EQ(wp_step(&w, 10000 + WP_LOST_MS - 1, 0, 0), WP_NONE);
    CHECK_EQ(wp_step(&w, 10000 + WP_LOST_MS, 0, 0), WP_AP_ONLY);
}

static void retries_home_network_only_when_nobody_is_connected(void) {
    wp_t w;
    wp_start(&w, 1, 1, 0);
    wp_step(&w, WP_TRY_MS, 0, 0);                        /* own network from t = 10 s */
    uint32_t t0 = WP_TRY_MS;
    CHECK_EQ(wp_step(&w, t0 + WP_RETRY_MS - 1, 0, 0), WP_NONE);
    CHECK_EQ(wp_step(&w, t0 + WP_RETRY_MS - 1, 1, 0), WP_NONE);
    /* a phone is connected when the time is up: no retry, and the wait starts over */
    CHECK_EQ(wp_step(&w, t0 + WP_RETRY_MS, 0, 1), WP_NONE);
    CHECK_EQ(wp_step(&w, t0 + WP_RETRY_MS + 1000, 0, 1), WP_NONE);
    CHECK_EQ(wp_step(&w, t0 + 2 * WP_RETRY_MS, 0, 0), WP_NONE);          /* the phone left just now: wait again */
    CHECK_EQ(wp_step(&w, t0 + 3 * WP_RETRY_MS, 0, 0), WP_AP_AND_STA);    /* a full quiet wait has passed */
    CHECK_EQ(w.state, WP_AP_RETRY);
}

static void retry_succeeds_or_gives_up(void) {
    wp_t w;
    wp_start(&w, 1, 1, 0);
    wp_step(&w, WP_TRY_MS, 0, 0);
    uint32_t t = WP_TRY_MS + WP_RETRY_MS;
    CHECK_EQ(wp_step(&w, t, 0, 0), WP_AP_AND_STA);
    CHECK_EQ(wp_step(&w, t + 4000, 1, 0), WP_STA_ONLY);                  /* joined: the own network goes away */
    CHECK_EQ(w.state, WP_STA_UP);

    wp_start(&w, 1, 1, 0);
    wp_step(&w, WP_TRY_MS, 0, 0);
    t = WP_TRY_MS + WP_RETRY_MS;
    wp_step(&w, t, 0, 0);
    CHECK_EQ(wp_step(&w, t + WP_TRY_MS - 1, 0, 0), WP_NONE);
    CHECK_EQ(wp_step(&w, t + WP_TRY_MS, 0, 0), WP_AP_ONLY);              /* failed: back to the own network only */
    CHECK_EQ(w.state, WP_AP);
}


static void without_own_network_it_keeps_trying_the_home_network(void) {
    wp_t w;
    CHECK_EQ(wp_start(&w, 1, 0, 0), WP_STA_ONLY);
    uint32_t t = 0;
    for (int i = 0; i < 6; i++) {
        t += WP_TRY_MS;
        CHECK_EQ(wp_step(&w, t, 0, 0), WP_STA_ONLY);        /* try again, never the own network */
        CHECK_EQ(w.state, WP_TRY_STA);
    }
    CHECK_EQ(wp_step(&w, t + 1000, 1, 0), WP_NONE);          /* and it still joins when the network appears */
    CHECK_EQ(w.state, WP_STA_UP);
}

static void without_own_network_it_reconnects_after_a_loss(void) {
    wp_t w;
    wp_start(&w, 1, 0, 0);
    wp_step(&w, 2000, 1, 0);
    wp_step(&w, 10000, 1, 0);
    CHECK_EQ(wp_step(&w, 10000 + WP_LOST_MS - 1, 0, 0), WP_NONE);
    CHECK_EQ(wp_step(&w, 10000 + WP_LOST_MS, 0, 0), WP_STA_ONLY);   /* join again, no own network */
    CHECK_EQ(w.state, WP_TRY_STA);
}

static void own_network_is_forced_when_no_home_network_is_set(void) {
    wp_t w;
    CHECK_EQ(wp_start(&w, 0, 0, 0), WP_AP_ONLY);             /* otherwise the camera could not be reached at all */
}

static void clock_wrap_is_harmless(void) {
    wp_t w;
    wp_start(&w, 1, 1, 0xFFFFFFFFu - 2000);
    CHECK_EQ(wp_step(&w, 0xFFFFFFFFu - 1000, 0, 0), WP_NONE);
    CHECK_EQ(wp_step(&w, WP_TRY_MS - 2001, 0, 0), WP_AP_ONLY);           /* 10 s later, across the wrap */
}

TEST_MAIN(RUN(joins_home_network_first); RUN(own_network_when_home_network_is_missing);
          RUN(no_home_network_set_means_own_network_forever); RUN(short_dropout_keeps_the_station);
          RUN(lost_home_network_opens_own_network); RUN(retries_home_network_only_when_nobody_is_connected);
          RUN(retry_succeeds_or_gives_up); RUN(clock_wrap_is_harmless);
          RUN(without_own_network_it_keeps_trying_the_home_network); RUN(without_own_network_it_reconnects_after_a_loss);
          RUN(own_network_is_forced_when_no_home_network_is_set))
