# camd Plan 1: Media Core and Live View — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Build `camd` up to live view. It pulls H.264 1080p30 from rkipc over RTSP and shows it in the approved web UI through fMP4 over WebSocket. It runs on the PC against a fake camera or the real board, and as a static ARM binary on the board.

**Architecture:** camd is one static C11 binary with no dependencies, driven by a single `poll()` loop. The data path is: `rtsp_client` → `rtp_h264` (RTP to access units) → `live_hub` (one-frame fMP4 fragments) → `http`/`ws` (WebSocket) → browser MSE / ManagedMediaSource. Each module is a pure or loop-driven unit with host unit tests (ASan/UBSan). This is plan 1 of 3:

- Plan 2 adds recording, storage, the files API and playback.
- Plan 3 adds deploy and the A1–A10 acceptance tests.

**Tech Stack:** C11 (gcc 13 host, `arm-linux-gnueabihf-gcc` 13 target), GNU make, Python 3 (build tools only), ffmpeg/ffprobe with libx264 (fixtures and test oracles), vanilla JS in the page.

**Spec:** `docs/superpowers/specs/2026-11-09-luckfox-camd-design.md`. The approved UI is `firmware/luckfox/camd/web/mockup.html`, and the board baseline is in `firmware/luckfox/config/`.

## Global Constraints

- Language: C11, `-Wall -Wextra -Werror`. No third-party libraries. libc and POSIX only.
- Target: a single static binary, `-static -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard`. Only numeric IPv4 addresses (no `getaddrinfo`/NSS).
- Memory budget on the board: camd RSS ≤ 4 MB. Linux sees 33 MB, of which about 12 MB is free while rkipc runs.
- rkipc is the vendor binary and stays unchanged. It provides H.264 High@4.0 1920×1080, GOP 30, **no B-frames** (verified `has_b_frames=0`), so dts = pts = RTP timestamp.
- RTSP source default: `rtsp://127.0.0.1:554/live/0` over TCP interleaved.
- fMP4: timescale 90000, one video track (id 1), 4-byte NAL lengths, `default-base-is-moof`.
- Live: at most 3 WebSocket viewers. A viewer more than 512 KiB behind skips to the next keyframe. At most 8 HTTP connections.
- Config file `/userdata/camd.conf` (`key=value`). Command-line `key=value` overrides it.
- Web UI: English only, JetBrains Mono (already inlined in the mockup), served from the binary with no external requests. Browser support: Chrome/Edge/Firefox current and Safari/iOS 17.1+. No `light-dark()` and no invoker commands.
- **Board safety:** the SD card is fake-capacity. Never read or write the raw card past 9 GiB (`/dev/mmcblk1`). Only touch the filesystem.
- Work in `firmware/luckfox/camd/` on branch `feat/luckfox-camd`. Commit after every task.

## File Structure

```
firmware/luckfox/camd/
  Makefile                 build, test, host, arm, arm-smoke targets
  .gitignore               build/
  src/
    h264_sps.{h,c}         SPS -> width/height/profile/level, codec string
    rtp_h264.{h,c}         RTP (single/STAP-A/FU-A) -> AVCC access units, SPS/PPS, loss -> wait for IDR
    fmp4.{h,c}             init segment, moof+mdat fragments, timestamp deltas
    config.{h,c}           cfg_t, key=value parsing
    ws.{h,c}               SHA-1, base64, WebSocket accept key + frames
    http.{h,c}             poll-driven HTTP/1.1 server, output queues, WS upgrade
    rtsp_client.{h,c}      non-blocking RTSP client with reconnect/backoff
    live_hub.{h,c}         AU -> one-frame fragments -> up to 3 WS viewers
    web_assets.h           declares the embedded index.html
    main.c                 wiring + poll loop + /api/status
  test/
    test.h                 tiny assertion harness
    annexb.{h,c}           test helper: split an Annex-B file into NALs
    fixtures/testsrc_640x360_30fps_4s.h264
    test_*.c               one executable per module
  tools/
    embed.py               file -> C array (build step)
    fake_camera.py         RTSP server that loops a .h264 file (dev without the board)
    arm_smoke.c            toolchain check run on the board
  web/
    mockup.html, OFL.txt   (already committed)
    index.html             derived from the mockup in Task 10
```

## Prerequisites (once per dev machine)

```bash
sudo apt install gcc-arm-linux-gnueabihf make ffmpeg python3   # ffmpeg must have libx264
ffmpeg -hide_banner -encoders | grep libx264                    # expect a libx264 line
ssh luckfox true                                                # key login works (see config/README.md)
```

---

### Task 1: Toolchain spike — a static ARM binary talks to rkipc on the board

**Files:**
- Create: `firmware/luckfox/camd/Makefile`
- Create: `firmware/luckfox/camd/.gitignore`
- Create: `firmware/luckfox/camd/tools/arm_smoke.c`

**Interfaces:**
- Produces: `make arm-smoke` → `build/arm_smoke`. Later tasks use `make test`, `make host`, `make arm` from the same Makefile.

- [ ] **Step 1: Create the Makefile** (complete. Targets that need later files just fail until those files exist)

```make
# camd: Luckfox Pico Mini A camera daemon.
#   make test   build + run host unit tests (ASan/UBSan)
#   make host   build camd for this PC (runs against the board's RTSP)
#   make arm    static ARMv7 hard-float binary for the board
#   make arm-smoke  toolchain check binary (run it on the board)

BUILD   := build
CFLAGS_COMMON := -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -Isrc -I$(BUILD)
HOST_CC := cc
HOST_CFLAGS := $(CFLAGS_COMMON) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
ARM_CC  := arm-linux-gnueabihf-gcc
ARM_CFLAGS := $(CFLAGS_COMMON) -O2 -static -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard

LIB_SRC := $(filter-out src/main.c,$(wildcard src/*.c))
TESTS   := $(patsubst test/%.c,$(BUILD)/%,$(wildcard test/test_*.c))
TEST_HELPERS := test/annexb.c

.PHONY: all test host arm arm-smoke clean
all: test

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/web_assets.c: tools/embed.py $(wildcard web/index.html) | $(BUILD)
	python3 tools/embed.py web/index.html web_index_html $@

$(BUILD)/test_%: test/test_%.c $(LIB_SRC) $(TEST_HELPERS) $(wildcard src/*.h) test/test.h | $(BUILD)
	$(HOST_CC) $(HOST_CFLAGS) -Itest -o $@ $< $(LIB_SRC) $(TEST_HELPERS)

test: $(TESTS)
	@set -e; for t in $(TESTS); do echo "== $$t"; ./$$t; done

host: $(BUILD)/camd
$(BUILD)/camd: src/main.c $(LIB_SRC) $(BUILD)/web_assets.c $(wildcard src/*.h)
	$(HOST_CC) $(HOST_CFLAGS) -o $@ src/main.c $(LIB_SRC) $(BUILD)/web_assets.c

arm: $(BUILD)/camd-arm
$(BUILD)/camd-arm: src/main.c $(LIB_SRC) $(BUILD)/web_assets.c $(wildcard src/*.h)
	$(ARM_CC) $(ARM_CFLAGS) -o $@ src/main.c $(LIB_SRC) $(BUILD)/web_assets.c

arm-smoke: $(BUILD)/arm_smoke
$(BUILD)/arm_smoke: tools/arm_smoke.c | $(BUILD)
	$(ARM_CC) $(ARM_CFLAGS) -o $@ $<

clean:
	rm -rf $(BUILD)
```

- [ ] **Step 2: Create `.gitignore`**

```
build/
```

- [ ] **Step 3: Create the smoke program**

```c
/* Toolchain smoke test, run on the board: proves a static ARMv7 hard-float binary
 * starts, has a working monotonic clock, and can talk to rkipc's RTSP server. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

int main(void) {
    struct utsname u;
    uname(&u);
    printf("uname: %s %s %s\n", u.sysname, u.release, u.machine);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    printf("monotonic: %ld s\n", (long)ts.tv_sec);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(554) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) { perror("connect 127.0.0.1:554"); return 1; }
    const char req[] = "OPTIONS rtsp://127.0.0.1/live/0 RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    if (write(fd, req, sizeof req - 1) != (ssize_t)(sizeof req - 1)) { perror("write"); return 1; }
    char buf[512];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    if (n <= 0) { perror("read"); return 1; }
    buf[n] = '\0';
    printf("rkipc says:\n%s", buf);
    close(fd);
    return strncmp(buf, "RTSP/1.0 200", 12) == 0 ? 0 : 1;
}
```

- [ ] **Step 4: Cross-compile it**

Run: `cd firmware/luckfox/camd && make arm-smoke && file build/arm_smoke`
Expected: `ELF 32-bit LSB executable, ARM, EABI5 ... statically linked`

- [ ] **Step 5: Run it on the board**

Run: `scp build/arm_smoke luckfox:/tmp/ && ssh luckfox /tmp/arm_smoke; echo "exit=$?"`
Expected: `uname: Linux 5.10.160 armv7l`, then `rkipc says:` followed by `RTSP/1.0 200 OK ...`, then `exit=0`.
If `connect 127.0.0.1:554` fails, rkipc is not running. Start it the safe way described in `firmware/luckfox/config/README.md`.

- [ ] **Step 6: Commit**

```bash
git add firmware/luckfox/camd/Makefile firmware/luckfox/camd/.gitignore firmware/luckfox/camd/tools/arm_smoke.c
git commit -m "build(camd): Makefile and ARM toolchain smoke test (verified on board)"
```

---

### Task 2: Test harness, H.264 fixture, SPS parser

**Files:**
- Create: `firmware/luckfox/camd/test/test.h`, `test/annexb.h`, `test/annexb.c`
- Create: `firmware/luckfox/camd/test/fixtures/testsrc_640x360_30fps_4s.h264` (generated)
- Create: `firmware/luckfox/camd/src/h264_sps.h`, `src/h264_sps.c`
- Test: `firmware/luckfox/camd/test/test_h264_sps.c`

**Interfaces:**
- Produces: `CHECK`, `CHECK_EQ`, `CHECK_STR`, `CHECK_MEM`, `RUN`, `TEST_MAIN` (test.h); `annexb_load()`, `annexb_free()`, `nal_ref_t`, `annexb_t`; `sps_info_t`, `int sps_parse(const uint8_t *nal, size_t len, sps_info_t *out)`, `void sps_codec_string(const sps_info_t *s, char out[16])`.

- [ ] **Step 1: Generate the fixture.** It is 4 s of 640×360 at 30 fps: High profile, GOP 30, no B-frames, one slice per frame, SPS/PPS before every IDR, about 160 KB, with 25 frames larger than 1400 bytes so that FU-A gets exercised.

```bash
cd firmware/luckfox/camd && mkdir -p test/fixtures
ffmpeg -v error -f lavfi -i testsrc2=size=640x360:rate=30 -t 4 -c:v libx264 -profile:v high -preset veryfast \
  -crf 34 -g 30 -keyint_min 30 -sc_threshold 0 -bf 0 -x264-params slices=1:repeat-headers=1 -pix_fmt yuv420p \
  -bsf:v h264_mp4toannexb -f h264 -y test/fixtures/testsrc_640x360_30fps_4s.h264
ffprobe -v error -count_frames -show_entries stream=nb_read_frames,width,height,has_b_frames -of csv=p=0 \
  test/fixtures/testsrc_640x360_30fps_4s.h264
```
Expected: `640,360,0,120`

- [ ] **Step 2: Create the harness and Annex-B helper**

`test/test.h`:
```c
/* Minimal test harness: one executable per test file, non-zero exit on failure. */
#pragma once
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int t_run, t_failed;

#define CHECK(cond) do { t_run++; if (!(cond)) { t_failed++; \
    fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); t_run++; \
    if (_a != _b) { t_failed++; \
    fprintf(stderr, "%s:%d: %s == %lld, expected %lld\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define CHECK_STR(a, b) do { const char *_a = (a), *_b = (b); t_run++; \
    if (strcmp(_a, _b) != 0) { t_failed++; \
    fprintf(stderr, "%s:%d: %s == \"%s\", expected \"%s\"\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

#define CHECK_MEM(a, b, n) do { t_run++; if (memcmp((a), (b), (n)) != 0) { t_failed++; \
    fprintf(stderr, "%s:%d: memory %s != %s (%zu bytes)\n", __FILE__, __LINE__, #a, #b, (size_t)(n)); } } while (0)

#define RUN(fn) do { fprintf(stderr, "  %s\n", #fn); fn(); } while (0)

#define TEST_MAIN(body) int t_run = 0, t_failed = 0; \
    int main(void) { body; fprintf(stderr, "%d checks, %d failed\n", t_run, t_failed); return t_failed ? 1 : 0; }
```

`test/annexb.h`:
```c
/* Test helper: load an Annex-B H.264 file and split it into NAL units. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *p;  /* NAL unit incl. header byte, no start code */
    size_t len;
} nal_ref_t;

typedef struct {
    uint8_t *data;     /* whole file */
    size_t size;
    nal_ref_t *nals;
    size_t count;
} annexb_t;

/* Returns 0 on success. Fixture paths are relative to the camd/ directory. */
int annexb_load(const char *path, annexb_t *out);
void annexb_free(annexb_t *a);
```

`test/annexb.c`:
```c
#include "annexb.h"

#include <stdio.h>
#include <stdlib.h>

int annexb_load(const char *path, annexb_t *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    out->data = malloc((size_t)sz);
    out->size = (size_t)sz;
    if (fread(out->data, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);

    size_t cap = 64;
    out->nals = malloc(cap * sizeof *out->nals);
    out->count = 0;
    const uint8_t *d = out->data;
    size_t i = 0, start = (size_t)-1;
    while (i + 3 <= out->size) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (start != (size_t)-1) {
                size_t end = i;
                while (end > start && d[end - 1] == 0) end--;   /* trailing zero of 4-byte start code */
                if (out->count == cap) out->nals = realloc(out->nals, (cap *= 2) * sizeof *out->nals);
                out->nals[out->count++] = (nal_ref_t){ d + start, end - start };
            }
            i += 3;
            start = i;
        } else {
            i++;
        }
    }
    if (start != (size_t)-1 && start < out->size) {
        if (out->count == cap) out->nals = realloc(out->nals, (cap + 1) * sizeof *out->nals);
        out->nals[out->count++] = (nal_ref_t){ d + start, out->size - start };
    }
    return 0;
}

void annexb_free(annexb_t *a) {
    free(a->data);
    free(a->nals);
}
```

- [ ] **Step 3: Write the failing SPS test.** The SPS bytes are the real ones captured from the board's stream.

```c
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
```

- [ ] **Step 4: Run it and see it fail**

Run: `make build/test_h264_sps`
Expected: compile error `h264_sps.h: No such file or directory`

- [ ] **Step 5: Implement**

`src/h264_sps.h`:
```c
/* H.264 sequence parameter set: just what fMP4 and the browser need. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int width, height;            /* display size, cropping applied */
    uint8_t profile_idc;
    uint8_t constraint_flags;     /* the byte after profile_idc */
    uint8_t level_idc;
} sps_info_t;

/* nal: one SPS NAL unit including its 1-byte header (0x67), no start code.
 * Returns 0 on success, -1 if it is not a parseable SPS. */
int sps_parse(const uint8_t *nal, size_t len, sps_info_t *out);

/* MSE/RFC 6381 codec string, e.g. "avc1.641028". out must hold 16 bytes. */
void sps_codec_string(const sps_info_t *s, char out[16]);
```

`src/h264_sps.c`:
```c
#include "h264_sps.h"

#include <stdio.h>

typedef struct {
    const uint8_t *p;
    size_t n;     /* bytes */
    size_t bit;   /* read position */
    int err;
} br_t;

static uint32_t br_u(br_t *b, int k) {
    uint32_t v = 0;
    while (k-- > 0) {
        if (b->bit >= b->n * 8) { b->err = 1; return 0; }
        v = (v << 1) | ((b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1u);
        b->bit++;
    }
    return v;
}

static uint32_t br_ue(br_t *b) {
    int zeros = 0;
    while (!br_u(b, 1)) {
        if (b->err || ++zeros > 31) { b->err = 1; return 0; }
    }
    return ((1u << zeros) - 1) + br_u(b, zeros);
}

static int32_t br_se(br_t *b) {
    uint32_t k = br_ue(b);
    return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
}

static void skip_scaling_list(br_t *b, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; j++) {
        if (next != 0) next = (last + br_se(b) + 256) % 256;
        last = (next == 0) ? last : next;
    }
}

int sps_parse(const uint8_t *nal, size_t len, sps_info_t *out) {
    uint8_t rbsp[512];
    size_t n = 0;
    if (len < 4 || (nal[0] & 0x1f) != 7) return -1;
    /* strip emulation-prevention bytes (00 00 03 -> 00 00) */
    for (size_t i = 1; i < len && n < sizeof rbsp; i++) {
        if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0 && i - 2 >= 1) continue;
        rbsp[n++] = nal[i];
    }
    br_t b = { rbsp, n, 0, 0 };

    out->profile_idc = (uint8_t)br_u(&b, 8);
    out->constraint_flags = (uint8_t)br_u(&b, 8);
    out->level_idc = (uint8_t)br_u(&b, 8);
    br_ue(&b); /* seq_parameter_set_id */

    uint32_t chroma = 1;
    switch (out->profile_idc) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86:
    case 118: case 128: case 138: case 139: case 134: case 135:
        chroma = br_ue(&b);
        if (chroma == 3) br_u(&b, 1);   /* separate_colour_plane_flag */
        br_ue(&b);                      /* bit_depth_luma_minus8 */
        br_ue(&b);                      /* bit_depth_chroma_minus8 */
        br_u(&b, 1);                    /* qpprime_y_zero_transform_bypass_flag */
        if (br_u(&b, 1)) {              /* seq_scaling_matrix_present_flag */
            int lists = (chroma != 3) ? 8 : 12;
            for (int i = 0; i < lists; i++)
                if (br_u(&b, 1)) skip_scaling_list(&b, i < 6 ? 16 : 64);
        }
        break;
    default:
        break;
    }

    br_ue(&b); /* log2_max_frame_num_minus4 */
    uint32_t poc_type = br_ue(&b);
    if (poc_type == 0) {
        br_ue(&b); /* log2_max_pic_order_cnt_lsb_minus4 */
    } else if (poc_type == 1) {
        br_u(&b, 1);
        br_se(&b);
        br_se(&b);
        uint32_t cycle = br_ue(&b);
        for (uint32_t i = 0; i < cycle && !b.err; i++) br_se(&b);
    }
    br_ue(&b);   /* max_num_ref_frames */
    br_u(&b, 1); /* gaps_in_frame_num_value_allowed_flag */
    uint32_t w_mbs = br_ue(&b) + 1;
    uint32_t h_map = br_ue(&b) + 1;
    uint32_t frame_mbs_only = br_u(&b, 1);
    if (!frame_mbs_only) br_u(&b, 1); /* mb_adaptive_frame_field_flag */
    br_u(&b, 1);                      /* direct_8x8_inference_flag */

    int width = (int)(w_mbs * 16);
    int height = (int)((2 - frame_mbs_only) * h_map * 16);
    if (br_u(&b, 1)) { /* frame_cropping_flag */
        uint32_t l = br_ue(&b), r = br_ue(&b), t = br_ue(&b), bo = br_ue(&b);
        int cux = (chroma == 1 || chroma == 2) ? 2 : 1;
        int cuy = ((chroma == 1) ? 2 : 1) * (int)(2 - frame_mbs_only);
        width -= (int)(l + r) * cux;
        height -= (int)(t + bo) * cuy;
    }
    if (b.err || width <= 0 || height <= 0) return -1;
    out->width = width;
    out->height = height;
    return 0;
}

void sps_codec_string(const sps_info_t *s, char out[16]) {
    snprintf(out, 16, "avc1.%02x%02x%02x", s->profile_idc, s->constraint_flags, s->level_idc);
}
```

- [ ] **Step 6: Run and see it pass**

Run: `make test`
Expected: `== build/test_h264_sps` … `9 checks, 0 failed`

- [ ] **Step 7: Commit**

```bash
git add firmware/luckfox/camd/test firmware/luckfox/camd/src/h264_sps.*
git commit -m "feat(camd): test harness, H.264 fixture and SPS parser"
```

---

### Task 3: RTP → H.264 access units

**Files:**
- Create: `firmware/luckfox/camd/src/rtp_h264.h`, `src/rtp_h264.c`
- Test: `firmware/luckfox/camd/test/test_rtp_h264.c`

