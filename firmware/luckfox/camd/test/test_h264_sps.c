#include "test.h"
#include "h264_sps.h"

/* SPS captured from the board's rkipc main stream (1920x1080 High@4.0). */
static const uint8_t BOARD_SPS[] = {
    0x67, 0x64, 0x10, 0x28, 0xac, 0x1b, 0x1a, 0xa0, 0x78, 0x02, 0x27, 0xe5, 0x9b, 0x80, 0x80, 0x80,
    0xa0, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x07, 0x91, 0xe1, 0x10, 0x8d, 0x40,
};

static void parses_board_sps(void) {
    sps_info_t s;
    CHECK_EQ(sps_parse(BOARD_SPS, sizeof BOARD_SPS, &s), 0);
    CHECK_EQ(s.width, 1920);
    CHECK_EQ(s.height, 1080);
    CHECK_EQ(s.profile_idc, 100);
    CHECK_EQ(s.level_idc, 40);
    char codec[16];
    sps_codec_string(&s, codec);
    CHECK_STR(codec, "avc1.641028");
}

static void rejects_non_sps(void) {
    sps_info_t s;
    const uint8_t pps[] = { 0x68, 0xef, 0x31, 0xb2, 0x1b };
    CHECK_EQ(sps_parse(pps, sizeof pps, &s), -1);
    CHECK_EQ(sps_parse(BOARD_SPS, 3, &s), -1);
}

static void rejects_truncated_sps(void) {
    sps_info_t s;
    CHECK_EQ(sps_parse(BOARD_SPS, 8, &s), -1);
}

TEST_MAIN(RUN(parses_board_sps); RUN(rejects_non_sps); RUN(rejects_truncated_sps))