**Interfaces:**
- Consumes: `annexb_load()` (Task 2, tests only).
- Produces:
  - `au_t {data,len,ts90k,key}`: the AU is AVCC, with 4-byte big-endian NAL lengths. SPS, PPS and AUD are excluded.
  - `h264_params_t {sps,sps_len,pps,pps_len,version}`.
  - `rtp_h264_t`, `RTP_H264_AU_MAX` (1 MiB).
  - `int rtp_h264_init(rtp_h264_t*, au_cb_t, void*)`, `void rtp_h264_free(rtp_h264_t*)`.
  - `int rtp_h264_push(rtp_h264_t*, const uint8_t *pkt, size_t len)`.
  - `void rtp_h264_restart(rtp_h264_t*)`.
  - `void rtp_h264_set_param(rtp_h264_t*, const uint8_t *nal, size_t len)`.
  - Counters `lost_packets` and `dropped_aus`.

Behaviour the test pins down:

- An AU ends on the RTP marker bit, or when the timestamp changes.
- After any loss, frames are dropped until the next IDR.
- At start, nothing is emitted before the first IDR that has SPS+PPS available.
- After a restart, the same holds and no loss is counted.

- [ ] **Step 1: Write the failing test.** It packetizes the fixture the way a camera does (STAP-A for SPS+PPS, FU-A above 1200 bytes, sequence and timestamp wraps) and checks that every frame comes back byte-for-byte.

```c
#include "test.h"
#include "annexb.h"
#include "rtp_h264.h"

#define FIXTURE "test/fixtures/testsrc_640x360_30fps_4s.h264"
#define MTU 1200
#define MAX_FRAMES 200

/* Expected output built from the fixture: one AU per VCL NAL (x264 slices=1). */
typedef struct {
    uint8_t *avcc;
    size_t len;
    int key;
    size_t first_nal, last_nal;   /* NAL index range in the fixture (inclusive) */
} frame_t;

static annexb_t fx;
static frame_t frames[MAX_FRAMES];
static size_t nframes;
static const nal_ref_t *fx_sps, *fx_pps;

static void load_fixture(void) {
    if (annexb_load(FIXTURE, &fx) != 0) { fprintf(stderr, "missing %s\n", FIXTURE); exit(1); }
    size_t first = 0;
    for (size_t i = 0; i < fx.count; i++) {
        int t = fx.nals[i].p[0] & 0x1f;
        if (t == 7 && !fx_sps) fx_sps = &fx.nals[i];
        if (t == 8 && !fx_pps) fx_pps = &fx.nals[i];
        if (t != 1 && t != 5) continue;
        frame_t *f = &frames[nframes++];
        f->first_nal = first;
        f->last_nal = i;
        f->key = (t == 5);
        f->avcc = malloc(fx.size);
        f->len = 0;
        for (size_t k = first; k <= i; k++) {
            int kt = fx.nals[k].p[0] & 0x1f;
            if (kt == 7 || kt == 8 || kt == 9) continue;
            size_t n = fx.nals[k].len;
            uint8_t *o = f->avcc + f->len;
            o[0] = (uint8_t)(n >> 24); o[1] = (uint8_t)(n >> 16); o[2] = (uint8_t)(n >> 8); o[3] = (uint8_t)n;
            memcpy(o + 4, fx.nals[k].p, n);
            f->len += 4 + n;
        }
        first = i + 1;
    }
}

/* ---- packetizer (what a camera does) ---- */
typedef struct { uint8_t b[MTU + 32]; size_t n; } pkt_t;
static pkt_t pkts[20000];
static size_t npkts;
static size_t frame_first_pkt[MAX_FRAMES];
static uint16_t seq0 = 65500;   /* exercise sequence wrap */

static void rtp_header(pkt_t *p, int marker, uint32_t ts) {
    uint16_t seq = (uint16_t)(seq0 + npkts);
    p->b[0] = 0x80; p->b[1] = (uint8_t)((marker << 7) | 96);
    p->b[2] = (uint8_t)(seq >> 8); p->b[3] = (uint8_t)seq;
    p->b[4] = (uint8_t)(ts >> 24); p->b[5] = (uint8_t)(ts >> 16); p->b[6] = (uint8_t)(ts >> 8); p->b[7] = (uint8_t)ts;
    memset(p->b + 8, 0xab, 4);   /* SSRC */
    p->n = 12;
}

static void packetize_all(int with_marker) {
    npkts = 0;
    for (size_t fi = 0; fi < nframes; fi++) {
        frame_t *f = &frames[fi];
        uint32_t ts = 0xfffff000u + (uint32_t)fi * 3000;    /* exercise timestamp wrap */
        frame_first_pkt[fi] = npkts;
        /* collect NALs to send; SPS+PPS go in one STAP-A */
        const nal_ref_t *list[16]; size_t nl = 0;
        const nal_ref_t *sps = NULL, *pps = NULL;
        for (size_t k = f->first_nal; k <= f->last_nal; k++) {
            int t = fx.nals[k].p[0] & 0x1f;
            if (t == 7) sps = &fx.nals[k]; else if (t == 8) pps = &fx.nals[k]; else list[nl++] = &fx.nals[k];
        }
        if (sps && pps) {
            pkt_t *p = &pkts[npkts]; rtp_header(p, 0, ts); npkts++;
            p->b[p->n++] = 24;
            const nal_ref_t *ps[2] = { sps, pps };
            for (int j = 0; j < 2; j++) {
                p->b[p->n++] = (uint8_t)(ps[j]->len >> 8); p->b[p->n++] = (uint8_t)ps[j]->len;
                memcpy(p->b + p->n, ps[j]->p, ps[j]->len); p->n += ps[j]->len;
            }
        }
        for (size_t j = 0; j < nl; j++) {
            const nal_ref_t *nal = list[j];
            int last_nal = (j == nl - 1);
            if (nal->len <= MTU) {
                pkt_t *p = &pkts[npkts]; rtp_header(p, with_marker && last_nal, ts); npkts++;
                memcpy(p->b + p->n, nal->p, nal->len); p->n += nal->len;
            } else {
                size_t off = 1;
                while (off < nal->len) {
                    size_t chunk = nal->len - off > MTU ? MTU : nal->len - off;
                    int start = (off == 1), stop = (off + chunk == nal->len);
                    pkt_t *p = &pkts[npkts]; rtp_header(p, with_marker && last_nal && stop, ts); npkts++;
                    p->b[p->n++] = (uint8_t)((nal->p[0] & 0xe0) | 28);
                    p->b[p->n++] = (uint8_t)((start << 7) | (stop << 6) | (nal->p[0] & 0x1f));
                    memcpy(p->b + p->n, nal->p + off, chunk); p->n += chunk;
                    off += chunk;
                }
            }
        }
    }
}

/* ---- sink ---- */
typedef struct { size_t count; size_t match; size_t keys; uint32_t ts[MAX_FRAMES]; size_t idx[MAX_FRAMES]; } sink_t;

static size_t frame_for_ts(uint32_t ts) { return (size_t)(uint32_t)(ts - 0xfffff000u) / 3000; }

static void on_au(void *ctx, const au_t *au) {
    sink_t *s = ctx;
    size_t fi = frame_for_ts(au->ts90k);
    if (s->count < MAX_FRAMES) { s->ts[s->count] = au->ts90k; s->idx[s->count] = fi; }
    s->count++;
    if (au->key) s->keys++;
    if (fi < nframes && au->len == frames[fi].len && memcmp(au->data, frames[fi].avcc, au->len) == 0 &&
        au->key == frames[fi].key)
        s->match++;
}

static void recovers_every_frame(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    CHECK_EQ(rtp_h264_init(&r, on_au, &s), 0);
    for (size_t i = 0; i < npkts; i++) CHECK_EQ(rtp_h264_push(&r, pkts[i].b, pkts[i].n), 0);
    CHECK_EQ(nframes, 120);
    CHECK_EQ(s.count, 120);
    CHECK_EQ(s.match, 120);
    CHECK_EQ(s.keys, 4);
    CHECK_EQ(r.lost_packets, 0);
    CHECK_EQ(r.params.sps_len, fx_sps->len);
    CHECK_MEM(r.params.sps, fx_sps->p, fx_sps->len);
    CHECK_EQ(r.params.pps_len, fx_pps->len);
    CHECK_MEM(r.params.pps, fx_pps->p, fx_pps->len);
    rtp_h264_free(&r);
}

static void loss_drops_until_next_idr(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    size_t victim = frame_first_pkt[40];          /* frame 40 is a P-frame; IDRs are 0,30,60,90 */
    for (size_t i = 0; i < npkts; i++) if (i != victim) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 100);                       /* 0..39 and 60..119 */
    CHECK_EQ(s.match, 100);
    CHECK_EQ(r.lost_packets, 1);
    CHECK_EQ(s.idx[40], 60);
    rtp_h264_free(&r);
}

static void flushes_on_timestamp_change_without_marker(void) {
    packetize_all(0);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    for (size_t i = 0; i < npkts; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 119);                       /* the last frame is still waiting for its end */
    CHECK_EQ(s.match, 119);
    rtp_h264_free(&r);
}

static void waits_for_idr_when_joining_mid_gop(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    for (size_t i = frame_first_pkt[10]; i < npkts; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 90);                        /* 30..119 */
    CHECK_EQ(s.idx[0], 30);
    rtp_h264_free(&r);
}

static void restart_resyncs_without_counting_loss(void) {
    packetize_all(1);
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    for (size_t i = 0; i < frame_first_pkt[45]; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(s.count, 45);
    rtp_h264_restart(&r);                         /* new RTSP session jumps to frame 70 */
    for (size_t i = frame_first_pkt[70]; i < npkts; i++) rtp_h264_push(&r, pkts[i].b, pkts[i].n);
    CHECK_EQ(r.lost_packets, 0);
    CHECK_EQ(s.count, 45 + 30);                   /* resumes at IDR 90 */
    CHECK_EQ(s.idx[45], 90);
    rtp_h264_free(&r);
}

static void rejects_garbage(void) {
    rtp_h264_t r; sink_t s = { 0 };
    rtp_h264_init(&r, on_au, &s);
    uint8_t short_pkt[5] = { 0x80, 96, 0, 1, 0 };
    CHECK_EQ(rtp_h264_push(&r, short_pkt, sizeof short_pkt), -1);
    uint8_t bad_stap[15] = { 0x80, 96, 0, 1, 0, 0, 0, 0, 1, 2, 3, 4, 24, 0x10, 0x00 };
    CHECK_EQ(rtp_h264_push(&r, bad_stap, sizeof bad_stap), -1);
    rtp_h264_free(&r);
}

TEST_MAIN(load_fixture(); RUN(recovers_every_frame); RUN(loss_drops_until_next_idr);
          RUN(flushes_on_timestamp_change_without_marker); RUN(waits_for_idr_when_joining_mid_gop);
          RUN(restart_resyncs_without_counting_loss); RUN(rejects_garbage);
          for (size_t i = 0; i < nframes; i++) free(frames[i].avcc); annexb_free(&fx))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_rtp_h264`
Expected: compile error `rtp_h264.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/rtp_h264.h`:
```c
/* RTP (RFC 6184) -> H.264 access units.
 *
 * An access unit (one frame) is emitted as AVCC: every NAL prefixed by a 4-byte
 * big-endian length. SPS/PPS/AUD are not put in the AU; SPS/PPS are kept in
 * `params` for the fMP4 init segment. Packet loss drops frames until the next IDR.
 * The source (rkipc) produces no B-frames, so the RTP timestamp is both pts and dts. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *data;   /* AVCC-formatted NAL units */
    size_t len;
    uint32_t ts90k;        /* RTP timestamp, 90 kHz, wraps */
    int key;               /* contains an IDR slice */
} au_t;

typedef struct {
    uint8_t sps[256];
    size_t sps_len;
    uint8_t pps[64];
    size_t pps_len;
    uint32_t version;      /* incremented whenever SPS or PPS bytes change */
} h264_params_t;

typedef void (*au_cb_t)(void *ctx, const au_t *au);

#define RTP_H264_AU_MAX (1024 * 1024)

typedef struct {
    au_cb_t cb;
    void *ctx;
    uint8_t *buf;          /* RTP_H264_AU_MAX bytes */
    size_t len;
    size_t fu_start;       /* offset of the FU-A NAL being assembled (its length prefix) */
    int in_fu;
    int key;
    uint32_t ts;
    int have_ts;
    uint16_t next_seq;
    int have_seq;
    int drop_until_idr;    /* set after loss; cleared by the next IDR */
    int au_broken;         /* current AU lost a packet or overflowed */
    h264_params_t params;
    uint64_t lost_packets;
    uint64_t dropped_aus;
} rtp_h264_t;

int rtp_h264_init(rtp_h264_t *r, au_cb_t cb, void *ctx);   /* 0 ok, -1 out of memory */
void rtp_h264_free(rtp_h264_t *r);

/* pkt: a whole RTP packet (12-byte header onwards). Returns 0, or -1 if malformed. */
int rtp_h264_push(rtp_h264_t *r, const uint8_t *pkt, size_t len);

/* The RTP session restarted (new sequence/timestamp base): forget the partial frame and
 * wait for the next IDR. Parameter sets are kept. */
void rtp_h264_restart(rtp_h264_t *r);

/* Store a parameter set from outside RTP (e.g. SDP sprop-parameter-sets). */
void rtp_h264_set_param(rtp_h264_t *r, const uint8_t *nal, size_t len);
```

`src/rtp_h264.c`:
```c
#include "rtp_h264.h"

#include <stdlib.h>
#include <string.h>

int rtp_h264_init(rtp_h264_t *r, au_cb_t cb, void *ctx) {
    memset(r, 0, sizeof *r);
    r->cb = cb;
    r->ctx = ctx;
    r->buf = malloc(RTP_H264_AU_MAX);
    r->drop_until_idr = 1;   /* never start mid-GOP */
    return r->buf ? 0 : -1;
}

void rtp_h264_free(rtp_h264_t *r) {
    free(r->buf);
    r->buf = NULL;
}

void rtp_h264_set_param(rtp_h264_t *r, const uint8_t *nal, size_t len) {
    int type = nal[0] & 0x1f;
    if (type == 7 && len <= sizeof r->params.sps) {
        if (len != r->params.sps_len || memcmp(r->params.sps, nal, len) != 0) {
            memcpy(r->params.sps, nal, len);
            r->params.sps_len = len;
            r->params.version++;
        }
    } else if (type == 8 && len <= sizeof r->params.pps) {
        if (len != r->params.pps_len || memcmp(r->params.pps, nal, len) != 0) {
            memcpy(r->params.pps, nal, len);
            r->params.pps_len = len;
            r->params.version++;
        }
    }
}

static void reset_au(rtp_h264_t *r) {
    r->len = 0;
    r->key = 0;
    r->in_fu = 0;
    r->au_broken = 0;
}

void rtp_h264_restart(rtp_h264_t *r) {
    reset_au(r);
    r->have_seq = 0;
    r->have_ts = 0;
    r->drop_until_idr = 1;
}

static void flush_au(rtp_h264_t *r) {
    if (r->in_fu) r->au_broken = 1;   /* a fragmented NAL never got its end */
    if (r->len > 0 && !r->au_broken) {
        if (r->drop_until_idr && r->key && r->params.sps_len && r->params.pps_len)
            r->drop_until_idr = 0;
        if (!r->drop_until_idr) {
            au_t au = { r->buf, r->len, r->ts, r->key };
            r->cb(r->ctx, &au);
        } else {
            r->dropped_aus++;
        }
    } else if (r->len > 0) {
        r->dropped_aus++;
    }
    reset_au(r);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

/* Append one complete NAL to the current AU (or into params). */
static void add_nal(rtp_h264_t *r, const uint8_t *nal, size_t len) {
    if (len == 0) return;
    int type = nal[0] & 0x1f;
    if (type == 7 || type == 8) { rtp_h264_set_param(r, nal, len); return; }
    if (type == 9) return;  /* access unit delimiter */
    if (r->len + 4 + len > RTP_H264_AU_MAX) { r->au_broken = 1; return; }
    put_be32(r->buf + r->len, (uint32_t)len);
    memcpy(r->buf + r->len + 4, nal, len);
    r->len += 4 + len;
    if (type == 5) r->key = 1;
}

int rtp_h264_push(rtp_h264_t *r, const uint8_t *pkt, size_t len) {
    if (len < 12 || (pkt[0] >> 6) != 2) return -1;
    size_t hdr = 12 + (size_t)(pkt[0] & 0x0f) * 4;
    if (pkt[0] & 0x10) {                       /* header extension */
        if (len < hdr + 4) return -1;
        hdr += 4 + (size_t)((pkt[hdr + 2] << 8) | pkt[hdr + 3]) * 4;
    }
    size_t end = len;
    if (pkt[0] & 0x20) {                       /* padding */
        if (pkt[len - 1] > len - hdr) return -1;
        end -= pkt[len - 1];
    }
    if (hdr >= end) return -1;

    int marker = pkt[1] >> 7;
    uint16_t seq = (uint16_t)((pkt[2] << 8) | pkt[3]);
    uint32_t ts = ((uint32_t)pkt[4] << 24) | ((uint32_t)pkt[5] << 16) | ((uint32_t)pkt[6] << 8) | pkt[7];

    int lost = r->have_seq && seq != r->next_seq;
    if (lost) {
        r->lost_packets += (uint16_t)(seq - r->next_seq);
        r->au_broken = 1;          /* the frame being built is incomplete */
        r->drop_until_idr = 1;     /* later P-frames reference what was lost */
    }
    r->next_seq = (uint16_t)(seq + 1);
    r->have_seq = 1;

    if (r->have_ts && ts != r->ts) {
        flush_au(r);               /* previous frame ended without a marker */
        r->au_broken = lost;       /* the lost packet may have been this frame's first */
    }
    r->ts = ts;
    r->have_ts = 1;

    const uint8_t *p = pkt + hdr;
    size_t n = end - hdr;
    int type = p[0] & 0x1f;

    if (type >= 1 && type <= 23) {
        add_nal(r, p, n);
    } else if (type == 24) {                   /* STAP-A */
        size_t i = 1;
        while (i + 2 <= n) {
            size_t sz = (size_t)((p[i] << 8) | p[i + 1]);
            i += 2;
            if (sz == 0 || i + sz > n) return -1;
            add_nal(r, p + i, sz);
            i += sz;
        }
    } else if (type == 28) {                   /* FU-A */
        if (n < 2) return -1;
        int start = p[1] >> 7, stop = (p[1] >> 6) & 1;
        uint8_t nal_hdr = (uint8_t)((p[0] & 0xe0) | (p[1] & 0x1f));
        if (start) {
            if (r->len + 5 > RTP_H264_AU_MAX) { r->au_broken = 1; return 0; }
            r->fu_start = r->len;
            r->buf[r->len + 4] = nal_hdr;
            r->len += 5;
            r->in_fu = 1;
        } else if (!r->in_fu) {
            r->au_broken = 1;                  /* middle of a fragment we never saw start */
            return 0;
        }
        if (r->len + (n - 2) > RTP_H264_AU_MAX) { r->au_broken = 1; r->in_fu = 0; return 0; }
        memcpy(r->buf + r->len, p + 2, n - 2);
        r->len += n - 2;
        if (stop) {
            size_t nal_len = r->len - r->fu_start - 4;
            uint8_t *nal = r->buf + r->fu_start + 4;
            int t = nal[0] & 0x1f;
            r->in_fu = 0;
            if (t == 7 || t == 8 || t == 9) {  /* parameter set / AUD: not part of the AU */
                if (t != 9) rtp_h264_set_param(r, nal, nal_len);
                r->len = r->fu_start;
            } else {
                put_be32(r->buf + r->fu_start, (uint32_t)nal_len);
                if (t == 5) r->key = 1;
            }
        }
    } else {
        return -1;                             /* STAP-B, MTAP, FU-B: not used by rkipc */
    }

    if (marker) flush_au(r);
    return 0;
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `== build/test_rtp_h264` … `0 failed`. It was 218 checks with the reference fixture; the count follows the fixture's packet count, so it can differ slightly with another x264 build.

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/rtp_h264.* firmware/luckfox/camd/test/test_rtp_h264.c
git commit -m "feat(camd): RTP H.264 depacketizer with loss recovery"
```

---

### Task 4: fMP4 writer (init segment, fragments, joinable parts)

**Files:**
- Create: `firmware/luckfox/camd/src/fmp4.h`, `src/fmp4.c`
- Test: `firmware/luckfox/camd/test/test_fmp4.c`

**Interfaces:**
- Consumes: `h264_params_t` (Task 3), `sps_parse()` (Task 2).
- Produces:
  - `fmp4_sample_t {data,len,duration,key}`.
  - `size_t fmp4_init_segment(uint8_t *out, size_t cap, const h264_params_t *p)`.
  - `size_t fmp4_fragment_size(const fmp4_sample_t*, size_t n)`.
  - `size_t fmp4_fragment(uint8_t *out, size_t cap, uint32_t seq, uint64_t base_dts, const fmp4_sample_t*, size_t n)`.
  - `uint32_t fmp4_ts_delta(uint32_t prev, uint32_t ts)`.
  - `FMP4_TIMESCALE` (90000), `FMP4_DEFAULT_DURATION` (3000).

The test uses **ffprobe/ffmpeg as the oracle**:

- A single file must have 120 frames, 640×360, 4.000 s, and no decode errors.
- Part 2 of a two-part recording must play on its own.
- Part 1 followed by part 2 minus its init segment must play as one 120-frame, 4.000 s stream (spec §5.3).

- [ ] **Step 1: Write the failing test**

```c
#include "test.h"
#include "annexb.h"
#include "fmp4.h"

#define FIXTURE "test/fixtures/testsrc_640x360_30fps_4s.h264"

static annexb_t fx;
static h264_params_t params;
static fmp4_sample_t samples[200];
static uint8_t *sample_buf[200];
static size_t nsamples;

static void load(void) {
    if (annexb_load(FIXTURE, &fx) != 0) { fprintf(stderr, "missing %s\n", FIXTURE); exit(1); }
    uint8_t *cur = malloc(fx.size); size_t cur_len = 0;
    for (size_t i = 0; i < fx.count; i++) {
        const nal_ref_t *n = &fx.nals[i];
        int t = n->p[0] & 0x1f;
        if (t == 7 && !params.sps_len) { memcpy(params.sps, n->p, n->len); params.sps_len = n->len; continue; }
        if (t == 8 && !params.pps_len) { memcpy(params.pps, n->p, n->len); params.pps_len = n->len; continue; }
        if (t == 7 || t == 8 || t == 9) continue;
        uint8_t *o = cur + cur_len;
        o[0] = (uint8_t)(n->len >> 24); o[1] = (uint8_t)(n->len >> 16); o[2] = (uint8_t)(n->len >> 8); o[3] = (uint8_t)n->len;
        memcpy(o + 4, n->p, n->len);
        cur_len += 4 + n->len;
        if (t == 1 || t == 5) {
            sample_buf[nsamples] = cur;
            samples[nsamples] = (fmp4_sample_t){ cur, cur_len, FMP4_DEFAULT_DURATION, t == 5 };
            nsamples++;
            cur = malloc(fx.size); cur_len = 0;
        }
    }
    free(cur);
}

/* Write frames [from, to) as fragments of one GOP each, continuing seq/dts. */
static size_t write_part(uint8_t *out, size_t cap, size_t from, size_t to, uint32_t *seq, uint64_t *dts,
                         size_t *init_len) {
    size_t len = fmp4_init_segment(out, cap, &params);
    *init_len = len;
    size_t i = from;
    while (i < to) {
        size_t j = i + 1;
        while (j < to && !samples[j].key) j++;
        size_t n = fmp4_fragment(out + len, cap - len, (*seq)++, *dts, &samples[i], j - i);
        if (n == 0) return 0;
        len += n;
        for (size_t k = i; k < j; k++) *dts += samples[k].duration;
        i = j;
    }
    return len;
}

static void save(const char *path, const uint8_t *p, size_t n) {
    FILE *f = fopen(path, "wb"); fwrite(p, 1, n, f); fclose(f);
}

/* Runs ffprobe; fills frames, width, height, duration_ms. Returns 0 if ffprobe ran. */
static int probe(const char *path, long *frames, long *w, long *h, long *dur_ms) {
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "ffprobe -v error -count_frames -select_streams v:0 "
             "-show_entries stream=nb_read_frames,width,height:format=duration -of default=nw=1 %s", path);
    FILE *p = popen(cmd, "r");
    if (!p) return -1;
    char line[256];
    *frames = *w = *h = *dur_ms = -1;
    while (fgets(line, sizeof line, p)) {
        if (!strncmp(line, "nb_read_frames=", 15)) *frames = atol(line + 15);
        else if (!strncmp(line, "width=", 6)) *w = atol(line + 6);
        else if (!strncmp(line, "height=", 7)) *h = atol(line + 7);
        else if (!strncmp(line, "duration=", 9)) *dur_ms = (long)(atof(line + 9) * 1000 + 0.5);
    }
    return pclose(p) == 0 ? 0 : -1;
}

/* ffmpeg full decode; returns number of bytes ffmpeg printed (0 = clean). */
static long decode_errors(const char *path) {
    char cmd[512];
    snprintf(cmd, sizeof cmd, "ffmpeg -nostdin -v error -i %s -f null - 2>&1", path);
    FILE *p = popen(cmd, "r");
    long n = 0; int c;
    while ((c = fgetc(p)) != EOF) { n++; fputc(c, stderr); }
    pclose(p);
    return n;
}

static void init_segment_rejects_missing_params(void) {
    uint8_t buf[1024];
    h264_params_t empty = { 0 };
    CHECK_EQ(fmp4_init_segment(buf, sizeof buf, &empty), 0);
    CHECK_EQ(fmp4_init_segment(buf, 100, &params), 0);   /* cap too small */
}

static void single_file_plays(void) {
    size_t cap = fx.size * 2;
    uint8_t *buf = malloc(cap);
    uint32_t seq = 1; uint64_t dts = 0; size_t init_len;
    size_t len = write_part(buf, cap, 0, nsamples, &seq, &dts, &init_len);
    CHECK(len > 0);
    save("build/fmp4_single.mp4", buf, len);
    long frames, w, h, dur;
    CHECK_EQ(probe("build/fmp4_single.mp4", &frames, &w, &h, &dur), 0);
    CHECK_EQ(frames, 120);
    CHECK_EQ(w, 640);
    CHECK_EQ(h, 360);
    CHECK_EQ(dur, 4000);
    CHECK_EQ(decode_errors("build/fmp4_single.mp4"), 0);
    free(buf);
}

static void parts_concatenate_into_one_stream(void) {
    size_t cap = fx.size * 2;
    uint8_t *a = malloc(cap), *b = malloc(cap);
    uint32_t seq = 1; uint64_t dts = 0; size_t init_a, init_b;
    size_t la = write_part(a, cap, 0, 60, &seq, &dts, &init_a);
    size_t lb = write_part(b, cap, 60, nsamples, &seq, &dts, &init_b);
    CHECK_EQ(init_a, init_b);
    CHECK_MEM(a, b, init_a);                          /* identical init segments */
    save("build/fmp4_part2.mp4", b, lb);
    long frames, w, h, dur;
    probe("build/fmp4_part2.mp4", &frames, &w, &h, &dur);
    CHECK_EQ(frames, 60);                             /* a later part plays on its own */
    CHECK_EQ(decode_errors("build/fmp4_part2.mp4"), 0);

    memcpy(a + la, b + init_b, lb - init_b);          /* "download all": part 2 minus its init */
    save("build/fmp4_concat.mp4", a, la + lb - init_b);
    probe("build/fmp4_concat.mp4", &frames, &w, &h, &dur);
    CHECK_EQ(frames, 120);
    CHECK_EQ(dur, 4000);
    CHECK_EQ(decode_errors("build/fmp4_concat.mp4"), 0);
    free(a); free(b);
}

static void fragment_size_is_exact(void) {
    size_t need = fmp4_fragment_size(samples, 30);
    uint8_t *buf = malloc(need);
    CHECK_EQ(fmp4_fragment(buf, need, 1, 0, samples, 30), need);
    CHECK_EQ(fmp4_fragment(buf, need - 1, 1, 0, samples, 30), 0);
    free(buf);
}

static void ts_delta_handles_wrap_and_jumps(void) {
    CHECK_EQ(fmp4_ts_delta(1000, 4000), 3000);
    CHECK_EQ(fmp4_ts_delta(0xffffff00u, 0x00000b00u), 3072);   /* 32-bit wrap */
    CHECK_EQ(fmp4_ts_delta(5000, 5000), FMP4_DEFAULT_DURATION);
    CHECK_EQ(fmp4_ts_delta(5000, 4000), FMP4_DEFAULT_DURATION); /* backwards */
    CHECK_EQ(fmp4_ts_delta(0, 11 * 90000), FMP4_DEFAULT_DURATION);
}

TEST_MAIN(load(); RUN(init_segment_rejects_missing_params); RUN(single_file_plays);
          RUN(parts_concatenate_into_one_stream); RUN(fragment_size_is_exact); RUN(ts_delta_handles_wrap_and_jumps);
          for (size_t i = 0; i < nsamples; i++) free(sample_buf[i]); annexb_free(&fx))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_fmp4`
Expected: compile error `fmp4.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/fmp4.h`:
```c
/* Fragmented MP4 (ISO BMFF) writer for one H.264 video track, timescale 90 kHz.
 *
 * Pure functions: callers own the buffers, sequence numbers and decode times.
 * Keeping seq and base_dts continuous across files is what lets parts of one
 * recording session be joined by simple concatenation (spec §5.3). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "rtp_h264.h"

#define FMP4_TIMESCALE 90000u
#define FMP4_DEFAULT_DURATION 3000u   /* 30 fps, used when a duration is unknown */

typedef struct {
    const uint8_t *data;   /* AVCC sample (length-prefixed NALs) */
    size_t len;
    uint32_t duration;     /* 90 kHz ticks */
    int key;
} fmp4_sample_t;

/* ftyp + moov. Returns bytes written, 0 if SPS/PPS missing or unparseable or cap too small. */
size_t fmp4_init_segment(uint8_t *out, size_t cap, const h264_params_t *p);

/* Exact size fmp4_fragment() will need. */
size_t fmp4_fragment_size(const fmp4_sample_t *s, size_t n);

/* moof + mdat for n samples starting at base_dts. Returns bytes written, 0 if cap too small. */
size_t fmp4_fragment(uint8_t *out, size_t cap, uint32_t seq, uint64_t base_dts,
                     const fmp4_sample_t *s, size_t n);

/* Duration between two 32-bit RTP timestamps. Falls back to FMP4_DEFAULT_DURATION when
 * the step is zero, backwards, or longer than 10 s (stream restart). */
uint32_t fmp4_ts_delta(uint32_t prev_ts, uint32_t ts);
```

`src/fmp4.c`:
```c
#include "fmp4.h"

#include <string.h>

#include "h264_sps.h"

typedef struct {
    uint8_t *p;
    size_t cap, len;
    int overflow;
} bw_t;

static void put(bw_t *w, const void *src, size_t n) {
    if (w->overflow || w->len + n > w->cap) { w->overflow = 1; return; }
    memcpy(w->p + w->len, src, n);
    w->len += n;
}
static void u8(bw_t *w, uint8_t v) { put(w, &v, 1); }
static void u16(bw_t *w, uint16_t v) { uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)v }; put(w, b, 2); }
static void u32(bw_t *w, uint32_t v) {
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    put(w, b, 4);
}
static void u64(bw_t *w, uint64_t v) { u32(w, (uint32_t)(v >> 32)); u32(w, (uint32_t)v); }
static void zeros(bw_t *w, size_t n) { while (n--) u8(w, 0); }

static size_t box(bw_t *w, const char type[4]) {
    size_t at = w->len;
    u32(w, 0);
    put(w, type, 4);
    return at;
}
static size_t fullbox(bw_t *w, const char type[4], uint8_t version, uint32_t flags) {
    size_t at = box(w, type);
    u32(w, ((uint32_t)version << 24) | (flags & 0xffffff));
    return at;
}
static void end(bw_t *w, size_t at) {
    if (w->overflow) return;
    uint32_t sz = (uint32_t)(w->len - at);
    w->p[at] = (uint8_t)(sz >> 24); w->p[at + 1] = (uint8_t)(sz >> 16);
    w->p[at + 2] = (uint8_t)(sz >> 8); w->p[at + 3] = (uint8_t)sz;
}
static void matrix(bw_t *w) {
    static const uint32_t m[9] = { 0x00010000, 0, 0, 0, 0x00010000, 0, 0, 0, 0x40000000 };
    for (int i = 0; i < 9; i++) u32(w, m[i]);
}

size_t fmp4_init_segment(uint8_t *out, size_t cap, const h264_params_t *p) {
    sps_info_t si;
    if (!p->sps_len || !p->pps_len || sps_parse(p->sps, p->sps_len, &si) != 0) return 0;
    bw_t w = { out, cap, 0, 0 };

    size_t ftyp = box(&w, "ftyp");
    put(&w, "isom", 4); u32(&w, 0x200);
    put(&w, "isomiso6avc1mp41", 16);
    end(&w, ftyp);

    size_t moov = box(&w, "moov");
    size_t mvhd = fullbox(&w, "mvhd", 0, 0);
    u32(&w, 0); u32(&w, 0); u32(&w, 1000); u32(&w, 0);    /* times, timescale, duration */
    u32(&w, 0x00010000); u16(&w, 0x0100); zeros(&w, 10);   /* rate, volume, reserved */
    matrix(&w); zeros(&w, 24); u32(&w, 2);                 /* pre_defined, next_track_ID */
    end(&w, mvhd);

    size_t trak = box(&w, "trak");
    size_t tkhd = fullbox(&w, "tkhd", 0, 3);               /* enabled | in_movie */
    u32(&w, 0); u32(&w, 0); u32(&w, 1); u32(&w, 0); u32(&w, 0);
    zeros(&w, 8); u16(&w, 0); u16(&w, 0); u16(&w, 0); u16(&w, 0);
    matrix(&w);
    u32(&w, (uint32_t)si.width << 16); u32(&w, (uint32_t)si.height << 16);
    end(&w, tkhd);

    size_t mdia = box(&w, "mdia");
    size_t mdhd = fullbox(&w, "mdhd", 0, 0);
    u32(&w, 0); u32(&w, 0); u32(&w, FMP4_TIMESCALE); u32(&w, 0);
    u16(&w, 0x55c4); u16(&w, 0);                           /* language "und" */
    end(&w, mdhd);
    size_t hdlr = fullbox(&w, "hdlr", 0, 0);
    u32(&w, 0); put(&w, "vide", 4); zeros(&w, 12); put(&w, "VideoHandler", 13);
    end(&w, hdlr);

    size_t minf = box(&w, "minf");
    size_t vmhd = fullbox(&w, "vmhd", 0, 1);
    zeros(&w, 8);
    end(&w, vmhd);
    size_t dinf = box(&w, "dinf");
    size_t dref = fullbox(&w, "dref", 0, 0);
    u32(&w, 1);
    size_t url = fullbox(&w, "url ", 0, 1);                /* self-contained */
    end(&w, url);
    end(&w, dref);
    end(&w, dinf);

    size_t stbl = box(&w, "stbl");
    size_t stsd = fullbox(&w, "stsd", 0, 0);
    u32(&w, 1);
    size_t avc1 = box(&w, "avc1");
    zeros(&w, 6); u16(&w, 1);                              /* reserved, data_reference_index */
    zeros(&w, 16);                                         /* pre_defined, reserved */
    u16(&w, (uint16_t)si.width); u16(&w, (uint16_t)si.height);
    u32(&w, 0x00480000); u32(&w, 0x00480000); u32(&w, 0);  /* 72 dpi, reserved */
    u16(&w, 1); zeros(&w, 32); u16(&w, 0x0018); u16(&w, 0xffff);
    size_t avcc = box(&w, "avcC");
    u8(&w, 1); u8(&w, p->sps[1]); u8(&w, p->sps[2]); u8(&w, p->sps[3]);
    u8(&w, 0xff);                                          /* 4-byte NAL lengths */
    u8(&w, 0xe1); u16(&w, (uint16_t)p->sps_len); put(&w, p->sps, p->sps_len);
    u8(&w, 1);    u16(&w, (uint16_t)p->pps_len); put(&w, p->pps, p->pps_len);
    end(&w, avcc);
    end(&w, avc1);
    end(&w, stsd);
    size_t stts = fullbox(&w, "stts", 0, 0); u32(&w, 0); end(&w, stts);
    size_t stsc = fullbox(&w, "stsc", 0, 0); u32(&w, 0); end(&w, stsc);
    size_t stsz = fullbox(&w, "stsz", 0, 0); u32(&w, 0); u32(&w, 0); end(&w, stsz);
    size_t stco = fullbox(&w, "stco", 0, 0); u32(&w, 0); end(&w, stco);
    end(&w, stbl);
    end(&w, minf);
    end(&w, mdia);
    end(&w, trak);

    size_t mvex = box(&w, "mvex");
    size_t trex = fullbox(&w, "trex", 0, 0);
    u32(&w, 1); u32(&w, 1); u32(&w, 0); u32(&w, 0); u32(&w, 0);
    end(&w, trex);
    end(&w, mvex);
    end(&w, moov);

    return w.overflow ? 0 : w.len;
}

/* moof = 8 + mfhd 16 + traf(8 + tfhd 16 + tfdt 20 + trun 20 + 12n) ; mdat = 8 + data */
static size_t moof_size(size_t n) { return 8 + 16 + 8 + 16 + 20 + 20 + 12 * n; }

size_t fmp4_fragment_size(const fmp4_sample_t *s, size_t n) {
    size_t data = 0;
    for (size_t i = 0; i < n; i++) data += s[i].len;
    return moof_size(n) + 8 + data;
}

size_t fmp4_fragment(uint8_t *out, size_t cap, uint32_t seq, uint64_t base_dts,
                     const fmp4_sample_t *s, size_t n) {
    bw_t w = { out, cap, 0, 0 };
    if (n == 0 || fmp4_fragment_size(s, n) > cap) return 0;

    size_t moof = box(&w, "moof");
    size_t mfhd = fullbox(&w, "mfhd", 0, 0); u32(&w, seq); end(&w, mfhd);
    size_t traf = box(&w, "traf");
    size_t tfhd = fullbox(&w, "tfhd", 0, 0x020000); u32(&w, 1); end(&w, tfhd);   /* default-base-is-moof */
    size_t tfdt = fullbox(&w, "tfdt", 1, 0); u64(&w, base_dts); end(&w, tfdt);
    size_t trun = fullbox(&w, "trun", 0, 0x000701);   /* data-offset, duration, size, flags */
    u32(&w, (uint32_t)n);
    u32(&w, (uint32_t)(moof_size(n) + 8));            /* first sample right after the mdat header */
    for (size_t i = 0; i < n; i++) {
        u32(&w, s[i].duration);
        u32(&w, (uint32_t)s[i].len);
        u32(&w, s[i].key ? 0x02000000u : 0x01010000u);   /* sync / non-sync, depends-on */
    }
    end(&w, trun);
    end(&w, traf);
    end(&w, moof);

    size_t mdat = box(&w, "mdat");
    for (size_t i = 0; i < n; i++) put(&w, s[i].data, s[i].len);
    end(&w, mdat);
    return w.overflow ? 0 : w.len;
}

uint32_t fmp4_ts_delta(uint32_t prev_ts, uint32_t ts) {
    uint32_t d = ts - prev_ts;
    if (d == 0 || d > 10u * FMP4_TIMESCALE) return FMP4_DEFAULT_DURATION;
    return d;
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `== build/test_fmp4` … `23 checks, 0 failed`. ffmpeg prints nothing. Output files are in `build/fmp4_*.mp4`, and you can open them in a player.

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/fmp4.* firmware/luckfox/camd/test/test_fmp4.c
git commit -m "feat(camd): fMP4 writer; parts of a session concatenate into one stream"
```

---

### Task 5: Configuration

**Files:**
- Create: `firmware/luckfox/camd/src/config.h`, `src/config.c`
- Test: `firmware/luckfox/camd/test/test_config.c`

**Interfaces:**
- Produces:
  - `cfg_t {rtsp_url, http_port, web_dir, rec_dir, segment_sec, min_free_mb, max_used_mb}`.
  - `void cfg_defaults(cfg_t*)`.
  - `int cfg_set(cfg_t*, const char *kv)`.
  - `int cfg_parse(cfg_t*, const char *text)`, which returns the bad line number.
  - `int cfg_load(cfg_t*, const char *path)`. A missing file returns 0.
  - Defaults are those of spec §8.3: `rec_dir=/rec`, `max_used_mb=4500`.

- [ ] **Step 1: Write the failing test**

```c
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

static void missing_file_keeps_defaults(void) {
    cfg_t c;
    cfg_defaults(&c);
    CHECK_EQ(cfg_load(&c, "/nonexistent/camd.conf"), 0);
    CHECK_EQ(c.http_port, 80);
}

TEST_MAIN(RUN(defaults_match_spec); RUN(parses_file_text); RUN(reports_bad_line); RUN(missing_file_keeps_defaults))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_config`
Expected: compile error `config.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/config.h`:
```c
/* camd configuration: key=value lines in /userdata/camd.conf, overridable on the command line. */
#pragma once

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
```

`src/config.c`:
```c
#include "config.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void cfg_defaults(cfg_t *c) {
    memset(c, 0, sizeof *c);
    snprintf(c->rtsp_url, sizeof c->rtsp_url, "rtsp://127.0.0.1:554/live/0");
    c->http_port = 80;
    snprintf(c->rec_dir, sizeof c->rec_dir, "/rec");
    c->segment_sec = 300;
    c->min_free_mb = 200;
    c->max_used_mb = 4500;
}

static int set_int(int *dst, const char *v, int lo, int hi) {
    char *end;
    long n = strtol(v, &end, 10);
    if (*v == '\0' || *end != '\0' || n < lo || n > hi) return -1;
    *dst = (int)n;
    return 0;
}

static int set_str(char *dst, size_t cap, const char *v) {
    if (strlen(v) >= cap) return -1;
    strcpy(dst, v);
    return 0;
}

int cfg_set(cfg_t *c, const char *kv) {
    const char *eq = strchr(kv, '=');
    if (!eq) return -1;
    size_t klen = (size_t)(eq - kv);
    const char *v = eq + 1;
#define KEY(name) (klen == sizeof(name) - 1 && strncmp(kv, name, klen) == 0)
    if (KEY("rtsp_url")) return set_str(c->rtsp_url, sizeof c->rtsp_url, v);
    if (KEY("http_port")) return set_int(&c->http_port, v, 1, 65535);
    if (KEY("web_dir")) return set_str(c->web_dir, sizeof c->web_dir, v);
    if (KEY("rec_dir")) return set_str(c->rec_dir, sizeof c->rec_dir, v);
    if (KEY("segment_sec")) return set_int(&c->segment_sec, v, 10, 3600);
    if (KEY("min_free_mb")) return set_int(&c->min_free_mb, v, 0, 1 << 20);
    if (KEY("max_used_mb")) return set_int(&c->max_used_mb, v, 1, 1 << 20);
#undef KEY
    return -1;
}

int cfg_parse(cfg_t *c, const char *text) {
    int lineno = 0;
    const char *p = text;
    while (*p) {
        lineno++;
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        char line[600];
        if (n >= sizeof line) return lineno;
        memcpy(line, p, n);
        line[n] = '\0';
        /* trim */
        char *s = line, *e = line + n;
        while (*s && isspace((unsigned char)*s)) s++;
        while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
        if (*s && *s != '#' && cfg_set(c, s) != 0) return lineno;
        p = nl ? nl + 1 : p + n;
    }
    return 0;
}

int cfg_load(cfg_t *c, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    return cfg_parse(c, buf);
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `== build/test_config` … `16 checks, 0 failed`

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/config.* firmware/luckfox/camd/test/test_config.c
git commit -m "feat(camd): key=value configuration with spec defaults"
```

---

### Task 6: WebSocket primitives (SHA-1, base64, frames)

**Files:**
- Create: `firmware/luckfox/camd/src/ws.h`, `src/ws.c`
- Test: `firmware/luckfox/camd/test/test_ws.c`

**Interfaces:**
- Produces:
  - `WS_TEXT`, `WS_BINARY`, `WS_CLOSE`, `WS_PING`, `WS_PONG`, `WS_MAX_CLIENT_PAYLOAD` (4096).
  - `void sha1(const uint8_t*, size_t, uint8_t[20])`.
  - `size_t base64_encode(const uint8_t*, size_t, char*, size_t)`.
  - `long base64_decode(const char*, size_t, uint8_t*, size_t)`.
  - `void ws_accept_key(const char *key, char out[29])`.
  - `size_t ws_frame_header(uint8_t out[10], int opcode, uint64_t len)`.
  - `ws_frame_t`, `long ws_parse_frame(uint8_t *buf, size_t len, ws_frame_t *f)`, which unmasks in place.

- [ ] **Step 1: Write the failing test.** It uses the FIPS 180 SHA-1 vectors and the RFC 6455 examples.

```c
#include "test.h"
#include "ws.h"

static void hex(const uint8_t *d, size_t n, char *out) {
    for (size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static void sha1_known_vectors(void) {
    uint8_t d[20]; char h[41];
    sha1((const uint8_t *)"abc", 3, d); hex(d, 20, h);
    CHECK_STR(h, "a9993e364706816aba3e25717850c26c9cd0d89d");
    sha1((const uint8_t *)"", 0, d); hex(d, 20, h);
    CHECK_STR(h, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    const char *two_blocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";  /* 56 bytes: padding spills */
    sha1((const uint8_t *)two_blocks, strlen(two_blocks), d); hex(d, 20, h);
    CHECK_STR(h, "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
}

static void base64_roundtrip(void) {
    char out[32];
    CHECK_EQ(base64_encode((const uint8_t *)"foobar", 6, out, sizeof out), 8);
    CHECK_STR(out, "Zm9vYmFy");
    base64_encode((const uint8_t *)"fooba", 5, out, sizeof out);
    CHECK_STR(out, "Zm9vYmE=");
    base64_encode((const uint8_t *)"foob", 4, out, sizeof out);
    CHECK_STR(out, "Zm9vYg==");
    uint8_t dec[16];
    CHECK_EQ(base64_decode("Zm9vYg==", 8, dec, sizeof dec), 4);
    CHECK_MEM(dec, "foob", 4);
    CHECK_EQ(base64_decode("Zm9v!", 5, dec, sizeof dec), -1);
    CHECK_EQ(base64_encode((const uint8_t *)"foobar", 6, out, 8), 0);   /* no room for NUL */
}

static void accept_key_matches_rfc6455(void) {
    char acc[29];
    ws_accept_key("dGhlIHNhbXBsZSBub25jZQ==", acc);
    CHECK_STR(acc, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

static void frame_header_lengths(void) {
    uint8_t h[10];
    CHECK_EQ(ws_frame_header(h, WS_BINARY, 125), 2);
    CHECK_EQ(h[0], 0x82); CHECK_EQ(h[1], 125);
    CHECK_EQ(ws_frame_header(h, WS_TEXT, 126), 4);
    CHECK_EQ(h[1], 126); CHECK_EQ(h[2], 0); CHECK_EQ(h[3], 126);
    CHECK_EQ(ws_frame_header(h, WS_BINARY, 70000), 10);
    CHECK_EQ(h[1], 127); CHECK_EQ(h[7], 0x01); CHECK_EQ(h[8], 0x11); CHECK_EQ(h[9], 0x70);
}

static void parses_masked_client_frame(void) {
    /* RFC 6455 5.7: masked "Hello" */
    uint8_t f1[] = { 0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58 };
    ws_frame_t f;
    CHECK_EQ(ws_parse_frame(f1, 5, &f), 0);              /* incomplete */
    CHECK_EQ(ws_parse_frame(f1, sizeof f1, &f), (long)sizeof f1);
    CHECK_EQ(f.opcode, WS_TEXT);
    CHECK_EQ(f.fin, 1);
    CHECK_EQ(f.len, 5);
    CHECK_MEM(f.payload, "Hello", 5);
    uint8_t unmasked[] = { 0x81, 0x05, 'H', 'e', 'l', 'l', 'o' };
    CHECK_EQ(ws_parse_frame(unmasked, sizeof unmasked, &f), -1);
    uint8_t huge[] = { 0x82, 0xff, 0, 0, 0, 0, 0, 1, 0, 0 };
    CHECK_EQ(ws_parse_frame(huge, sizeof huge, &f), -1);
}

TEST_MAIN(RUN(sha1_known_vectors); RUN(base64_roundtrip); RUN(accept_key_matches_rfc6455);
          RUN(frame_header_lengths); RUN(parses_masked_client_frame))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_ws`
Expected: compile error `ws.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/ws.h`:
```c
/* WebSocket (RFC 6455) pieces: handshake key, server frame headers, client frame parsing. */
#pragma once
#include <stddef.h>
#include <stdint.h>

enum { WS_CONT = 0, WS_TEXT = 1, WS_BINARY = 2, WS_CLOSE = 8, WS_PING = 9, WS_PONG = 10 };

#define WS_MAX_CLIENT_PAYLOAD 4096

void sha1(const uint8_t *data, size_t len, uint8_t out[20]);

/* NUL-terminated output. Returns the encoded length, or 0 if cap is too small. */
size_t base64_encode(const uint8_t *in, size_t n, char *out, size_t cap);

/* Decodes standard base64 (padding optional). Returns bytes written, or -1 on bad input / small cap. */
long base64_decode(const char *in, size_t n, uint8_t *out, size_t cap);

/* Sec-WebSocket-Accept for a Sec-WebSocket-Key. out: 28 chars + NUL. */
void ws_accept_key(const char *client_key, char out[29]);

/* Header of an unmasked server frame with FIN set. Returns its length: 2, 4 or 10. */
size_t ws_frame_header(uint8_t out[10], int opcode, uint64_t payload_len);

typedef struct {
    int fin;
    int opcode;
    uint8_t *payload;   /* points into the parsed buffer, already unmasked */
    size_t len;
} ws_frame_t;

/* Parse one client->server frame at the start of buf. Returns bytes consumed (> 0),
 * 0 if more data is needed, -1 on a protocol error (unmasked or oversized frame). */
long ws_parse_frame(uint8_t *buf, size_t len, ws_frame_t *f);
```

`src/ws.c`:
```c
#include "ws.h"

#include <string.h>

static uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void sha1_block(uint32_t h[5], const uint8_t *p) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) | ((uint32_t)p[4 * i + 2] << 8) | p[4 * i + 3];
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
        else { f = b ^ c ^ d; k = 0xca62c1d6; }
        uint32_t t = rol(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
}

void sha1(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };
    size_t i = 0;
    for (; i + 64 <= len; i += 64) sha1_block(h, data + i);
    uint8_t tail[128] = { 0 };
    size_t rest = len - i;
    memcpy(tail, data + i, rest);
    tail[rest] = 0x80;
    size_t tlen = (rest + 9 <= 64) ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++) tail[tlen - 1 - k] = (uint8_t)(bits >> (8 * k));
    sha1_block(h, tail);
    if (tlen == 128) sha1_block(h, tail + 64);
    for (int k = 0; k < 5; k++) {
        out[4 * k] = (uint8_t)(h[k] >> 24); out[4 * k + 1] = (uint8_t)(h[k] >> 16);
        out[4 * k + 2] = (uint8_t)(h[k] >> 8); out[4 * k + 3] = (uint8_t)h[k];
    }
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t base64_encode(const uint8_t *in, size_t n, char *out, size_t cap) {
    size_t need = 4 * ((n + 2) / 3);
    if (need + 1 > cap) return 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? B64[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < n) ? B64[v & 63] : '=';
    }
    out[o] = '\0';
    return o;
}

long base64_decode(const char *in, size_t n, uint8_t *out, size_t cap) {
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char ch = in[i];
        if (ch == '=') break;
        const char *pos = strchr(B64, ch);
        if (!pos || ch == '\0') return -1;
        acc = (acc << 6) | (uint32_t)(pos - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    return (long)o;
}

void ws_accept_key(const char *client_key, char out[29]) {
    static const char GUID[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    char buf[128];
    size_t kl = strlen(client_key);
    if (kl > sizeof buf - sizeof GUID) kl = sizeof buf - sizeof GUID;
    memcpy(buf, client_key, kl);
    memcpy(buf + kl, GUID, sizeof GUID - 1);
    uint8_t digest[20];
    sha1((const uint8_t *)buf, kl + sizeof GUID - 1, digest);
    base64_encode(digest, 20, out, 29);
}

size_t ws_frame_header(uint8_t out[10], int opcode, uint64_t n) {
    out[0] = (uint8_t)(0x80 | (opcode & 0x0f));
    if (n < 126) { out[1] = (uint8_t)n; return 2; }
    if (n <= 0xffff) { out[1] = 126; out[2] = (uint8_t)(n >> 8); out[3] = (uint8_t)n; return 4; }
    out[1] = 127;
    for (int i = 0; i < 8; i++) out[2 + i] = (uint8_t)(n >> (56 - 8 * i));
    return 10;
}

long ws_parse_frame(uint8_t *buf, size_t len, ws_frame_t *f) {
    if (len < 2) return 0;
    f->fin = buf[0] >> 7;
    f->opcode = buf[0] & 0x0f;
    if (!(buf[1] & 0x80)) return -1;              /* clients must mask */
    uint64_t n = buf[1] & 0x7f;
    size_t h = 2;
    if (n == 126) {
        if (len < 4) return 0;
        n = ((uint64_t)buf[2] << 8) | buf[3];
        h = 4;
    } else if (n == 127) {
        if (len < 10) return 0;
        n = 0;
        for (int i = 0; i < 8; i++) n = (n << 8) | buf[2 + i];
        h = 10;
    }
    if (n > WS_MAX_CLIENT_PAYLOAD) return -1;
    if (len < h + 4 + n) return 0;
    uint8_t *mask = buf + h;
    f->payload = buf + h + 4;
    f->len = (size_t)n;
    for (size_t i = 0; i < n; i++) f->payload[i] ^= mask[i & 3];
    return (long)(h + 4 + n);
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `== build/test_ws` … `32 checks, 0 failed`

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/ws.* firmware/luckfox/camd/test/test_ws.c
git commit -m "feat(camd): SHA-1, base64 and WebSocket framing"
```

---

### Task 7: HTTP/1.1 + WebSocket server

**Files:**
- Create: `firmware/luckfox/camd/src/http.h`, `src/http.c`
- Test: `firmware/luckfox/camd/test/test_http.c`

**Interfaces:**
- Consumes: `ws_accept_key`, `ws_frame_header`, `ws_parse_frame` (Task 6).
- Produces:
  - `http_req_t`, `http_conn_t`, `http_server_t`, `HTTP_MAX_CONNS` (8), `HTTP_OBUF_MAX` (2 MiB).
  - `long http_parse_request(const uint8_t*, size_t, http_req_t*)`.
  - `int http_server_init(http_server_t*, const char *ip, int port, http_request_fn, http_ws_message_fn, http_close_fn, void *ctx)`, `int http_server_port(const http_server_t*)`, `void http_server_free(http_server_t*)`.
  - `size_t http_server_pollfds(http_server_t*, struct pollfd*, size_t max)`, `void http_server_handle(http_server_t*, const struct pollfd*, size_t n)`.
  - `void http_respond(http_conn_t*, int status, const char *ctype, const void *body, size_t len)`.
  - `int http_ws_accept(http_conn_t*, const http_req_t*)`, `int http_ws_send(http_conn_t*, int opcode, const void*, size_t)`, which returns -1 when it would exceed `HTTP_OBUF_MAX`.
  - `size_t http_conn_backlog(const http_conn_t*)`, `int http_server_ws_count(const http_server_t*)`.

Callback signatures:

- `void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r)`
- `void on_ws(void *ctx, http_conn_t *c, int opcode, const uint8_t *data, size_t len)`
- `void on_close(void *ctx, http_conn_t *c)`. It is called before the slot is freed, for both HTTP and WS connections.

- [ ] **Step 1: Write the failing test.** It covers parser units, then end-to-end over a real loopback socket: pipelined requests, WS upgrade with the RFC 6455 accept key, echo, the close handshake, and a 503 on the 9th connection.

```c
#include "test.h"
#include "http.h"
#include "ws.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#define REQ(s) ((const uint8_t *)(s)), (sizeof(s) - 1)

static void parses_get_with_query_and_headers(void) {
    http_req_t r;
    const char req[] = "GET /files/a.mp4?dl=1 HTTP/1.1\r\nHost: x\r\nRange: bytes=0-99\r\n\r\n";
    CHECK_EQ(http_parse_request(REQ(req), &r), (long)sizeof req - 1);
    CHECK_STR(r.method, "GET");
    CHECK_STR(r.path, "/files/a.mp4");
    CHECK_STR(r.query, "dl=1");
    CHECK_STR(r.range, "bytes=0-99");
    CHECK_EQ(r.keep_alive, 1);
    CHECK_EQ(r.upgrade_ws, 0);
}

static void parses_websocket_upgrade(void) {
    http_req_t r;
    const char req[] = "GET /live HTTP/1.1\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n"
                       "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    CHECK(http_parse_request(REQ(req), &r) > 0);
    CHECK_EQ(r.upgrade_ws, 1);
    CHECK_STR(r.ws_key, "dGhlIHNhbXBsZSBub25jZQ==");
}

static void waits_for_body_and_rejects_garbage(void) {
    http_req_t r;
    const char partial[] = "POST /api/time HTTP/1.1\r\nContent-Length: 10\r\n\r\n{\"a\":";
    CHECK_EQ(http_parse_request(REQ(partial), &r), 0);
    const char full[] = "POST /api/time HTTP/1.1\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
    CHECK_EQ(http_parse_request(REQ(full), &r), (long)sizeof full - 1);
    CHECK_EQ(r.content_length, 5);
    CHECK_MEM(r.body, "hello", 5);
    CHECK_EQ(r.keep_alive, 0);
    const char headers_only[] = "GET / HTTP/1.1\r\nHost: x\r\n";
    CHECK_EQ(http_parse_request(REQ(headers_only), &r), 0);
    CHECK_EQ(http_parse_request(REQ("NOPE\r\n\r\n"), &r), -1);
    CHECK_EQ(http_parse_request(REQ("GET nopath HTTP/1.1\r\n\r\n"), &r), -1);
    CHECK_EQ(http_parse_request(REQ("GET / SPDY/3\r\n\r\n"), &r), -1);
}

/* ---- end to end through a real socket ---- */

static int ws_messages;
static int closes;

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)ctx; (void)s;
    if (strcmp(r->path, "/live") == 0) {
        if (http_ws_accept(c, r) == 0) http_ws_send(c, WS_TEXT, "hi", 2);
        return;
    }
    if (strcmp(r->path, "/") == 0) { http_respond(c, 200, "text/plain", "root\n", 5); return; }
    http_respond(c, 404, "text/plain", "", 0);
}
static void on_ws(void *ctx, http_conn_t *c, int op, const uint8_t *d, size_t n) {
    (void)ctx; (void)op;
    ws_messages++;
    http_ws_send(c, WS_TEXT, d, n);     /* echo */
}
static void on_close(void *ctx, http_conn_t *c) { (void)ctx; (void)c; closes++; }

static void pump(http_server_t *s, int rounds) {
    for (int i = 0; i < rounds; i++) {
        struct pollfd pfd[HTTP_MAX_CONNS + 1];
        size_t n = http_server_pollfds(s, pfd, HTTP_MAX_CONNS + 1);
        if (poll(pfd, n, 5) > 0) http_server_handle(s, pfd, n);
    }
}

static int client(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    struct timeval tv = { 0, 20000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    return fd;
}

static size_t read_some(http_server_t *s, int fd, char *buf, size_t cap) {
    size_t got = 0;
    for (int i = 0; i < 50 && got < cap - 1; i++) {
        pump(s, 2);
        ssize_t r = recv(fd, buf + got, cap - 1 - got, 0);
        if (r > 0) got += (size_t)r;
        else if (r == 0) break;
    }
    buf[got] = '\0';
    return got;
}

static void serves_requests_and_websocket(void) {
    http_server_t s;
    CHECK_EQ(http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL), 0);
    int port = http_server_port(&s);
    CHECK(port > 0);

    int fd = client(port);
    const char get[] = "GET / HTTP/1.1\r\nHost: x\r\n\r\nGET /missing HTTP/1.1\r\nHost: x\r\n\r\n";  /* pipelined */
    CHECK_EQ(send(fd, get, sizeof get - 1, 0), (long)sizeof get - 1);
    char buf[4096];
    read_some(&s, fd, buf, sizeof buf);
    CHECK(strstr(buf, "HTTP/1.1 200 OK") != NULL);
    CHECK(strstr(buf, "Content-Length: 5\r\n") != NULL);
    CHECK(strstr(buf, "root\n") != NULL);
    CHECK(strstr(buf, "HTTP/1.1 404 Not Found") != NULL);
    close(fd);
    pump(&s, 5);
    CHECK_EQ(closes, 1);

    fd = client(port);
    const char up[] = "GET /live HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    send(fd, up, sizeof up - 1, 0);
    size_t n = read_some(&s, fd, buf, sizeof buf);
    CHECK(strstr(buf, "101 Switching Protocols") != NULL);
    CHECK(strstr(buf, "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") != NULL);
    CHECK_EQ(http_server_ws_count(&s), 1);
    /* first server frame "hi" follows the headers */
    const char *body = strstr(buf, "\r\n\r\n");
    CHECK(body && (size_t)(body + 4 - buf) + 4 <= n);
    CHECK_EQ((uint8_t)body[4], 0x81);
    CHECK_EQ((uint8_t)body[5], 2);
    CHECK_MEM(body + 6, "hi", 2);

    /* client sends masked "Hello" and gets it echoed */
    uint8_t hello[] = { 0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d, 0x7f, 0x9f, 0x4d, 0x51, 0x58 };
    send(fd, hello, sizeof hello, 0);
    n = read_some(&s, fd, buf, sizeof buf);
    CHECK_EQ(ws_messages, 1);
    CHECK_EQ(n, 7);
    CHECK_MEM(buf + 2, "Hello", 5);

    /* close handshake */
    uint8_t closef[] = { 0x88, 0x80, 1, 2, 3, 4 };
    send(fd, closef, sizeof closef, 0);
    n = read_some(&s, fd, buf, sizeof buf);
    CHECK(n >= 2 && (uint8_t)buf[0] == 0x88);
    pump(&s, 5);
    CHECK_EQ(http_server_ws_count(&s), 0);
    CHECK_EQ(closes, 2);
    close(fd);
    http_server_free(&s);
}

static void refuses_ninth_connection(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, on_ws, on_close, NULL);
    int port = http_server_port(&s);
    int fds[HTTP_MAX_CONNS + 1];
    for (int i = 0; i <= HTTP_MAX_CONNS; i++) { fds[i] = client(port); pump(&s, 2); }
    char buf[256];
    size_t n = read_some(&s, fds[HTTP_MAX_CONNS], buf, sizeof buf);
    CHECK(n > 0 && strstr(buf, "503") != NULL);
    for (int i = 0; i <= HTTP_MAX_CONNS; i++) close(fds[i]);
    http_server_free(&s);
}

TEST_MAIN(RUN(parses_get_with_query_and_headers); RUN(parses_websocket_upgrade);
          RUN(waits_for_body_and_rejects_garbage); RUN(serves_requests_and_websocket); RUN(refuses_ninth_connection))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_http`
Expected: compile error `http.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/http.h`:
```c
/* Single-threaded HTTP/1.1 + WebSocket server driven by poll().
 * At most HTTP_MAX_CONNS connections; output is queued per connection and flushed on POLLOUT. */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#define HTTP_MAX_CONNS 8
#define HTTP_IBUF 8192                      /* max request header + body */
#define HTTP_OBUF_MAX (2u * 1024u * 1024u)  /* max queued output per connection */

typedef struct {
    char method[8];
    char path[256];        /* without the query string */
    char query[256];
    char ws_key[64];
    char range[64];
    int upgrade_ws;        /* Upgrade: websocket */
    int keep_alive;
    size_t content_length;
    const uint8_t *body;   /* points into the connection's input buffer */
} http_req_t;

typedef enum { CONN_FREE = 0, CONN_HTTP, CONN_WS } conn_mode_t;

typedef struct {
    int fd;
    conn_mode_t mode;
    uint8_t ibuf[HTTP_IBUF];
    size_t ilen;
    uint8_t *obuf;
    size_t olen, ooff, ocap;
    int close_after_write;
    int closing;
    int keep_alive;        /* of the request currently being answered */
} http_conn_t;

typedef struct http_server http_server_t;
typedef void (*http_request_fn)(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r);
typedef void (*http_ws_message_fn)(void *ctx, http_conn_t *c, int opcode, const uint8_t *data, size_t len);
typedef void (*http_close_fn)(void *ctx, http_conn_t *c);

struct http_server {
    int listen_fd;
    http_conn_t conns[HTTP_MAX_CONNS];
    int pfd_conn[HTTP_MAX_CONNS + 1];   /* pollfd slot -> conn index (-1 = listener) */
    http_request_fn on_request;
    http_ws_message_fn on_ws_message;  /* may be NULL */
    http_close_fn on_close;            /* may be NULL; called before a WS/HTTP conn is freed */
    void *ctx;
};

/* Parse a request at the start of buf. Returns bytes consumed (headers + body),
 * 0 if incomplete, -1 if malformed or too large. */
long http_parse_request(const uint8_t *buf, size_t len, http_req_t *r);

/* port 0 = pick a free port (tests); see http_server_port(). Returns 0 or -1. */
int http_server_init(http_server_t *s, const char *bind_ip, int port, http_request_fn on_request,
                     http_ws_message_fn on_ws, http_close_fn on_close, void *ctx);
int http_server_port(const http_server_t *s);
void http_server_free(http_server_t *s);

/* Fill pollfds (listener + live connections). Returns the number used (<= HTTP_MAX_CONNS + 1). */
size_t http_server_pollfds(http_server_t *s, struct pollfd *pfd, size_t max);
/* Process results for the entries filled by the last http_server_pollfds(). */
void http_server_handle(http_server_t *s, const struct pollfd *pfd, size_t n);

/* Queue a complete response. Connection is kept alive unless the request asked to close. */
void http_respond(http_conn_t *c, int status, const char *content_type, const void *body, size_t len);

/* Switch to WebSocket (sends 101). Returns 0, or -1 if the request is not a valid upgrade. */
int http_ws_accept(http_conn_t *c, const http_req_t *r);
/* Queue one WS message. Returns 0, or -1 if it would exceed HTTP_OBUF_MAX (nothing queued). */
int http_ws_send(http_conn_t *c, int opcode, const void *data, size_t len);
/* Bytes queued but not yet written to the socket. */
size_t http_conn_backlog(const http_conn_t *c);
/* Number of connections in WebSocket mode. */
int http_server_ws_count(const http_server_t *s);
```

`src/http.c`:
```c
#include "http.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ws.h"

/* ---------- request parsing ---------- */

static int header_is(const char *line, size_t n, const char *name) {
    size_t k = strlen(name);
    return n > k && strncasecmp(line, name, k) == 0 && line[k] == ':';
}

static void header_value(const char *line, size_t n, const char *name, char *out, size_t cap) {
    size_t k = strlen(name) + 1;
    while (k < n && (line[k] == ' ' || line[k] == '\t')) k++;
    size_t vlen = n - k;
    if (vlen >= cap) vlen = cap - 1;
    memcpy(out, line + k, vlen);
    out[vlen] = '\0';
}

static int contains_token(const char *v, const char *tok) {
    size_t k = strlen(tok);
    for (const char *p = v; *p; p++)
        if (strncasecmp(p, tok, k) == 0) return 1;
    return 0;
}

long http_parse_request(const uint8_t *buf, size_t len, http_req_t *r) {
    const char *s = (const char *)buf;
    const char *hend = NULL;
    for (size_t i = 0; i + 3 < len; i++)
        if (s[i] == '\r' && s[i + 1] == '\n' && s[i + 2] == '\r' && s[i + 3] == '\n') { hend = s + i; break; }
    if (!hend) return len >= HTTP_IBUF ? -1 : 0;

    memset(r, 0, sizeof *r);
    const char *line = s;
    const char *eol = memchr(line, '\r', (size_t)(hend - line) + 1);
    /* request line: METHOD SP target SP HTTP/1.x */
    const char *sp1 = memchr(line, ' ', (size_t)(eol - line));
    if (!sp1 || sp1 - line >= (long)sizeof r->method) return -1;
    const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(eol - sp1 - 1));
    if (!sp2 || eol - sp2 < 9 || strncmp(sp2 + 1, "HTTP/1.", 7) != 0) return -1;
    memcpy(r->method, line, (size_t)(sp1 - line));
    const char *target = sp1 + 1;
    size_t tlen = (size_t)(sp2 - target);
    const char *q = memchr(target, '?', tlen);
    size_t plen = q ? (size_t)(q - target) : tlen;
    if (plen == 0 || plen >= sizeof r->path || target[0] != '/') return -1;
    memcpy(r->path, target, plen);
    if (q) {
        size_t qlen = tlen - plen - 1;
        if (qlen >= sizeof r->query) return -1;
        memcpy(r->query, q + 1, qlen);
    }
    r->keep_alive = sp2[8] == '1';   /* HTTP/1.1 keeps alive by default */

    char conn_hdr[128] = "", upgrade_hdr[64] = "", tmp[32];
    line = eol + 2;
    while (line < hend) {
        eol = memchr(line, '\r', (size_t)(hend - line) + 1);
        size_t n = (size_t)(eol - line);
        if (header_is(line, n, "Connection")) header_value(line, n, "Connection", conn_hdr, sizeof conn_hdr);
        else if (header_is(line, n, "Upgrade")) header_value(line, n, "Upgrade", upgrade_hdr, sizeof upgrade_hdr);
        else if (header_is(line, n, "Sec-WebSocket-Key")) header_value(line, n, "Sec-WebSocket-Key", r->ws_key, sizeof r->ws_key);
        else if (header_is(line, n, "Range")) header_value(line, n, "Range", r->range, sizeof r->range);
        else if (header_is(line, n, "Content-Length")) {
            header_value(line, n, "Content-Length", tmp, sizeof tmp);
            char *end;
            unsigned long v = strtoul(tmp, &end, 10);
            if (*end || v > HTTP_IBUF) return -1;
            r->content_length = v;
        }
        line = eol + 2;
    }
    if (contains_token(conn_hdr, "close")) r->keep_alive = 0;
    if (contains_token(conn_hdr, "keep-alive")) r->keep_alive = 1;
    r->upgrade_ws = contains_token(upgrade_hdr, "websocket") && contains_token(conn_hdr, "upgrade");

    size_t head = (size_t)(hend - s) + 4;
    if (head + r->content_length > HTTP_IBUF) return -1;
    if (len < head + r->content_length) return 0;
    r->body = buf + head;
    return (long)(head + r->content_length);
}

/* ---------- output queue ---------- */

static int queue(http_conn_t *c, const void *data, size_t n) {
    size_t pending = c->olen - c->ooff;
    if (pending + n > HTTP_OBUF_MAX) return -1;
    if (c->ooff > 0 && c->olen + n > c->ocap) {        /* compact before growing */
        memmove(c->obuf, c->obuf + c->ooff, pending);
        c->olen = pending;
        c->ooff = 0;
    }
    if (c->olen + n > c->ocap) {
        size_t cap = c->ocap ? c->ocap : 16384;
        while (cap < c->olen + n) cap *= 2;
        uint8_t *nb = realloc(c->obuf, cap);
        if (!nb) return -1;
        c->obuf = nb;
        c->ocap = cap;
    }
    memcpy(c->obuf + c->olen, data, n);
    c->olen += n;
    return 0;
}

static void flush(http_conn_t *c) {
    while (c->ooff < c->olen) {
        ssize_t w = send(c->fd, c->obuf + c->ooff, c->olen - c->ooff, MSG_NOSIGNAL);
        if (w > 0) { c->ooff += (size_t)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        c->closing = 1;                                  /* peer gone */
        return;
    }
    c->ooff = c->olen = 0;
    if (c->close_after_write) c->closing = 1;
}

size_t http_conn_backlog(const http_conn_t *c) { return c->olen - c->ooff; }

static const char *reason(int status) {
    switch (status) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 206: return "Partial Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 416: return "Range Not Satisfiable";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

void http_respond(http_conn_t *c, int status, const char *content_type, const void *body, size_t len) {
    char head[512];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: %s\r\n\r\n",
                     status, reason(status), content_type, len, c->keep_alive ? "keep-alive" : "close");
    if (queue(c, head, (size_t)n) != 0 || (len && queue(c, body, len) != 0)) { c->closing = 1; return; }
    if (!c->keep_alive) c->close_after_write = 1;
    flush(c);
}

int http_ws_accept(http_conn_t *c, const http_req_t *r) {
    if (!r->upgrade_ws || !r->ws_key[0]) return -1;
    char accept[29];
    ws_accept_key(r->ws_key, accept);
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (queue(c, head, (size_t)n) != 0) return -1;
    c->mode = CONN_WS;
    int one = 1;
    setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    flush(c);
    return 0;
}

int http_ws_send(http_conn_t *c, int opcode, const void *data, size_t len) {
    uint8_t h[10];
    size_t hl = ws_frame_header(h, opcode, len);
    if (http_conn_backlog(c) + hl + len > HTTP_OBUF_MAX) return -1;
    if (queue(c, h, hl) != 0 || queue(c, data, len) != 0) { c->closing = 1; return -1; }
    flush(c);
    return 0;
}

int http_server_ws_count(const http_server_t *s) {
    int n = 0;
    for (int i = 0; i < HTTP_MAX_CONNS; i++) n += s->conns[i].mode == CONN_WS;
    return n;
}

/* ---------- server ---------- */

int http_server_init(http_server_t *s, const char *bind_ip, int port, http_request_fn on_request,
                     http_ws_message_fn on_ws, http_close_fn on_close, void *ctx) {
    memset(s, 0, sizeof *s);
    s->on_request = on_request;
    s->on_ws_message = on_ws;
    s->on_close = on_close;
    s->ctx = ctx;
    for (int i = 0; i < HTTP_MAX_CONNS; i++) s->conns[i].fd = -1;
    s->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s->listen_fd < 0) return -1;
    int one = 1;
    setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (inet_pton(AF_INET, bind_ip, &a.sin_addr) != 1 ||
        bind(s->listen_fd, (struct sockaddr *)&a, sizeof a) != 0 || listen(s->listen_fd, 16) != 0) {
        close(s->listen_fd);
        s->listen_fd = -1;
        return -1;
    }
    return 0;
}

int http_server_port(const http_server_t *s) {
    struct sockaddr_in a;
    socklen_t l = sizeof a;
    if (getsockname(s->listen_fd, (struct sockaddr *)&a, &l) != 0) return -1;
    return ntohs(a.sin_port);
}

static void conn_free(http_server_t *s, http_conn_t *c) {
    if (c->mode == CONN_FREE) return;
    if (s->on_close) s->on_close(s->ctx, c);
    close(c->fd);
    free(c->obuf);
    memset(c, 0, sizeof *c);
    c->fd = -1;
}

void http_server_free(http_server_t *s) {
    for (int i = 0; i < HTTP_MAX_CONNS; i++) conn_free(s, &s->conns[i]);
    if (s->listen_fd >= 0) close(s->listen_fd);
    s->listen_fd = -1;
}

size_t http_server_pollfds(http_server_t *s, struct pollfd *pfd, size_t max) {
    size_t n = 0;
    if (max == 0) return 0;
    pfd[n] = (struct pollfd){ .fd = s->listen_fd, .events = POLLIN };
    s->pfd_conn[n++] = -1;
    for (int i = 0; i < HTTP_MAX_CONNS && n < max; i++) {
        http_conn_t *c = &s->conns[i];
        if (c->mode == CONN_FREE) continue;
        short ev = POLLIN;
        if (http_conn_backlog(c)) ev |= POLLOUT;
        pfd[n] = (struct pollfd){ .fd = c->fd, .events = ev };
        s->pfd_conn[n++] = i;
    }
    return n;
}

static void accept_all(http_server_t *s) {
    for (;;) {
        int fd = accept4(s->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        http_conn_t *slot = NULL;
        for (int i = 0; i < HTTP_MAX_CONNS; i++)
            if (s->conns[i].mode == CONN_FREE) { slot = &s->conns[i]; break; }
        if (!slot) {
            static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ssize_t ignored = send(fd, busy, sizeof busy - 1, MSG_NOSIGNAL);
            (void)ignored;
            close(fd);
            continue;
        }
        memset(slot, 0, sizeof *slot);
        slot->fd = fd;
        slot->mode = CONN_HTTP;
    }
}

static void handle_http_input(http_server_t *s, http_conn_t *c) {
    while (c->ilen > 0 && c->mode == CONN_HTTP && !c->closing && !c->close_after_write) {
        http_req_t r;
        long used = http_parse_request(c->ibuf, c->ilen, &r);
        if (used == 0) return;
        if (used < 0) {
            c->keep_alive = 0;
            http_respond(c, 400, "text/plain", "bad request\n", 12);
            c->ilen = 0;
            return;
        }
        c->keep_alive = r.keep_alive;
        s->on_request(s->ctx, s, c, &r);
        memmove(c->ibuf, c->ibuf + used, c->ilen - (size_t)used);
        c->ilen -= (size_t)used;
    }
}

static void handle_ws_input(http_server_t *s, http_conn_t *c) {
    while (c->ilen > 0 && !c->closing) {
        ws_frame_t f;
        long used = ws_parse_frame(c->ibuf, c->ilen, &f);
        if (used == 0) return;
        if (used < 0) { c->closing = 1; return; }
        if (f.opcode == WS_CLOSE) {
            uint8_t h[10];
            size_t hl = ws_frame_header(h, WS_CLOSE, 0);
            queue(c, h, hl);
            c->close_after_write = 1;
            flush(c);
        } else if (f.opcode == WS_PING) {
            http_ws_send(c, WS_PONG, f.payload, f.len);
        } else if (s->on_ws_message && (f.opcode == WS_TEXT || f.opcode == WS_BINARY)) {
            s->on_ws_message(s->ctx, c, f.opcode, f.payload, f.len);
        }
        memmove(c->ibuf, c->ibuf + used, c->ilen - (size_t)used);
        c->ilen -= (size_t)used;
    }
}

void http_server_handle(http_server_t *s, const struct pollfd *pfd, size_t n) {
    for (size_t k = 0; k < n; k++) {
        int idx = s->pfd_conn[k];
        if (idx < 0) {
            if (pfd[k].revents & POLLIN) accept_all(s);
            continue;
        }
        http_conn_t *c = &s->conns[idx];
        if (c->mode == CONN_FREE || c->fd != pfd[k].fd) continue;
        if (pfd[k].revents & (POLLERR | POLLNVAL)) c->closing = 1;
        if (!c->closing && (pfd[k].revents & (POLLIN | POLLHUP))) {
            ssize_t r = recv(c->fd, c->ibuf + c->ilen, sizeof c->ibuf - c->ilen, 0);
            if (r > 0) {
                c->ilen += (size_t)r;
                if (c->mode == CONN_HTTP) handle_http_input(s, c);
                else handle_ws_input(s, c);
            } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                c->closing = 1;
            }
        }
        if (!c->closing && (pfd[k].revents & POLLOUT)) flush(c);
        if (c->closing) conn_free(s, c);
    }
    /* connections closed by a send failure while serving another connection */
    for (int i = 0; i < HTTP_MAX_CONNS; i++)
        if (s->conns[i].mode != CONN_FREE && s->conns[i].closing) conn_free(s, &s->conns[i]);
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `== build/test_http` … `41 checks, 0 failed`

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/http.* firmware/luckfox/camd/test/test_http.c
git commit -m "feat(camd): poll-driven HTTP/1.1 server with WebSocket upgrade"
```

---

### Task 8: RTSP client

**Files:**
- Create: `firmware/luckfox/camd/src/rtsp_client.h`, `src/rtsp_client.c`
- Test: `firmware/luckfox/camd/test/test_rtsp_client.c`

**Interfaces:**
- Consumes: `base64_decode` (Task 6).
- Produces:
  - `rtsp_client_t`, with the fields `state`, `generation` and `session`.
  - `rtsp_state_t`, where `RTSP_PLAYING` means media is flowing.
  - `int rtsp_parse_url(const char*, char *host, size_t, int *port)`.
  - `long rtsp_parse_response(const uint8_t*, size_t, rtsp_resp_t*)`.
  - `int sdp_parse(const char*, size_t, const char *base_url, sdp_info_t*)`.
  - `int rtsp_client_init(rtsp_client_t*, const char *url, rtsp_rtp_fn, rtsp_param_fn, void*)`.
  - `int rtsp_client_pollfd(const rtsp_client_t*, struct pollfd*)`.
  - `void rtsp_client_handle(rtsp_client_t*, short revents, uint64_t now_ms)`.
  - `void rtsp_client_tick(rtsp_client_t*, uint64_t now_ms)`.
  - `void rtsp_client_close(rtsp_client_t*, uint64_t now_ms)`.
  - `generation` goes up by one on every successful PLAY. Callers use it to reset the depacketizer.

Behaviour:

- The handshake is OPTIONS → DESCRIBE → SETUP `RTP/AVP/TCP;unicast;interleaved=0-1` → PLAY.
- SDP `sprop-parameter-sets` are delivered through `on_param`.
- Channel 0 goes to `on_rtp`. Channel 1 (RTCP) is ignored.
- A keepalive OPTIONS is sent every 25 s.
- No RTP for 5 s means reconnect, with backoff from 1 s to 5 s.

- [ ] **Step 1: Write the failing test.** It covers the parsers, then an in-process fake camera on loopback: full handshake, Content-Base + control URL, sprop SPS/PPS, 3 RTP packets mixed with RTCP, drop and reconnect, and the stall timeout.

```c
#include "test.h"
#include "rtsp_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static const uint8_t SPS[] = {
    0x67, 0x64, 0x10, 0x28, 0xac, 0x1b, 0x1a, 0xa0, 0x78, 0x02, 0x27, 0xe5, 0x9b, 0x80, 0x80, 0x80,
    0xa0, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x07, 0x91, 0xe1, 0x10, 0x8d, 0x40,
};
static const uint8_t PPS[] = { 0x68, 0xef, 0x31, 0xb2, 0x1b };
#define SPROP "Z2QQKKwbGqB4Aiflm4CAgKAAAAMAIAAAB5HhEI1A,aO8xshs="

static void parses_urls(void) {
    char host[64]; int port;
    CHECK_EQ(rtsp_parse_url("rtsp://172.32.0.93:554/live/0", host, sizeof host, &port), 0);
    CHECK_STR(host, "172.32.0.93"); CHECK_EQ(port, 554);
    CHECK_EQ(rtsp_parse_url("rtsp://127.0.0.1/live/0", host, sizeof host, &port), 0);
    CHECK_EQ(port, 554);
    CHECK_EQ(rtsp_parse_url("rtsp://camera.local/live/0", host, sizeof host, &port), -1);   /* numeric only */
    CHECK_EQ(rtsp_parse_url("http://1.2.3.4/x", host, sizeof host, &port), -1);
    CHECK_EQ(rtsp_parse_url("rtsp://1.2.3.4:0/x", host, sizeof host, &port), -1);
}

static void parses_responses(void) {
    const char ok[] = "RTSP/1.0 200 OK\r\nCSeq: 3\r\nSession: 7A3F;timeout=60\r\n\r\n";
    rtsp_resp_t r;
    CHECK_EQ(rtsp_parse_response((const uint8_t *)ok, sizeof ok - 1, &r), (long)sizeof ok - 1);
    CHECK_EQ(r.status, 200); CHECK_EQ(r.cseq, 3); CHECK_STR(r.session, "7A3F");
    const char body[] = "RTSP/1.0 200 OK\r\nCSeq: 2\r\nContent-Base: rtsp://1.2.3.4/live/0/\r\nContent-Length: 4\r\n\r\nv=0\n";
    CHECK_EQ(rtsp_parse_response((const uint8_t *)body, sizeof body - 2, &r), 0);    /* body incomplete */
    CHECK_EQ(rtsp_parse_response((const uint8_t *)body, sizeof body - 1, &r), (long)sizeof body - 1);
    CHECK_STR(r.content_base, "rtsp://1.2.3.4/live/0/");
    CHECK_EQ(r.body_len, 4);
    CHECK_EQ(rtsp_parse_response((const uint8_t *)"HTTP/1.1 200 OK\r\n\r\n", 19, &r), -1);
}

static void parses_sdp(void) {
    const char sdp[] = "v=0\r\nm=audio 0 RTP/AVP 8\r\na=control:track2\r\n"
                       "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\n"
                       "a=fmtp:96 packetization-mode=1; sprop-parameter-sets=" SPROP "; profile-level-id=641028\r\n"
                       "a=control:track1\r\n";
    sdp_info_t s;
    CHECK_EQ(sdp_parse(sdp, sizeof sdp - 1, "rtsp://1.2.3.4/live/0", &s), 0);
    CHECK_EQ(s.payload_type, 96);
    CHECK_STR(s.control, "rtsp://1.2.3.4/live/0/track1");
    CHECK_STR(s.sprop, SPROP);
    CHECK_EQ(sdp_parse(sdp, sizeof sdp - 1, "rtsp://1.2.3.4/live/0/", &s), 0);
    CHECK_STR(s.control, "rtsp://1.2.3.4/live/0/track1");
    const char abs[] = "m=video 0 RTP/AVP 97\na=control:rtsp://9.9.9.9/x/trackID=0\n";
    CHECK_EQ(sdp_parse(abs, sizeof abs - 1, "rtsp://1.2.3.4/live/0", &s), 0);
    CHECK_STR(s.control, "rtsp://9.9.9.9/x/trackID=0");
    CHECK_EQ(s.payload_type, 97);
    CHECK_EQ(sdp_parse("v=0\n", 4, "rtsp://1.2.3.4/", &s), -1);
}

/* ---- fake camera ---- */
typedef struct {
    int lfd, fd, port;
    char in[8192]; size_t ilen;
    char setup_url[300];
    int sent_media;
} fake_t;

static int params_seen, rtp_seen, rtp_bytes_ok;
static void on_param(void *ctx, const uint8_t *nal, size_t len) {
    (void)ctx;
    if ((len == sizeof SPS && !memcmp(nal, SPS, len)) || (len == sizeof PPS && !memcmp(nal, PPS, len))) params_seen++;
}
static void on_rtp(void *ctx, const uint8_t *pkt, size_t len) {
    (void)ctx;
    rtp_seen++;
    if (len == 16 && pkt[0] == 0x80 && pkt[15] == (uint8_t)rtp_seen) rtp_bytes_ok++;
}

static void fake_start(fake_t *f) {
    memset(f, 0, sizeof *f);
    f->fd = -1;
    f->lfd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int one = 1;
    setsockopt(f->lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    bind(f->lfd, (struct sockaddr *)&a, sizeof a);
    listen(f->lfd, 4);
    socklen_t l = sizeof a;
    getsockname(f->lfd, (struct sockaddr *)&a, &l);
    f->port = ntohs(a.sin_port);
}

static void fake_reply(fake_t *f, const char *req) {
    char method[16] = "", url[300] = "";
    sscanf(req, "%15s %299s", method, url);
    int cseq = 0;
    const char *cs = strstr(req, "CSeq: ");
    if (cs) cseq = atoi(cs + 6);
    char out[2048];
    int n;
    if (!strcmp(method, "DESCRIBE")) {
        char sdp[600];
        int sl = snprintf(sdp, sizeof sdp,
                          "v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=live\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\n"
                          "a=rtpmap:96 H264/90000\r\na=fmtp:96 packetization-mode=1;sprop-parameter-sets=" SPROP "\r\n"
                          "a=control:track1\r\n");
        n = snprintf(out, sizeof out,
                     "RTSP/1.0 200 OK\r\nCSeq: %d\r\nContent-Base: rtsp://127.0.0.1:%d/live/0/\r\n"
                     "Content-Type: application/sdp\r\nContent-Length: %d\r\n\r\n%s", cseq, f->port, sl, sdp);
    } else if (!strcmp(method, "SETUP")) {
        snprintf(f->setup_url, sizeof f->setup_url, "%s", url);
        n = snprintf(out, sizeof out, "RTSP/1.0 200 OK\r\nCSeq: %d\r\nSession: 12345678;timeout=60\r\n"
                     "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n\r\n", cseq);
    } else {
        n = snprintf(out, sizeof out, "RTSP/1.0 200 OK\r\nCSeq: %d\r\nPublic: OPTIONS, DESCRIBE, SETUP, PLAY\r\n\r\n", cseq);
    }
    send(f->fd, out, (size_t)n, MSG_NOSIGNAL);
    if (!strcmp(method, "PLAY")) {
        for (int i = 1; i <= 3; i++) {             /* three RTP packets + one RTCP in between */
            uint8_t pkt[20] = { '$', 0, 0, 16, 0x80, 96, 0, (uint8_t)i };
            pkt[19] = (uint8_t)i;
            send(f->fd, pkt, sizeof pkt, MSG_NOSIGNAL);
            uint8_t rtcp[12] = { '$', 1, 0, 8, 0x80, 200, 0, 1 };
            send(f->fd, rtcp, sizeof rtcp, MSG_NOSIGNAL);
        }
        f->sent_media = 1;
    }
}

static void fake_step(fake_t *f) {
    if (f->fd < 0) {
        f->fd = accept(f->lfd, NULL, NULL);
        if (f->fd >= 0) { fcntl(f->fd, F_SETFL, O_NONBLOCK); f->ilen = 0; }
        return;
    }
    ssize_t r = recv(f->fd, f->in + f->ilen, sizeof f->in - 1 - f->ilen, 0);
    if (r <= 0) return;
    f->ilen += (size_t)r;
    f->in[f->ilen] = '\0';
    char *end;
    while ((end = strstr(f->in, "\r\n\r\n")) != NULL) {
        *end = '\0';
        fake_reply(f, f->in);
        size_t used = (size_t)(end + 4 - f->in);
        memmove(f->in, end + 4, f->ilen - used + 1);
        f->ilen -= used;
    }
}

static void run(rtsp_client_t *c, fake_t *f, uint64_t *now, int rounds) {
    for (int i = 0; i < rounds; i++) {
        rtsp_client_tick(c, *now);
        struct pollfd p;
        if (rtsp_client_pollfd(c, &p) && poll(&p, 1, 2) > 0) rtsp_client_handle(c, p.revents, *now);
        fake_step(f);
        *now += 1;
    }
}

static void plays_and_reconnects(void) {
    fake_t f;
    fake_start(&f);
    char url[64];
    snprintf(url, sizeof url, "rtsp://127.0.0.1:%d/live/0", f.port);
    rtsp_client_t *c = malloc(sizeof *c);
    CHECK_EQ(rtsp_client_init(c, url, on_rtp, on_param, NULL), 0);
    uint64_t now = 1000;
    run(c, &f, &now, 300);
    CHECK_EQ(c->state, RTSP_PLAYING);
    CHECK_EQ(c->generation, 1);
    CHECK_STR(c->session, "12345678");
    char want[96];
    snprintf(want, sizeof want, "rtsp://127.0.0.1:%d/live/0/track1", f.port);
    CHECK_STR(f.setup_url, want);
    CHECK_EQ(params_seen, 2);
    CHECK_EQ(rtp_seen, 3);
    CHECK_EQ(rtp_bytes_ok, 3);

    /* camera drops the connection: client backs off, then comes back */
    close(f.fd); f.fd = -1;
    run(c, &f, &now, 50);
    CHECK_EQ(c->state, RTSP_IDLE);
    now += 1000;
    rtp_seen = 0; rtp_bytes_ok = 0;
    run(c, &f, &now, 300);
    CHECK_EQ(c->state, RTSP_PLAYING);
    CHECK_EQ(c->generation, 2);
    CHECK_EQ(rtp_seen, 3);

    /* stream stalls: no RTP for > 5 s -> reconnect cycle */
    now += 6000;
    rtsp_client_tick(c, now);
    CHECK_EQ(c->state, RTSP_IDLE);

    rtsp_client_close(c, now);
    close(f.fd); close(f.lfd);
    free(c);
}

TEST_MAIN(RUN(parses_urls); RUN(parses_responses); RUN(parses_sdp); RUN(plays_and_reconnects))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_rtsp_client`
Expected: compile error `rtsp_client.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/rtsp_client.h`:
```c
/* Non-blocking RTSP client: OPTIONS -> DESCRIBE -> SETUP (TCP interleaved) -> PLAY,
 * then hands every RTP packet on channel 0 to a callback. Reconnects on its own. */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    RTSP_IDLE = 0,       /* waiting to (re)connect */
    RTSP_CONNECTING,
    RTSP_OPTIONS,
    RTSP_DESCRIBE,
    RTSP_SETUP,
    RTSP_PLAY,
    RTSP_PLAYING,
} rtsp_state_t;

typedef struct {
    int status;
    int cseq;
    char session[128];       /* without ";timeout=..." */
    char content_base[256];
    const char *body;        /* points into the parsed buffer */
    size_t body_len;
} rtsp_resp_t;

typedef struct {
    char control[300];       /* absolute URL for SETUP */
    int payload_type;
    char sprop[512];         /* sprop-parameter-sets value, may be empty */
} sdp_info_t;

typedef void (*rtsp_rtp_fn)(void *ctx, const uint8_t *pkt, size_t len);
typedef void (*rtsp_param_fn)(void *ctx, const uint8_t *nal, size_t len);   /* from SDP sprop */

#define RTSP_IBUF (128 * 1024)

typedef struct {
    char url[256];
    char host[64];
    int port;
    int fd;
    rtsp_state_t state;
    int cseq;
    char session[128];
    sdp_info_t sdp;
    uint8_t ibuf[RTSP_IBUF];
    size_t ilen;
    char obuf[1024];
    size_t olen, ooff;
    uint64_t retry_at_ms, last_keepalive_ms, last_rtp_ms;
    int backoff_ms;
    uint32_t generation;     /* incremented every time PLAY succeeds */
    rtsp_rtp_fn on_rtp;
    rtsp_param_fn on_param;
    void *ctx;
} rtsp_client_t;

/* Pure helpers (unit-tested) */
int rtsp_parse_url(const char *url, char *host, size_t host_cap, int *port);   /* numeric IPv4 only */
long rtsp_parse_response(const uint8_t *buf, size_t len, rtsp_resp_t *r);      /* bytes, 0 = need more, -1 = bad */
int sdp_parse(const char *sdp, size_t len, const char *base_url, sdp_info_t *out);

/* Client */
int rtsp_client_init(rtsp_client_t *c, const char *url, rtsp_rtp_fn on_rtp, rtsp_param_fn on_param, void *ctx);
/* Fill one pollfd; returns 0 if there is no socket right now. */
int rtsp_client_pollfd(const rtsp_client_t *c, struct pollfd *pfd);
void rtsp_client_handle(rtsp_client_t *c, short revents, uint64_t now_ms);
/* Call at least every 100 ms: connects, retries with backoff, keepalives, detects a dead stream. */
void rtsp_client_tick(rtsp_client_t *c, uint64_t now_ms);
void rtsp_client_close(rtsp_client_t *c, uint64_t now_ms);
```

`src/rtsp_client.c`:
```c
#include "rtsp_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "ws.h"   /* base64_decode */

#define KEEPALIVE_MS 25000
#define STALL_MS 5000
#define BACKOFF_MIN_MS 1000
#define BACKOFF_MAX_MS 5000

/* ---------- pure helpers ---------- */

static void copy(char *dst, size_t cap, const char *src) {   /* truncating strcpy */
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}


int rtsp_parse_url(const char *url, char *host, size_t host_cap, int *port) {
    if (strncmp(url, "rtsp://", 7) != 0) return -1;
    const char *h = url + 7;
    size_t hl = strcspn(h, ":/");
    if (hl == 0 || hl >= host_cap) return -1;
    memcpy(host, h, hl);
    host[hl] = '\0';
    struct in_addr tmp;
    if (inet_pton(AF_INET, host, &tmp) != 1) return -1;
    *port = 554;
    if (h[hl] == ':') {
        char *end;
        long p = strtol(h + hl + 1, &end, 10);
        if (p <= 0 || p > 65535 || (*end != '/' && *end != '\0')) return -1;
        *port = (int)p;
    }
    return 0;
}

static int hdr(const char *line, size_t n, const char *name, char *out, size_t cap) {
    size_t k = strlen(name);
    if (n <= k || strncasecmp(line, name, k) != 0 || line[k] != ':') return 0;
    k++;
    while (k < n && line[k] == ' ') k++;
    size_t v = n - k;
    if (v >= cap) v = cap - 1;
    memcpy(out, line + k, v);
    out[v] = '\0';
    return 1;
}

long rtsp_parse_response(const uint8_t *buf, size_t len, rtsp_resp_t *r) {
    const char *s = (const char *)buf;
    const char *hend = NULL;
    for (size_t i = 0; i + 3 < len; i++)
        if (s[i] == '\r' && s[i + 1] == '\n' && s[i + 2] == '\r' && s[i + 3] == '\n') { hend = s + i; break; }
    if (!hend) return len > 16384 ? -1 : 0;
    memset(r, 0, sizeof *r);
    if (len < 12 || strncmp(s, "RTSP/1.0 ", 9) != 0) return -1;
    r->status = atoi(s + 9);
    size_t clen = 0;
    const char *line = memchr(s, '\n', (size_t)(hend - s)) + 1;
    char v[256];
    while (line < hend) {
        const char *eol = memchr(line, '\r', (size_t)(hend - line) + 1);
        size_t n = (size_t)(eol - line);
        if (hdr(line, n, "CSeq", v, sizeof v)) r->cseq = atoi(v);
        else if (hdr(line, n, "Session", v, sizeof v)) {
            v[strcspn(v, ";")] = '\0';
            copy(r->session, sizeof r->session, v);
        } else if (hdr(line, n, "Content-Base", v, sizeof v)) copy(r->content_base, sizeof r->content_base, v);
        else if (hdr(line, n, "Content-Length", v, sizeof v)) clen = (size_t)strtoul(v, NULL, 10);
        line = eol + 2;
    }
    size_t head = (size_t)(hend - s) + 4;
    if (clen > 16384) return -1;
    if (len < head + clen) return 0;
    r->body = s + head;
    r->body_len = clen;
    return (long)(head + clen);
}

int sdp_parse(const char *sdp, size_t len, const char *base_url, sdp_info_t *out) {
    memset(out, 0, sizeof *out);
    out->payload_type = -1;
    int in_video = 0;
    char control[256] = "";
    const char *p = sdp, *end = sdp + len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        if (!eol) eol = end;
        size_t n = (size_t)(eol - p);
        if (n && p[n - 1] == '\r') n--;
        char line[600];
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n);
        line[n] = '\0';
        if (!strncmp(line, "m=", 2)) {
            in_video = !strncmp(line, "m=video ", 8);
            if (in_video) {
                const char *last = strrchr(line, ' ');
                out->payload_type = last ? atoi(last + 1) : -1;
            }
        } else if (in_video && !strncmp(line, "a=control:", 10)) {
            copy(control, sizeof control, line + 10);
        } else if (in_video && !strncmp(line, "a=fmtp:", 7)) {
            const char *sp = strstr(line, "sprop-parameter-sets=");
            if (sp) {
                sp += 21;
                size_t k = strcspn(sp, "; ");
                if (k >= sizeof out->sprop) k = sizeof out->sprop - 1;
                memcpy(out->sprop, sp, k);
                out->sprop[k] = '\0';
            }
        }
        p = eol + 1;
    }
    if (out->payload_type < 0) return -1;
    if (!control[0] || !strcmp(control, "*")) {
        snprintf(out->control, sizeof out->control, "%s", base_url);
    } else if (!strncmp(control, "rtsp://", 7)) {
        snprintf(out->control, sizeof out->control, "%s", control);
    } else {
        size_t bl = strlen(base_url);
        const char *slash = (bl && base_url[bl - 1] == '/') ? "" : "/";
        snprintf(out->control, sizeof out->control, "%s%s%s", base_url, slash, control);
    }
    return 0;
}

/* ---------- client ---------- */

int rtsp_client_init(rtsp_client_t *c, const char *url, rtsp_rtp_fn on_rtp, rtsp_param_fn on_param, void *ctx) {
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->on_rtp = on_rtp;
    c->on_param = on_param;
    c->ctx = ctx;
    c->backoff_ms = BACKOFF_MIN_MS;
    if (strlen(url) >= sizeof c->url) return -1;
    strcpy(c->url, url);
    return rtsp_parse_url(url, c->host, sizeof c->host, &c->port);
}

void rtsp_client_close(rtsp_client_t *c, uint64_t now_ms) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->state = RTSP_IDLE;
    c->ilen = c->olen = c->ooff = 0;
    c->session[0] = '\0';
    c->retry_at_ms = now_ms + (uint64_t)c->backoff_ms;
    c->backoff_ms = c->backoff_ms * 2 > BACKOFF_MAX_MS ? BACKOFF_MAX_MS : c->backoff_ms * 2;
}

static void flush_out(rtsp_client_t *c, uint64_t now) {
    while (c->ooff < c->olen) {
        ssize_t w = send(c->fd, c->obuf + c->ooff, c->olen - c->ooff, MSG_NOSIGNAL);
        if (w > 0) { c->ooff += (size_t)w; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        rtsp_client_close(c, now);
        return;
    }
    c->ooff = c->olen = 0;
}

static void send_req(rtsp_client_t *c, const char *method, const char *url, const char *extra, uint64_t now) {
    c->cseq++;
    char sess[160] = "";
    if (c->session[0]) snprintf(sess, sizeof sess, "Session: %s\r\n", c->session);
    int n = snprintf(c->obuf + c->olen, sizeof c->obuf - c->olen,
                     "%s %s RTSP/1.0\r\nCSeq: %d\r\nUser-Agent: camd\r\n%s%s\r\n",
                     method, url, c->cseq, sess, extra ? extra : "");
    if (n < 0 || (size_t)n >= sizeof c->obuf - c->olen) { rtsp_client_close(c, now); return; }
    c->olen += (size_t)n;
    flush_out(c, now);
}

static void start_connect(rtsp_client_t *c, uint64_t now) {
    c->fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (c->fd < 0) { rtsp_client_close(c, now); return; }
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)c->port) };
    inet_pton(AF_INET, c->host, &a.sin_addr);
    int one = 1;
    setsockopt(c->fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    if (connect(c->fd, (struct sockaddr *)&a, sizeof a) == 0 || errno == EINPROGRESS) {
        c->state = RTSP_CONNECTING;
        c->last_rtp_ms = now;      /* connect + handshake share the stall timeout */
    } else {
        rtsp_client_close(c, now);
    }
}

static void on_response(rtsp_client_t *c, const rtsp_resp_t *r, uint64_t now) {
    if (c->state == RTSP_PLAYING) return;                 /* keepalive answer */
    if (r->status != 200 || r->cseq != c->cseq) { rtsp_client_close(c, now); return; }
    switch (c->state) {
    case RTSP_OPTIONS:
        c->state = RTSP_DESCRIBE;
        send_req(c, "DESCRIBE", c->url, "Accept: application/sdp\r\n", now);
        break;
    case RTSP_DESCRIBE: {
        const char *base = r->content_base[0] ? r->content_base : c->url;
        if (sdp_parse(r->body, r->body_len, base, &c->sdp) != 0) { rtsp_client_close(c, now); return; }
        /* parameter sets announced in SDP (comma-separated base64) */
        char *save = NULL, tmp[sizeof c->sdp.sprop];
        snprintf(tmp, sizeof tmp, "%s", c->sdp.sprop);
        for (char *tok = strtok_r(tmp, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            uint8_t nal[256];
            long n = base64_decode(tok, strlen(tok), nal, sizeof nal);
            if (n > 0 && c->on_param) c->on_param(c->ctx, nal, (size_t)n);
        }
        c->state = RTSP_SETUP;
        send_req(c, "SETUP", c->sdp.control, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n", now);
        break;
    }
    case RTSP_SETUP:
        if (!r->session[0]) { rtsp_client_close(c, now); return; }
        snprintf(c->session, sizeof c->session, "%s", r->session);
        c->state = RTSP_PLAY;
        send_req(c, "PLAY", c->url, "Range: npt=0.000-\r\n", now);
        break;
    case RTSP_PLAY:
        c->state = RTSP_PLAYING;
        c->generation++;
        c->backoff_ms = BACKOFF_MIN_MS;
        c->last_keepalive_ms = now;
        c->last_rtp_ms = now;
        break;
    default:
        break;
    }
}

static void process_input(rtsp_client_t *c, uint64_t now) {
    size_t off = 0;
    while (off < c->ilen && c->fd >= 0) {
        uint8_t *p = c->ibuf + off;
        size_t avail = c->ilen - off;
        if (p[0] == '$') {                                 /* interleaved binary data */
            if (avail < 4) break;
            size_t n = (size_t)((p[2] << 8) | p[3]);
            if (avail < 4 + n) break;
            if (p[1] == 0 && c->state == RTSP_PLAYING) {
                c->last_rtp_ms = now;
                c->on_rtp(c->ctx, p + 4, n);
            }
            off += 4 + n;
        } else if (avail >= 5 && memcmp(p, "RTSP/", 5) == 0) {
            rtsp_resp_t r;
            long used = rtsp_parse_response(p, avail, &r);
            if (used == 0) break;
            if (used < 0) { rtsp_client_close(c, now); return; }
            off += (size_t)used;
            int fd = c->fd;
            on_response(c, &r, now);
            if (c->fd != fd) return;                      /* closed: input buffer was reset */
        } else if (avail < 5) {
            break;
        } else {
            rtsp_client_close(c, now);                    /* out of sync */
            return;
        }
    }
    if (c->fd < 0) return;
    memmove(c->ibuf, c->ibuf + off, c->ilen - off);
    c->ilen -= off;
}

int rtsp_client_pollfd(const rtsp_client_t *c, struct pollfd *pfd) {
    if (c->fd < 0) return 0;
    pfd->fd = c->fd;
    pfd->events = POLLIN;
    if (c->state == RTSP_CONNECTING || c->ooff < c->olen) pfd->events |= POLLOUT;
    pfd->revents = 0;
    return 1;
}

void rtsp_client_handle(rtsp_client_t *c, short revents, uint64_t now) {
    if (c->fd < 0) return;
    if (c->state == RTSP_CONNECTING) {
        if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return;
        int err = 0;
        socklen_t l = sizeof err;
        getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &l);
        if (err) { rtsp_client_close(c, now); return; }
        c->state = RTSP_OPTIONS;
        send_req(c, "OPTIONS", c->url, NULL, now);
        return;
    }
    if (revents & (POLLERR | POLLNVAL)) { rtsp_client_close(c, now); return; }
    if (revents & POLLOUT) flush_out(c, now);
    if (c->fd >= 0 && (revents & (POLLIN | POLLHUP))) {
        ssize_t r = recv(c->fd, c->ibuf + c->ilen, sizeof c->ibuf - c->ilen, 0);
        if (r > 0) {
            c->ilen += (size_t)r;
            process_input(c, now);
            if (c->fd >= 0 && c->ilen == sizeof c->ibuf) rtsp_client_close(c, now);   /* frame too big */
        } else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            rtsp_client_close(c, now);
        }
    }
}

void rtsp_client_tick(rtsp_client_t *c, uint64_t now) {
    if (c->state == RTSP_IDLE) {
        if (now >= c->retry_at_ms) start_connect(c, now);
        return;
    }
    if (now - c->last_rtp_ms > STALL_MS) { rtsp_client_close(c, now); return; }
    if (c->state == RTSP_PLAYING && now - c->last_keepalive_ms > KEEPALIVE_MS) {
        c->last_keepalive_ms = now;
        send_req(c, "OPTIONS", c->url, NULL, now);
    }
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `== build/test_rtsp_client` … `40 checks, 0 failed`

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/rtsp_client.* firmware/luckfox/camd/test/test_rtsp_client.c
git commit -m "feat(camd): non-blocking RTSP client with reconnect and stall detection"
```

---

### Task 9: Live hub (fan-out to viewers)

**Files:**
- Create: `firmware/luckfox/camd/src/live_hub.h`, `src/live_hub.c`
- Test: `firmware/luckfox/camd/test/test_live_hub.c`

**Interfaces:**
- Consumes: `au_t`, `h264_params_t` (Task 3); `fmp4_*` (Task 4); `sps_parse`, `sps_codec_string` (Task 2).
- Produces:
  - `hub_io_t {send(conn, binary, data, len), backlog(conn)}`.
  - `live_hub_t`, `HUB_MAX_CLIENTS` (3), `HUB_BACKLOG_MAX` (512 KiB).
  - `int hub_init(live_hub_t*, hub_io_t)`, `void hub_free(live_hub_t*)`.
  - `int hub_add(live_hub_t*, void *conn)`, `void hub_remove(live_hub_t*, void *conn)`, `int hub_count(const live_hub_t*)`.
  - `void hub_on_au(live_hub_t*, const au_t*, const h264_params_t*)`.
  - `void hub_reset_stream(live_hub_t*)`.
- What a viewer receives: the text `{"type":"meta","codec":"avc1.641028","width":1920,"height":1080}`, then the binary init segment, then one binary fragment per frame, always starting at a keyframe.
- The hub holds one frame back so it knows that frame's duration. The latency cost is one frame, about 33 ms.

- [ ] **Step 1: Write the failing test.** Fake connections record what is sent. The test checks that viewers join at a keyframe, that a slow viewer skips to the next keyframe and gets meta and init again, the 3-viewer limit, and that new SPS/PPS cause the init to be re-sent. It also guards one ordering bug: the held frame must go out before the init switches.

```c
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
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_live_hub`
Expected: compile error `live_hub.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/live_hub.h`:
```c
/* Live view fan-out: turns access units into one-frame fMP4 fragments and sends them
 * to up to HUB_MAX_CLIENTS WebSocket clients.
 *
 * A client receives: a JSON text message {"type":"meta",...}, the init segment, then
 * fragments, always starting at a keyframe. A client whose output backlog grows past
 * HUB_BACKLOG_MAX is skipped until the next keyframe (and re-sent meta + init). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "rtp_h264.h"

#define HUB_MAX_CLIENTS 3
#define HUB_BACKLOG_MAX (512u * 1024u)

typedef struct {
    /* returns 0 if queued, -1 if not */
    int (*send)(void *conn, int binary, const void *data, size_t len);
    size_t (*backlog)(void *conn);
} hub_io_t;

typedef enum { HUB_FREE = 0, HUB_WAITING_KEY, HUB_STREAMING } hub_state_t;

typedef struct {
    void *conn;
    hub_state_t state;
    uint64_t skipped;          /* fragments not sent because the client was behind */
} hub_client_t;

typedef struct {
    hub_io_t io;
    hub_client_t clients[HUB_MAX_CLIENTS];
    uint8_t init[1024];
    size_t init_len;
    uint32_t params_version;
    char meta[192];
    /* one access unit held back until the next one tells us its duration */
    uint8_t *pend;
    size_t pend_len;
    uint32_t pend_ts;
    int pend_key;
    int have_pend;
    uint8_t *frag;
    uint32_t seq;
    uint64_t dts;
} live_hub_t;

int hub_init(live_hub_t *h, hub_io_t io);      /* 0, or -1 out of memory */
void hub_free(live_hub_t *h);
int hub_add(live_hub_t *h, void *conn);        /* 0, or -1 if HUB_MAX_CLIENTS reached */
void hub_remove(live_hub_t *h, void *conn);
int hub_count(const live_hub_t *h);
/* Feed every access unit; p is the depacketizer's current SPS/PPS. */
void hub_on_au(live_hub_t *h, const au_t *au, const h264_params_t *p);
/* Forget the held-back frame (call when the RTSP stream restarts). */
void hub_reset_stream(live_hub_t *h);
```

`src/live_hub.c`:
```c
#include "live_hub.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fmp4.h"
#include "h264_sps.h"

#define FRAG_MAX (RTP_H264_AU_MAX + 256)

int hub_init(live_hub_t *h, hub_io_t io) {
    memset(h, 0, sizeof *h);
    h->io = io;
    h->pend = malloc(RTP_H264_AU_MAX);
    h->frag = malloc(FRAG_MAX);
    h->seq = 1;
    return (h->pend && h->frag) ? 0 : -1;
}

void hub_free(live_hub_t *h) {
    free(h->pend);
    free(h->frag);
    h->pend = h->frag = NULL;
}

int hub_add(live_hub_t *h, void *conn) {
    for (int i = 0; i < HUB_MAX_CLIENTS; i++) {
        if (h->clients[i].state == HUB_FREE) {
            h->clients[i] = (hub_client_t){ conn, HUB_WAITING_KEY, 0 };
            return 0;
        }
    }
    return -1;
}

void hub_remove(live_hub_t *h, void *conn) {
    for (int i = 0; i < HUB_MAX_CLIENTS; i++)
        if (h->clients[i].state != HUB_FREE && h->clients[i].conn == conn)
            h->clients[i] = (hub_client_t){ 0 };
}

int hub_count(const live_hub_t *h) {
    int n = 0;
    for (int i = 0; i < HUB_MAX_CLIENTS; i++) n += h->clients[i].state != HUB_FREE;
    return n;
}

void hub_reset_stream(live_hub_t *h) { h->have_pend = 0; }

static void refresh_init(live_hub_t *h, const h264_params_t *p) {
    if (p->version == h->params_version && h->init_len) return;
    size_t n = fmp4_init_segment(h->init, sizeof h->init, p);
    if (n == 0) return;
    sps_info_t si;
    sps_parse(p->sps, p->sps_len, &si);
    char codec[16];
    sps_codec_string(&si, codec);
    snprintf(h->meta, sizeof h->meta, "{\"type\":\"meta\",\"codec\":\"%s\",\"width\":%d,\"height\":%d}",
             codec, si.width, si.height);
    h->init_len = n;
    h->params_version = p->version;
    for (int i = 0; i < HUB_MAX_CLIENTS; i++)        /* everyone needs the new init */
        if (h->clients[i].state == HUB_STREAMING) h->clients[i].state = HUB_WAITING_KEY;
}

static void deliver(live_hub_t *h, const uint8_t *frag, size_t len, int key) {
    for (int i = 0; i < HUB_MAX_CLIENTS; i++) {
        hub_client_t *c = &h->clients[i];
        if (c->state == HUB_FREE) continue;
        if (c->state == HUB_STREAMING && h->io.backlog(c->conn) > HUB_BACKLOG_MAX) c->state = HUB_WAITING_KEY;
        if (c->state == HUB_WAITING_KEY) {
            if (!key || h->io.backlog(c->conn) > HUB_BACKLOG_MAX) { c->skipped++; continue; }
            if (h->io.send(c->conn, 0, h->meta, strlen(h->meta)) != 0 ||
                h->io.send(c->conn, 1, h->init, h->init_len) != 0) { c->skipped++; continue; }
            c->state = HUB_STREAMING;
        }
        if (h->io.send(c->conn, 1, frag, len) != 0) { c->state = HUB_WAITING_KEY; c->skipped++; }
    }
}

void hub_on_au(live_hub_t *h, const au_t *au, const h264_params_t *p) {
    /* The held-back frame was encoded with the previous parameters: send it before
     * switching to a new init segment. */
    if (h->have_pend && h->init_len) {
        uint32_t dur = fmp4_ts_delta(h->pend_ts, au->ts90k);
        fmp4_sample_t s = { h->pend, h->pend_len, dur, h->pend_key };
        size_t n = fmp4_fragment(h->frag, FRAG_MAX, h->seq++, h->dts, &s, 1);
        h->dts += dur;
        if (n) deliver(h, h->frag, n, h->pend_key);
    }
    refresh_init(h, p);
    if (au->len > RTP_H264_AU_MAX) { h->have_pend = 0; return; }
    memcpy(h->pend, au->data, au->len);
    h->pend_len = au->len;
    h->pend_ts = au->ts90k;
    h->pend_key = au->key;
    h->have_pend = 1;
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `== build/test_live_hub` … `23 checks, 0 failed`, and every earlier suite still at 0 failed.

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/live_hub.* firmware/luckfox/camd/test/test_live_hub.c
git commit -m "feat(camd): live hub fan-out with keyframe-aligned joins and slow-viewer skipping"
```

---

### Task 10: camd main, live page, fake camera — end to end on the PC

**Files:**
- Create: `firmware/luckfox/camd/src/web_assets.h`, `src/main.c`
- Create: `firmware/luckfox/camd/tools/embed.py`, `tools/fake_camera.py`
- Create: `firmware/luckfox/camd/web/index.html` (generated once from `web/mockup.html`, then it is the source)

**Interfaces:**
- Consumes: everything above.
- Produces:
  - `build/camd` (host) and the `camd [-c conf] [key=value…]` CLI.
  - HTTP routes: `GET /` (the embedded page, or `web_dir/index.html` when `web_dir` is set), `GET /api/status` → `{"rtsp_connected":bool,"fps":n,"bitrate_kbps":n,"live_clients":n,"lost_packets":n}`, and `GET /live` (WebSocket, 503 when 3 viewers are already connected).
  - Element ids that Plan 2 builds on: `live`, `vfRes`, `vfStats`, `vfDelay`, `recBtn`, `recSub`, `storeUsed`, `meterBar`, `files`, `stRtsp`, `stClock`, `stGaps`, `stViewers`, `conn`.

- [ ] **Step 1: Create the embed tool and its header**

`tools/embed.py`:
```python
#!/usr/bin/env python3
"""Embed a file as a C byte array.

usage: embed.py <input> <symbol> <output.c>
defines: const unsigned char <symbol>[]; const size_t <symbol>_len;
"""
import sys


def main() -> None:
    src, sym, out = sys.argv[1:4]
    data = open(src, "rb").read()
    lines = [
        f"/* generated from {src} by tools/embed.py; do not edit */",
        "#include <stddef.h>",
        f"const unsigned char {sym}[] = {{",
    ]
    for i in range(0, len(data), 16):
        lines.append("  " + ", ".join(f"0x{b:02x}" for b in data[i:i + 16]) + ",")
    lines.append("};")
    lines.append(f"const size_t {sym}_len = {len(data)};")
    with open(out, "w") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
```

`src/web_assets.h`:
```c
/* Generated by tools/embed.py into build/web_assets.c at build time. */
#pragma once
#include <stddef.h>

extern const unsigned char web_index_html[];
extern const size_t web_index_html_len;
```

- [ ] **Step 2: Create `src/main.c`**

```c
/* camd: pulls H.264 from rkipc over RTSP and serves the web UI + live view.
 *
 * usage: camd [-c /userdata/camd.conf] [key=value ...]
 * Command-line key=value pairs override the config file (see config.h). */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "config.h"
#include "http.h"
#include "live_hub.h"
#include "rtp_h264.h"
#include "rtsp_client.h"
#include "web_assets.h"
#include "ws.h"

typedef struct {
    cfg_t cfg;
    rtsp_client_t rtsp;
    rtp_h264_t rtp;
    live_hub_t hub;
    http_server_t http;
    uint32_t rtsp_gen;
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

/* ---- media path ---- */

static void on_au(void *ctx, const au_t *au) {
    app_t *a = ctx;
    a->win_frames++;
    a->win_bytes += au->len;
    hub_on_au(&a->hub, au, &a->rtp.params);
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

static void serve_status(app_t *a, http_conn_t *c) {
    char json[256];
    int n = snprintf(json, sizeof json,
                     "{\"rtsp_connected\":%s,\"fps\":%.1f,\"bitrate_kbps\":%.0f,\"live_clients\":%d,"
                     "\"lost_packets\":%llu}",
                     a->rtsp.state == RTSP_PLAYING ? "true" : "false", a->fps, a->kbps, hub_count(&a->hub),
                     (unsigned long long)a->rtp.lost_packets);
    http_respond(c, 200, "application/json", json, (size_t)n);
}

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)s;
    app_t *a = ctx;
    int get = strcmp(r->method, "GET") == 0;
    if (get && strcmp(r->path, "/") == 0) {
        serve_index(a, c);
    } else if (get && strcmp(r->path, "/api/status") == 0) {
        serve_status(a, c);
    } else if (get && strcmp(r->path, "/live") == 0) {
        if (hub_count(&a->hub) >= HUB_MAX_CLIENTS) { http_respond(c, 503, "text/plain", "too many viewers\n", 17); return; }
        if (http_ws_accept(c, r) != 0) { http_respond(c, 400, "text/plain", "websocket only\n", 15); return; }
        hub_add(&a->hub, c);
    } else {
        http_respond(c, 404, "text/plain", "not found\n", 10);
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
        fprintf(stderr, "camd: rtsp=%s fps=%.1f kbps=%.0f viewers=%d lost=%llu dropped=%llu\n",
                a->rtsp.state == RTSP_PLAYING ? "playing" : "down", a->fps, a->kbps, hub_count(&a->hub),
                (unsigned long long)a->rtp.lost_packets, (unsigned long long)a->rtp.dropped_aus);
    }
}

int main(int argc, char **argv) {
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
    if (rtsp_client_init(&a->rtsp, a->cfg.rtsp_url, on_rtp, on_param, a) != 0) {
        fprintf(stderr, "camd: bad rtsp_url '%s' (numeric IPv4 only)\n", a->cfg.rtsp_url);
        return 2;
    }
    if (http_server_init(&a->http, "0.0.0.0", a->cfg.http_port, on_request, NULL, on_close, a) != 0) {
        fprintf(stderr, "camd: cannot listen on port %d: %s\n", a->cfg.http_port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "camd: http on :%d, camera %s\n", a->cfg.http_port, a->cfg.rtsp_url);

    a->win_start_ms = a->last_log_ms = now_ms();
    while (!stop_requested) {
        uint64_t now = now_ms();
        rtsp_client_tick(&a->rtsp, now);
        struct pollfd pfd[HTTP_MAX_CONNS + 2];
        size_t n = 0;
        int have_rtsp = rtsp_client_pollfd(&a->rtsp, &pfd[0]);
        if (have_rtsp) n = 1;
        size_t hn = http_server_pollfds(&a->http, pfd + n, HTTP_MAX_CONNS + 1);
        int r = poll(pfd, n + hn, 50);
        if (r < 0 && errno != EINTR) { perror("camd: poll"); break; }
        now = now_ms();
        if (r > 0) {
            if (have_rtsp && pfd[0].revents) rtsp_client_handle(&a->rtsp, pfd[0].revents, now);
            http_server_handle(&a->http, pfd + n, hn);
        }
        update_stats(a, now);
    }

    fprintf(stderr, "camd: stopping\n");
    http_server_free(&a->http);
    rtsp_client_close(&a->rtsp, now_ms());
    hub_free(&a->hub);
    rtp_h264_free(&a->rtp);
    return 0;
}
```

- [ ] **Step 3: Derive `web/index.html` from the approved mockup.** The script below:

- removes the mockup-only state switcher and the fake scene;
- puts a real `<video>` in the viewfinder;
- shows the recording controls as disabled (Plan 2 enables them);
- replaces the fake-data script with the live player. The player uses MSE, or ManagedMediaSource on iOS. It stays at the live edge, trims to about 10 s, reconnects every 2 s, and polls status every 2 s.

Save the script to `/tmp/make_index_v1.py`, run it once from `firmware/luckfox/camd/`, and do **not** commit the script. From now on `web/index.html` is the source.

```python
#!/usr/bin/env python3
"""One-off: derive web/index.html (live view build) from the approved web/mockup.html.

Keeps the mockup's markup and CSS, removes the mockup-only parts, puts a real <video>
in the viewfinder and replaces the fake-data script with the live player.
Save as /tmp/make_index_v1.py and run once from firmware/luckfox/camd/:  python3 /tmp/make_index_v1.py
"""
import re

SRC, DST = "web/mockup.html", "web/index.html"

LIVE_SCRIPT = r"""<script>
(() => {
  const $ = (id) => document.getElementById(id);
  const body = document.body;

  // ---- theme: two-state toggle, stored only when it differs from the system (spec 9.1) ----
  const meta = document.querySelector('meta[name="color-scheme"]');
  const sysDark = matchMedia('(prefers-color-scheme: dark)');
  const rendered = () => meta.content === 'light dark' ? (sysDark.matches ? 'dark' : 'light') : meta.content;
  $('themeBtn').addEventListener('click', () => {
    const target = rendered() === 'dark' ? 'light' : 'dark';
    const system = sysDark.matches ? 'dark' : 'light';
    try {
      if (target === system) localStorage.removeItem('color-scheme');
      else localStorage.setItem('color-scheme', target);
    } catch {}
    meta.content = target === system ? 'light dark' : target;
  });
  addEventListener('storage', (e) => { if (e.key === 'color-scheme') meta.content = e.newValue ?? 'light dark'; });

  // ---- rule-of-thirds grid ----
  $('gridBtn').addEventListener('click', (e) => {
    const on = e.currentTarget.getAttribute('aria-pressed') !== 'true';
    e.currentTarget.setAttribute('aria-pressed', String(on));
    $('thirds').hidden = !on;
  });

  // ---- live view: fMP4 over WebSocket into MSE / ManagedMediaSource ----
  const video = $('live');
  const MS = window.ManagedMediaSource || window.MediaSource;
  let ws = null, ms = null, sb = null, queue = [], codec = '', retry = 0;

  const setLive = (state) => { body.dataset.live = state; };   // ok | unsupported | offline

  function teardown() {
    queue = [];
    sb = null;
    if (ms && ms.readyState === 'open') { try { ms.endOfStream(); } catch {} }
    ms = null;
    video.removeAttribute('src');
    video.load();
  }

  function pump() {
    if (!sb || sb.updating || !queue.length) return;
    try {
      sb.appendBuffer(queue.shift());
    } catch (e) {
      if (e.name === 'QuotaExceededError') trim(true); else reconnect();
    }
  }

  function trim(force) {
    if (!sb || sb.updating || !video.buffered.length) return;
    const start = video.buffered.start(0), t = video.currentTime;
    if (force || t - start > 10) { try { sb.remove(start, Math.max(start, t - 4)); } catch {} }
  }

  function openSource(newCodec) {
    teardown();
    codec = newCodec;
    const type = `video/mp4; codecs="${codec}"`;
    if (!MS || !MS.isTypeSupported(type)) { setLive('unsupported'); return false; }
    const src = new MS();
    ms = src;
    if (window.ManagedMediaSource && src instanceof window.ManagedMediaSource) video.disableRemotePlayback = true;
    src.addEventListener('sourceopen', () => {
      if (ms !== src) return;
      sb = src.addSourceBuffer(type);
      sb.mode = 'segments';
      sb.addEventListener('updateend', () => { pump(); trim(false); });
      pump();
    });
    video.src = URL.createObjectURL(src);
    video.play().catch(() => {});
    return true;
  }

  function connect() {
    clearTimeout(retry);
    if (!MS) { setLive('unsupported'); return; }
    ws = new WebSocket(`${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/live`);
    ws.binaryType = 'arraybuffer';
    ws.onmessage = (ev) => {
      if (typeof ev.data === 'string') {
        const m = JSON.parse(ev.data);
        if (m.type === 'meta') {
          $('vfRes').textContent = `${m.width}×${m.height}`;
          if (m.codec !== codec || !ms) { if (!openSource(m.codec)) ws.close(); }
        }
        return;
      }
      if (body.dataset.live !== 'ok') setLive('ok');
      queue.push(ev.data);
      if (queue.length > 90) { reconnect(); return; }   // ~3 s behind: start over at a keyframe
      pump();
    };
    ws.onclose = () => reconnect();
  }

  function reconnect() {
    if (ws) { ws.onclose = null; ws.onmessage = null; ws.close(); ws = null; }
    if (body.dataset.live !== 'unsupported') setLive('offline');
    teardown();
    codec = '';
    clearTimeout(retry);
    retry = setTimeout(connect, 2000);
  }

  // stay at the live edge and show how far behind we are
  setInterval(() => {
    if (!video.buffered.length) return;
    const end = video.buffered.end(video.buffered.length - 1);
    const delay = end - video.currentTime;
    if (delay > 1.0) video.currentTime = end - 0.15;
    if (video.paused) video.play().catch(() => {});
    $('vfDelay').textContent = `Delay ${Math.max(0, delay).toFixed(1)} s`;
  }, 500);

  // ---- camera status ----
  async function pollStatus() {
    try {
      const r = await fetch('/api/status', { cache: 'no-store' });
      const s = await r.json();
      $('vfStats').textContent = `${Math.round(s.fps)} fps\u00a0\u00a0 ${(s.bitrate_kbps / 1000).toFixed(1)} Mbps`;
      $('conn').textContent = s.rtsp_connected ? 'Camera connected' : 'No picture';
      $('conn').dataset.state = s.rtsp_connected ? 'on' : 'off';
      $('stRtsp').textContent = s.rtsp_connected ? 'OK' : 'Lost, reconnecting';
      $('stRtsp').className = s.rtsp_connected ? '' : 'bad';
      $('stViewers').textContent = String(s.live_clients);
      if (!s.rtsp_connected && body.dataset.live === 'ok') setLive('offline');
    } catch {
      $('conn').textContent = 'Camera unreachable';
      $('conn').dataset.state = 'off';
    }
  }
  setInterval(pollStatus, 2000);
  pollStatus();
  connect();
})();
</script>"""


def sub_once(pattern, repl, text, flags=re.S):
    new, n = re.subn(pattern, lambda _m: repl, text, count=1, flags=flags)
    assert n == 1, f"pattern not found: {pattern[:60]}"
    return new


def main():
    s = open(SRC, encoding="utf-8").read()
    # mockup-only state switcher (markup + CSS) and fake scene
    s = sub_once(r"\n\s*<details class=\"demo\">.*?</details>", "", s)
    s = sub_once(r"/\* mockup-only state switcher \*/\n\.demo \{.*?\.demo label \{[^}]*\}\n", "", s)
    s = sub_once(r"^\.scene \{.*?\n\}\n", "", s, flags=re.S | re.M)
    s = s.replace(".vf video, .vf .scene {", ".vf video {")
    s = sub_once(r"\.head \.conn \{ color: var\(--muted\); font-size: var\(--step--1\); \}",
                 ".head .conn { color: var(--muted); font-size: var(--step--1); margin-left: auto; }", s)
    s = sub_once(r"<div class=\"scene\" aria-hidden=\"true\"></div>\s*<!-- real build:.*?-->",
                 '<video id="live" muted playsinline autoplay disablepictureinpicture></video>', s)
    s = sub_once(r'<span class="num" id="vfStats">.*?</span>',
                 '<span class="num"><span id="vfRes">—</span> &nbsp; <span id="vfStats">— fps</span></span>', s)
    s = sub_once(r'<span class="num" id="vfDelay">.*?</span>', '<span class="num" id="vfDelay">Delay — s</span>', s)
    s = sub_once(r'<dd id="stClock" class="num">.*?</dd>', '<dd id="stClock" class="num">—</dd>', s)
    s = sub_once(r'<dd id="stGaps" class="num">.*?</dd>', '<dd id="stGaps" class="num">—</dd>', s)
    s = sub_once(r'<dt>Live viewers</dt><dd class="num">1</dd>', '<dt>Live viewers</dt><dd id="stViewers" class="num">—</dd>', s)
    # recording arrives in plan 2: show the controls, disabled
    s = sub_once(r'<button type="button" class="rec-btn" id="recBtn">', '<button type="button" class="rec-btn" id="recBtn" disabled>', s)
    s = sub_once(r'<span class="sub" id="recSub">Not recording</span>', '<span class="sub" id="recSub">Recording comes in the next build</span>', s)
    s = sub_once(r'<p class="num" id="storeUsed"></p>', '<p class="num" id="storeUsed">—</p>', s)
    s = sub_once(r'<span id="meterBar"></span>', '<span id="meterBar" style="width:0"></span>', s)
    s = sub_once(r'<ul class="files-list" id="files"></ul>',
                 '<ul class="files-list" id="files"><li class="empty">Recording comes in the next build.</li></ul>', s)
    s = sub_once(r'<script>\n\(\(\) => \{\n  const \$ = .*?\}\)\(\);\n</script>', LIVE_SCRIPT, s)
    open(DST, "w", encoding="utf-8").write(s)
    print(f"wrote {DST} ({len(s)} bytes)")


if __name__ == "__main__":
    main()
```

Run: `python3 /tmp/make_index_v1.py && grep -c 'class="demo"\|class="scene"' web/index.html`
Expected: `wrote web/index.html (42970 bytes)` then `0`

- [ ] **Step 4: Build for the host**

Run: `make test && make host`
Expected: every suite at 0 failed, and `build/camd` is linked with no warnings.

- [ ] **Step 5: Create the fake camera**

`tools/fake_camera.py`:
```python
#!/usr/bin/env python3
"""Minimal RTSP camera for developing camd without the board.

Serves an Annex-B H.264 file in a loop at 30 fps over RTSP/TCP-interleaved,
the way rkipc does (SPS/PPS in-band before every IDR, FU-A for big NALs).

usage: fake_camera.py [--port 8554] [--fps 30] file.h264
then:  build/camd rtsp_url=rtsp://127.0.0.1:8554/live/0 http_port=8080 web_dir=web
"""
import argparse
import base64
import re
import socket
import threading
import time

MTU = 1400


def load_frames(path):
    data = open(path, "rb").read()
    starts = [m.start() for m in re.finditer(b"\x00\x00\x01", data)]
    nals = []
    for i, s in enumerate(starts):
        end = starts[i + 1] if i + 1 < len(starts) else len(data)
        nals.append(data[s + 3:end].rstrip(b"\x00"))
    frames, cur, sps, pps = [], [], None, None
    for n in nals:
        t = n[0] & 0x1F
        if t == 7 and sps is None:
            sps = n
        if t == 8 and pps is None:
            pps = n
        cur.append(n)
        if t in (1, 5):          # one slice per frame
            frames.append(cur)
            cur = []
    return frames, sps, pps


def packets(nal, marker_last):
    if len(nal) <= MTU:
        return [(nal, marker_last)]
    out, off = [], 1
    while off < len(nal):
        chunk = nal[off:off + MTU]
        start, end = off == 1, off + len(chunk) == len(nal)
        hdr = bytes([(nal[0] & 0xE0) | 28, (start << 7) | (end << 6) | (nal[0] & 0x1F)])
        out.append((hdr + chunk, marker_last and end))
        off += len(chunk)
    return out


def serve(conn, args, frames, sps, pps):
    buf = b""
    cseq = "0"
    playing = False

    def reply(extra="", body=""):
        msg = f"RTSP/1.0 200 OK\r\nCSeq: {cseq}\r\n{extra}"
        if body:
            msg += f"Content-Type: application/sdp\r\nContent-Length: {len(body)}\r\n"
        conn.sendall((msg + "\r\n" + body).encode())

    while not playing:
        data = conn.recv(4096)
        if not data:
            return
        buf += data
        while b"\r\n\r\n" in buf:
            head, buf = buf.split(b"\r\n\r\n", 1)
            lines = head.decode().split("\r\n")
            method, url = lines[0].split(" ")[:2]
            cseq = next((l.split(":", 1)[1].strip() for l in lines if l.lower().startswith("cseq")), "0")
            if method == "DESCRIBE":
                sprop = base64.b64encode(sps).decode() + "," + base64.b64encode(pps).decode()
                sdp = ("v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=fake\r\nt=0 0\r\nm=video 0 RTP/AVP 96\r\n"
                       "a=rtpmap:96 H264/90000\r\n"
                       f"a=fmtp:96 packetization-mode=1;sprop-parameter-sets={sprop}\r\na=control:track1\r\n")
                reply(f"Content-Base: {url}/\r\n", sdp)
            elif method == "SETUP":
                reply("Session: 1234;timeout=60\r\nTransport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")
            elif method == "PLAY":
                reply("Session: 1234\r\n")
                playing = True
            else:
                reply("Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN\r\n")

    conn.setblocking(False)
    seq, ts, i = 0, 0, 0
    t0 = time.monotonic()
    while True:
        frame = frames[i % len(frames)]
        pk = []
        for j, nal in enumerate(frame):
            pk += packets(nal, j == len(frame) - 1)
        for payload, marker in pk:
            rtp = bytes([0x80, (marker << 7) | 96, (seq >> 8) & 0xFF, seq & 0xFF]) + ts.to_bytes(4, "big") + b"\xab" * 4
            seq = (seq + 1) & 0xFFFF
            pkt = b"$\x00" + len(rtp + payload).to_bytes(2, "big") + rtp + payload
            try:
                conn.sendall(pkt)
            except BlockingIOError:
                conn.setblocking(True)
                conn.sendall(pkt)
                conn.setblocking(False)
            except OSError:
                return
        try:                     # swallow keepalives
            while conn.recv(4096):
                pass
        except BlockingIOError:
            pass
        except OSError:
            return
        i += 1
        ts = (ts + 90000 // args.fps) & 0xFFFFFFFF
        delay = t0 + i / args.fps - time.monotonic()
        if delay > 0:
            time.sleep(delay)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=8554)
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("file")
    args = ap.parse_args()
    frames, sps, pps = load_frames(args.file)
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", args.port))
    srv.listen(4)
    print(f"fake camera: rtsp://127.0.0.1:{args.port}/live/0 ({len(frames)} frames, looping)", flush=True)
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=serve, args=(conn, args, frames, sps, pps), daemon=True).start()


if __name__ == "__main__":
    main()
```

- [ ] **Step 6: End-to-end check on the PC (no board needed)**

Terminal 1: `python3 tools/fake_camera.py --port 8554 test/fixtures/testsrc_640x360_30fps_4s.h264`
Terminal 2: `./build/camd -c /dev/null rtsp_url=rtsp://127.0.0.1:8554/live/0 http_port=8080 web_dir=web`
Terminal 3: `curl -s localhost:8080/api/status`
Expected: within about 3 s, `{"rtsp_connected":true,"fps":29.9,…,"lost_packets":0}`

Open `http://127.0.0.1:8080/` in Chrome. Expected:

- the test pattern plays in the viewfinder, filling the frame (letterboxed, because the fixture is 640×360);
- the overlay shows `640×360  30 fps  0.3 Mbps` and `Delay 0.1–0.3 s`;
- Camera status shows Video signal `OK` and Live viewers `1`;
- stopping the fake camera switches the view to "No picture from the camera". Restarting it brings the picture back within about 5 s without a page reload.

Reference result from plan authoring: headless Chrome reported `currentTime` advancing 3.0 s per 3 s of wall time, `readyState` 4, and a delay of 0.2 s.

- [ ] **Step 7: Commit**

```bash
git add firmware/luckfox/camd/src/main.c firmware/luckfox/camd/src/web_assets.h firmware/luckfox/camd/tools/embed.py \
        firmware/luckfox/camd/tools/fake_camera.py firmware/luckfox/camd/web/index.html
git commit -m "feat(camd): main loop, status API and live view page; fake camera for dev"
```

---

### Task 11: Live view from the real board

**Files:** none new. This task builds and runs what exists.

**Interfaces:**
- Consumes: `make arm` (Task 1 Makefile) and the whole of Task 10.
- Produces: a verified `build/camd-arm`. Plan 3 adds deploy and autostart, so here camd runs by hand on port 8080.

- [ ] **Step 1: Point camd on the PC at the board first.** This isolates network and RTSP issues from ARM issues.

Run: `./build/camd -c /dev/null rtsp_url=rtsp://172.32.0.93/live/0 http_port=8080 web_dir=web`, then open `http://127.0.0.1:8080/`.
Expected:

- the camera picture appears;
- the overlay shows `1920×1080  30 fps  ~0.6–2.0 Mbps`;
- `/api/status` shows `"lost_packets":0` after 1 minute.

If DESCRIBE fails, run `ffprobe -rtsp_transport tcp rtsp://172.32.0.93/live/0` to confirm that rkipc is up.

- [ ] **Step 2: Cross-compile camd**

Run: `make arm && file build/camd-arm && ls -l build/camd-arm`
Expected: `ARM, EABI5 … statically linked`, roughly 1 MB in size.

- [ ] **Step 3: Run it on the board**

```bash
scp build/camd-arm luckfox:/root/camd
ssh luckfox '/root/camd -c /dev/null http_port=8080 > /tmp/camd.log 2>&1 &'
curl -s http://172.32.0.93:8080/api/status
```
Expected: `"rtsp_connected":true` and `"fps":` 29–30.

- [ ] **Step 4: Watch it in browsers.** Open `http://172.32.0.93:8080/` in Chrome on the PC. If a phone or iPad can reach the board over USB tethering or the PC's network, try those too. Otherwise wait for the C3 WiFi.

Expected:

- 1080p live with `Delay` ≤ 1.0 s;
- moving a hand in front of the lens shows up with no visible lag beyond about 1 s;
- the Grid toggle works;
- the theme toggle works.

- [ ] **Step 5: Check the resource budget on the board**

Run: `ssh luckfox 'grep VmRSS /proc/$(pidof camd)/status; top -b -n 1 | grep -E "camd|rkipc"'`
Expected: camd `VmRSS` ≤ 4096 kB with 1 viewer and CPU ≤ 15 %. Record the numbers in the commit message.

- [ ] **Step 6: Stop it and record the result**

```bash
ssh luckfox 'killall camd'
git commit --allow-empty -m "test(camd): live view verified on board — <fps> fps, delay <d> s, RSS <kB> kB, CPU <pct>%"
```

---

## Plan 2 and Plan 3 (written after this plan lands)

- **Plan 2: Recording and files.**
  - Spike first: seeking in `<video src>` on Chrome and Safari for an fMP4 without `sidx` (spec §5.4).
  - `recorder` (sessions, 5-minute parts with continuous `tfdt`/`seq`, writer thread with a 2 MiB queue, `fdatasync` every 5 s, gap counter, space guards).
  - `storage` (scan, name validation, delete, the virtual concatenation map), `sendfile` + `Range` in `http`.
  - `/api/record/*`, `/api/time`, `/api/sessions`, `/files/*`.
  - The UI wiring of the mockup's recording, storage, recordings and player parts.
- **Plan 3: Deploy and acceptance.**
  - `make deploy` and `make deploy-rkipc`, the inittab respawn entry.
  - Acceptance checks A1–A10 from spec §8.5.
