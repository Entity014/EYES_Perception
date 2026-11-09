# camd Plan 2: Recording, Files and Playback — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make the Record button work. Recordings go to the board's card as sessions of 5-minute fMP4 parts, and the web page can list, play (with seeking), download (a single part, or a whole session joined into one file) and delete them. The page also sets the camera clock.

**Architecture:**
- `recorder` runs on the existing poll loop and turns access units into one fMP4 fragment per GOP.
- A new `writer` thread does all SD-card I/O: open, write, fdatasync every 5 s, close, and append to the index.
- `storage` maps the folder layout `<rec_dir>/<id>/NNN.mp4` plus an index file to sessions. It also builds the byte extents that join parts (spec §5.3).
- `http` gains a file-body path, `sendfile` over a list of extents with Range. Neither a single part nor a joined session is ever copied through memory.
- The new `api` module owns every `/api/*` and `/files/*` route, so the whole recording flow can be tested over real sockets without a camera.

**Tech Stack:** C11 + pthreads (static glibc for ARMv7 hard-float), GNU make, Python 3 (build/dev tools), ffmpeg/ffprobe (test oracle), Node 20 + headless Chrome (UI checks through the DevTools protocol), vanilla JS.

**Spec:** `docs/superpowers/specs/2026-11-09-luckfox-camd-design.md`. Plan 1 is `docs/superpowers/plans/2026-11-09-camd-plan1-live-view.md` and is done on `feat/luckfox-camd`.

## Global Constraints

- Everything from Plan 1's Global Constraints still holds: C11 with `-Wall -Wextra -Werror`, no third-party libraries, a static ARMv7 binary, camd RSS ≤ 4 MB, rkipc untouched, English UI, Chrome/Safari 17.1+.
- **Board safety:** never read or write `/dev/mmcblk1` raw. Files only.
- Config defaults (spec §8.3): `rec_dir=/rec`, `segment_sec=300` (minimum 10), `min_free_mb=200`, `max_used_mb=4500`.
- Recording starts only from the web button, never at boot. A new SPS/PPS ends the session and the next one starts at the next keyframe.
- Session id: `NNNNN_YYYYMMDD-HHMMSS`, or `NNNNN_notime` when the clock is before 2024-01-01. The time is **UTC**. Parts are `001.mp4`…`999.mp4`. `index` lines read `NNN duration_ms`.
- Every part of a session has a byte-identical init segment. `mfhd` sequence numbers and `tfdt` continue across parts.
- Writer queue 2 MiB (`REC_QUEUE_MAX`), fdatasync every 5000 ms (`REC_SYNC_MS`), GOP buffer cap 1 MiB (`REC_GOP_MAX`). A GOP that does not fit is dropped and counted in `gaps`. The main loop never blocks on the card.
- Space guards: stop with `disk_full` when free < `min_free_mb`, `quota` when recorded bytes > `max_used_mb`, `write_error` on any write failure. Nothing is ever deleted automatically.
- Paths come only from validated names (`store_valid_id`, `store_parse_part`). There is no percent-decoding, and `..` can never form a path.
- File responses use `Accept-Ranges: bytes` and `Content-Disposition: inline|attachment` (`?dl=1`). A whole session, or the part being recorded, returns 409 while recording.
- Requests with `Transfer-Encoding` are rejected (400).
- Work in `firmware/luckfox/camd/` on branch `feat/luckfox-camd`. Stage only explicit camd and docs paths: the user keeps unrelated uncommitted files under `firmware/tools/usb-viewer/`. Commit after every task.

## Seek spike (done while writing this plan, 2026-11-09)

A 300 s / 30 MB fMP4 written by camd's own `fmp4` writer (no `sidx`, mvhd duration 0) was served by a Range server throttled to 1 MB/s, about the expected rate over the ESP32-C3 link. In headless Chrome:

- duration was reported as 300 s;
- seeks to 250 s, 5 s and 299 s took 14–17 ms each;
- the whole session used 11 Range requests.

**The `sidx` fallback of spec §5.4 is not needed for Chrome.** Safari could not be tested (no Apple device), so Plan 3's acceptance check A4 covers it. Task 1 records this in the spec.

## File Structure

```
firmware/luckfox/camd/
  Makefile                 + -D_FILE_OFFSET_BITS=64 -pthread; test helpers; header deps
  src/
    extent.h        NEW    extent_t {path, off, len} + extent_slice()
    http.{h,c}      MOD    http_respond_ex, http_respond_extents (sendfile), http_parse_range,
                           http_conn_busy, Transfer-Encoding rejected
    fmp4.{h,c}      MOD    fmp4_probe_file(): init length + playable duration of a file
    storage.{h,c}   NEW    names, listing, index, joined extents, delete
    writer.{h,c}    NEW    SD writer thread
    recorder.{h,c}  NEW    sessions/parts/GOP fragments/space guards
    api.{h,c}       NEW    /api/* and /files/* routes
    main.c          MOD    wires recorder + api; clock functions; shutdown closes the part
  test/
    fixture.{h,c}   NEW    fixture as samples + fx_write_part()
    test_http_files.c, test_storage.c, test_writer.c, test_recorder.c, test_api.c   NEW
    test_fmp4.c     MOD    + probe test
  tools/
    cdp_live_check.mjs     NEW  live-view check via Chrome DevTools protocol
    cdp_record_check.mjs   NEW  record/list/play/download/delete check via DevTools
  web/index.html    MOD    full UI wired to the API (generated once by a script in Task 8)
docs/superpowers/specs/2026-11-09-luckfox-camd-design.md   MOD (Task 1)
```

---

### Task 1: Record the spike result and the UTC naming in the spec

**Files:**
- Modify: `docs/superpowers/specs/2026-11-09-luckfox-camd-design.md` (lines quoted below)

**Interfaces:** none (docs only).

- [ ] **Step 1: Apply these three exact replacements**

Replacement 1: replace the line
```
  - The timestamp is local time. If the clock is unset (year < 2024), the name becomes `NNNNN_notime`.
```
with
```
  - The timestamp is UTC: the board has no time zone configured, and the page shows times in the viewer's local time. If the clock is unset (before 2024-01-01), the name becomes `NNNNN_notime`.
```
Replacement 2: replace these lines (the risk paragraph in §5.4)
```
**Open risk, spiked first (§8.1):**
```
through the line that starts with `- **Fallback:**`, with
```
**Seek spike result (2026-11-09):**

- Setup: a 300 s / 30 MB fMP4 from this writer (no `sidx`), served with Range at 1 MB/s.
- Chrome reported the full duration and seeked anywhere in 14–17 ms, using 11 Range requests in total. No index is needed for Chrome.
- Safari is unverified; Plan 3's acceptance check A4 covers it.
- If Safari fails, the fallback stays as designed: the writer appends each fragment's `(offset, size, dts)` to a sidecar `NNN.idx` file. The server then serves `init + generated sidx + fragments`, with Range mapped across the inserted box.
```
Replacement 3: in §8.1 item 2, append this sentence to the end of the paragraph:
```
 Done 2026-11-09 for Chrome (passes; see §5.4); Safari moves to acceptance check A4.
```

- [ ] **Step 2: Check and commit**

Run: `grep -n "Seek spike result\|The timestamp is UTC\|Safari moves to acceptance" docs/superpowers/specs/2026-11-09-luckfox-camd-design.md`
Expected: three matching lines.

```bash
git add docs/superpowers/specs/2026-11-09-luckfox-camd-design.md
git commit -m "docs(luckfox): seek spike passed in Chrome; session names are UTC"
```

---

### Task 2: File bodies over HTTP — sendfile, extents, Range

**Files:**
- Modify: `firmware/luckfox/camd/Makefile` (whole file below)
- Create: `firmware/luckfox/camd/src/extent.h`
- Modify: `firmware/luckfox/camd/src/http.h`, `src/http.c` (whole files below)
- Test: `firmware/luckfox/camd/test/test_http_files.c`

**Interfaces:**
- Consumes: the Plan 1 `http` server.
- Produces:
  - `extent_t {char path[EXTENT_PATH_MAX]; uint64_t off, len;}`, `EXTENT_PATH_MAX` (192), and `size_t extent_slice(const extent_t *in, size_t n, uint64_t start, uint64_t end, extent_t *out)`. `end` is inclusive.
  - `void http_respond_ex(http_conn_t*, int status, const char *ctype, const char *extra_headers, const void *body, size_t len)`. `extra_headers` are lines ending in `\r\n` that replace the default `Cache-Control: no-store`.
  - `void http_respond_extents(http_conn_t*, int status, const char *ctype, const char *extra_headers, const extent_t *ext, size_t n, uint64_t total)`.
  - `int http_parse_range(const char *range, uint64_t total, uint64_t *start, uint64_t *end)`. Returns 0 to send everything, 1 for a single satisfiable range, -1 for 416.
  - `int http_conn_busy(const http_conn_t*)`.
  - `http_req_t.chunked`.
  - `http_conn_backlog()` keeps its meaning: in-memory bytes only. The live hub uses it.

Behaviour:

- File bytes go `sendfile()` → socket in chunks of up to 256 KiB, and never pass through the output buffer.
- One response is in flight per connection, now counting file bodies too.
- A file that cannot be opened, or that shrinks, aborts the connection after the headers.

- [ ] **Step 1: Replace the Makefile.** Everything is as in Plan 1 except `CFLAGS_COMMON`, `TEST_HELPERS` and the test-rule header dependencies:

```make
# camd: Luckfox Pico Mini A camera daemon.
#   make test   build + run host unit tests (ASan/UBSan)
#   make host   build camd for this PC (runs against the board's RTSP)
#   make arm    static ARMv7 hard-float binary for the board
#   make arm-smoke  toolchain check binary (run it on the board)

BUILD   := build
CFLAGS_COMMON := -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -pthread -Wall -Wextra -Werror -Isrc -I$(BUILD)
HOST_CC := cc
HOST_CFLAGS := $(CFLAGS_COMMON) -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer
ARM_CC  := arm-linux-gnueabihf-gcc
ARM_CFLAGS := $(CFLAGS_COMMON) -O2 -static -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard

LIB_SRC := $(filter-out src/main.c,$(wildcard src/*.c))
TESTS   := $(patsubst test/%.c,$(BUILD)/%,$(wildcard test/test_*.c))
TEST_HELPERS := $(wildcard test/annexb.c test/fixture.c)

.PHONY: all test host arm arm-smoke clean
all: test

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/web_assets.c: tools/embed.py $(wildcard web/index.html) | $(BUILD)
	python3 tools/embed.py web/index.html web_index_html $@

$(BUILD)/test_%: test/test_%.c $(LIB_SRC) $(TEST_HELPERS) $(wildcard src/*.h) $(wildcard test/*.h) | $(BUILD)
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

- [ ] **Step 2: Write the failing test**

`test/test_http_files.c`:
```c
#include "test.h"
#include "http.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static char dir[64];
static char path_a[128], path_b[128], path_big[128];
#define BIG (2u * 1024u * 1024u + 12345u)

static void write_file(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb"); fwrite(data, 1, n, f); fclose(f);
}

static void setup(void) {
    snprintf(dir, sizeof dir, "/tmp/camd-httpfiles-XXXXXX");
    if (!mkdtemp(dir)) { perror("mkdtemp"); exit(1); }
    snprintf(path_a, sizeof path_a, "%s/a", dir);
    snprintf(path_b, sizeof path_b, "%s/b", dir);
    snprintf(path_big, sizeof path_big, "%s/big", dir);
    write_file(path_a, "0123456789", 10);
    write_file(path_b, "abcdefghij", 10);
    uint8_t *big = malloc(BIG);
    for (size_t i = 0; i < BIG; i++) big[i] = (uint8_t)(i * 7 + (i >> 9));
    write_file(path_big, big, BIG);
    free(big);
}

static void teardown(void) {
    unlink(path_a); unlink(path_b); unlink(path_big); rmdir(dir);
}

static void parses_ranges(void) {
    uint64_t a, b;
    CHECK_EQ(http_parse_range("bytes=0-99", 1000, &a, &b), 1); CHECK_EQ(a, 0); CHECK_EQ(b, 99);
    CHECK_EQ(http_parse_range("bytes=500-", 1000, &a, &b), 1); CHECK_EQ(a, 500); CHECK_EQ(b, 999);
    CHECK_EQ(http_parse_range("bytes=-100", 1000, &a, &b), 1); CHECK_EQ(a, 900); CHECK_EQ(b, 999);
    CHECK_EQ(http_parse_range("bytes=-5000", 1000, &a, &b), 1); CHECK_EQ(a, 0);
    CHECK_EQ(http_parse_range("bytes=900-5000", 1000, &a, &b), 1); CHECK_EQ(b, 999);   /* clamped */
    CHECK_EQ(http_parse_range("bytes=1000-", 1000, &a, &b), -1);                     /* past the end */
    CHECK_EQ(http_parse_range("bytes=-0", 1000, &a, &b), -1);
    CHECK_EQ(http_parse_range("", 1000, &a, &b), 0);
    CHECK_EQ(http_parse_range("bytes=0-1,5-6", 1000, &a, &b), 0);                    /* multi: send all */
    CHECK_EQ(http_parse_range("bytes=9-3", 1000, &a, &b), 0);
    CHECK_EQ(http_parse_range("items=0-1", 1000, &a, &b), 0);
}

static void slices_extents(void) {
    extent_t in[3] = { { "x", 0, 10 }, { "y", 100, 5 }, { "z", 0, 20 } }, out[3];
    size_t n = extent_slice(in, 3, 0, 34, out);         /* everything */
    CHECK_EQ(n, 3);
    n = extent_slice(in, 3, 8, 11, out);                /* x[8..9] + y[100..101] */
    CHECK_EQ(n, 2);
    CHECK_STR(out[0].path, "x"); CHECK_EQ(out[0].off, 8); CHECK_EQ(out[0].len, 2);
    CHECK_STR(out[1].path, "y"); CHECK_EQ(out[1].off, 100); CHECK_EQ(out[1].len, 2);
    n = extent_slice(in, 3, 15, 15, out);               /* first byte of z */
    CHECK_EQ(n, 1);
    CHECK_STR(out[0].path, "z"); CHECK_EQ(out[0].off, 0); CHECK_EQ(out[0].len, 1);
    n = extent_slice(in, 3, 12, 30, out);               /* y[102..104] + z[0..15] */
    CHECK_EQ(n, 2); CHECK_EQ(out[0].off, 102); CHECK_EQ(out[0].len, 3); CHECK_EQ(out[1].len, 16);
}

static void rejects_chunked_requests(void) {
    http_req_t r;
    const char req[] = "POST /api/time HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n";
    CHECK_EQ(http_parse_request((const uint8_t *)req, sizeof req - 1, &r), -1);
}

/* ---- end to end ---- */

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)ctx; (void)s;
    if (!strcmp(r->path, "/two")) {             /* a + b[3..7], honouring Range */
        extent_t ext[2] = { { "", 0, 10 }, { "", 3, 5 } }, part[2];
        snprintf(ext[0].path, sizeof ext[0].path, "%s", path_a);
        snprintf(ext[1].path, sizeof ext[1].path, "%s", path_b);
        uint64_t a, b;
        int rr = http_parse_range(r->range, 15, &a, &b);
        if (rr < 0) { http_respond_ex(c, 416, "text/plain", "Content-Range: bytes */15\r\n", "", 0); return; }
        if (rr == 1) {
            size_t n = extent_slice(ext, 2, a, b, part);
            char h[128];
            snprintf(h, sizeof h, "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/15\r\n",
                     (unsigned long long)a, (unsigned long long)b);
            http_respond_extents(c, 206, "application/octet-stream", h, part, n, b - a + 1);
            return;
        }
        http_respond_extents(c, 200, "application/octet-stream", "Accept-Ranges: bytes\r\n", ext, 2, 15);
    } else if (!strcmp(r->path, "/big")) {
        extent_t e = { "", 0, BIG };
        snprintf(e.path, sizeof e.path, "%s", path_big);
        http_respond_extents(c, 200, "application/octet-stream", NULL, &e, 1, BIG);
    } else if (!strcmp(r->path, "/missing")) {
        extent_t e = { "/nonexistent/file", 0, 100 };
        http_respond_extents(c, 200, "application/octet-stream", NULL, &e, 1, 100);
    } else {
        http_respond(c, 200, "text/plain", "ok\n", 3);
    }
}

static void pump(http_server_t *s, int rounds) {
    for (int i = 0; i < rounds; i++) {
        struct pollfd pfd[HTTP_MAX_CONNS + 1];
        size_t n = http_server_pollfds(s, pfd, HTTP_MAX_CONNS + 1);
        if (poll(pfd, n, 2) > 0) http_server_handle(s, pfd, n, 0);
    }
}

static int client(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int small = 4096;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &small, sizeof small);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(fd, (struct sockaddr *)&a, sizeof a);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

/* Read until `want` bytes or the peer closes; pumps the server between reads. */
static size_t read_all(http_server_t *s, int fd, uint8_t *buf, size_t want, int *closed) {
    size_t got = 0;
    *closed = 0;
    for (int i = 0; i < 20000 && got < want; i++) {
        pump(s, 1);
        ssize_t r = recv(fd, buf + got, want - got, 0);
        if (r > 0) got += (size_t)r;
        else if (r == 0) { *closed = 1; break; }
    }
    return got;
}

static const uint8_t *body_of(const uint8_t *resp, size_t n) {
    for (size_t i = 0; i + 3 < n; i++)
        if (!memcmp(resp + i, "\r\n\r\n", 4)) return resp + i + 4;
    return NULL;
}

static void serves_extents_with_ranges(void) {
    http_server_t s;
    CHECK_EQ(http_server_init(&s, "127.0.0.1", 0, on_request, NULL, NULL, NULL), 0);
    int fd = client(http_server_port(&s));
    const char req[] = "GET /two HTTP/1.1\r\n\r\nGET /two HTTP/1.1\r\nRange: bytes=8-11\r\n\r\n"
                       "GET /two HTTP/1.1\r\nRange: bytes=15-\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    uint8_t buf[4096];
    int closed;
    size_t n = read_all(&s, fd, buf, sizeof buf - 1, &closed);
    buf[n] = 0;
    const char *t = (const char *)buf;
    CHECK(strstr(t, "HTTP/1.1 200 OK") != NULL);
    CHECK(strstr(t, "Content-Length: 15\r\n") != NULL);
    CHECK(strstr(t, "Accept-Ranges: bytes\r\n") != NULL);
    CHECK(strstr(t, "0123456789defgh") != NULL);
    CHECK(strstr(t, "HTTP/1.1 206 Partial Content") != NULL);
    CHECK(strstr(t, "Content-Range: bytes 8-11/15\r\n") != NULL);
    CHECK(strstr(t, "\r\n\r\n89de") != NULL);
    CHECK(strstr(t, "HTTP/1.1 416") != NULL);
    CHECK(strstr(t, "Cache-Control: no-store") == NULL);   /* extra headers replace the default */
    close(fd);
    http_server_free(&s);
}

static void streams_big_file_without_buffering_it(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, NULL, NULL, NULL);
    int fd = client(http_server_port(&s));
    const char req[] = "GET /big HTTP/1.1\r\n\r\nGET /small HTTP/1.1\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    size_t cap = BIG + 4096;
    uint8_t *buf = malloc(cap);
    size_t got = 0;
    size_t max_backlog = 0;
    for (int i = 0; i < 200000 && got < BIG + 200; i++) {
        pump(&s, 1);
        for (int k = 0; k < HTTP_MAX_CONNS; k++)
            if (s.conns[k].mode == CONN_HTTP && http_conn_backlog(&s.conns[k]) > max_backlog)
                max_backlog = http_conn_backlog(&s.conns[k]);
        size_t room = cap - got < 8192 ? cap - got : 8192;
        if (room == 0) break;
        ssize_t r = recv(fd, buf + got, room, 0);       /* slow, small reads */
        if (r > 0) got += (size_t)r;
        else if (r == 0) break;
    }
    const uint8_t *body = body_of(buf, got);
    CHECK(body != NULL);
    size_t head = (size_t)(body - buf);
    CHECK(got >= head + BIG);
    int ok = 1;
    for (size_t i = 0; body && i < BIG && head + i < got; i++)
        if (body[i] != (uint8_t)(i * 7 + (i >> 9))) { ok = 0; break; }
    CHECK(ok);
    CHECK(max_backlog < 4096);                          /* file bytes never sat in memory */
    /* the pipelined second request is answered after the file */
    CHECK(got > head + BIG && memmem(buf + head + BIG, got - head - BIG, "ok\n", 3) != NULL);
    free(buf);
    close(fd);
    http_server_free(&s);
}

static int closes_seen;
static void on_close(void *ctx, http_conn_t *c) { (void)ctx; (void)c; closes_seen++; }

static void missing_file_aborts_connection(void) {
    http_server_t s;
    http_server_init(&s, "127.0.0.1", 0, on_request, NULL, on_close, NULL);
    int fd = client(http_server_port(&s));
    const char req[] = "GET /missing HTTP/1.1\r\n\r\n";
    send(fd, req, sizeof req - 1, 0);
    uint8_t buf[1024];
    int closed;
    size_t n = read_all(&s, fd, buf, sizeof buf, &closed);
    CHECK(closed);
    CHECK(n > 0 && memmem(buf, n, "Content-Length: 100", 19) != NULL);
    CHECK(body_of(buf, n) == buf + n);                  /* headers, then nothing */
    CHECK_EQ(closes_seen, 1);
    close(fd);
    http_server_free(&s);
}

TEST_MAIN(setup(); RUN(parses_ranges); RUN(slices_extents); RUN(rejects_chunked_requests);
          RUN(serves_extents_with_ranges); RUN(streams_big_file_without_buffering_it);
          RUN(missing_file_aborts_connection); teardown())
```

- [ ] **Step 3: Run it and see it fail**

Run: `cd firmware/luckfox/camd && make build/test_http_files`
Expected: compile errors such as `unknown type name 'extent_t'` and `implicit declaration of function 'http_parse_range'`. (`TEST_HELPERS` uses `$(wildcard …)`, so `test/fixture.c`, added in Task 4, is picked up once it exists.)

- [ ] **Step 4: Implement**

`src/extent.h`:
```c
/* A byte range of a file. A response body or a joined recording is a list of these. */
#pragma once
#include <stdint.h>

#define EXTENT_PATH_MAX 192

typedef struct {
    char path[EXTENT_PATH_MAX];
    uint64_t off;    /* start offset in the file */
    uint64_t len;    /* bytes */
} extent_t;

/* Copy the part of extents [in, in+n) that covers body bytes [start, end] (inclusive) into out
 * (which must hold n entries). Returns the number of extents written. */
static inline size_t extent_slice(const extent_t *in, size_t n, uint64_t start, uint64_t end, extent_t *out) {
    size_t k = 0;
    uint64_t pos = 0;
    for (size_t i = 0; i < n && pos <= end; i++) {
        uint64_t a = pos, b = pos + in[i].len;      /* this extent covers body [a, b) */
        pos = b;
        if (b <= start || in[i].len == 0) continue;
        uint64_t from = start > a ? start - a : 0;
        uint64_t to = (end + 1 < b ? end + 1 : b) - a;
        out[k] = in[i];
        out[k].off += from;
        out[k].len = to - from;
        k++;
    }
    return k;
}
```

`src/http.h` (whole file):
```c
/* Single-threaded HTTP/1.1 + WebSocket server driven by poll().
 * At most HTTP_MAX_CONNS connections; output is queued per connection and flushed on POLLOUT. */
#pragma once
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

#include "extent.h"

#define HTTP_MAX_CONNS 8
#define HTTP_IBUF 8192                      /* max request header + body */
#define HTTP_OBUF_MAX (2u * 1024u * 1024u)  /* absolute ceiling of queued output per connection */
#define HTTP_OBUF_KEEP (64u * 1024u)        /* a drained output buffer larger than this is freed */
/* Queued-output cap for WebSocket connections, checked by http_ws_send(). The live hub stops
 * sending to a viewer whose backlog exceeds HUB_BACKLOG_MAX (192 KiB), so the most a viewer
 * can hold is that plus one maximum fragment (RTP_H264_AU_MAX, 1 MiB) plus meta, init and
 * frame headers (< 4 KiB). Written as a number so http.c does not depend on the hub;
 * main.c checks it against the hub constants at compile time. */
#define HTTP_WS_OBUF_MAX ((192u + 1024u + 4u) * 1024u)
#define HTTP_IDLE_MS 15000                  /* HTTP connection with no traffic is closed */
#define HTTP_WS_IDLE_MS 60000               /* WebSocket with no traffic (sends count) is closed */

typedef struct {
    char method[8];
    char path[256];        /* without the query string */
    char query[256];
    char ws_key[64];
    char range[64];
    int upgrade_ws;        /* Upgrade: websocket */
    int chunked;           /* Transfer-Encoding present: rejected by the parser */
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
    uint64_t last_activity_ms;   /* accept, or the last recv/send progress */
    int sent;              /* send progress not yet stamped into last_activity_ms */
    /* file body still to send after obuf drains (http_respond_extents) */
    extent_t *ext;
    size_t n_ext, next_ext;
    int file_fd;           /* open file of ext[next_ext], or -1 */
    uint64_t file_off, file_rem;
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
/* Process results for the entries filled by the last http_server_pollfds(). now_ms: monotonic clock. */
void http_server_handle(http_server_t *s, const struct pollfd *pfd, size_t n, uint64_t now_ms);
/* Close connections idle longer than HTTP_IDLE_MS (HTTP) or HTTP_WS_IDLE_MS (WebSocket).
 * Call once per main-loop iteration. */
void http_server_tick(http_server_t *s, uint64_t now_ms);

/* Queue a complete response. Connection is kept alive unless the request asked to close.
 * Sends "Cache-Control: no-store". */
void http_respond(http_conn_t *c, int status, const char *content_type, const void *body, size_t len);
/* Same, with extra header lines (each ending in \r\n) replacing the default Cache-Control. */
void http_respond_ex(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                     const void *body, size_t len);
/* Respond with a body read from files with sendfile(): ext[0..n) are copied, total is their sum.
 * Files are opened when their turn comes; a file that cannot be read aborts the connection. */
void http_respond_extents(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                          const extent_t *ext, size_t n, uint64_t total);
/* Range header for a body of `total` bytes. Returns 0 if absent or not usable (send everything),
 * 1 for a satisfiable single range [*start, *end] (inclusive), -1 if unsatisfiable (416). */
int http_parse_range(const char *range, uint64_t total, uint64_t *start, uint64_t *end);

/* Switch to WebSocket (sends 101). Returns 0, or -1 if the request is not a valid upgrade. */
int http_ws_accept(http_conn_t *c, const http_req_t *r);
/* Queue one WS message. Returns 0, or -1 (nothing queued) if it would exceed HTTP_WS_OBUF_MAX
 * or the connection is closing. */
int http_ws_send(http_conn_t *c, int opcode, const void *data, size_t len);
/* Bytes queued in memory but not yet written to the socket (file bodies not included). */
size_t http_conn_backlog(const http_conn_t *c);
/* A response (memory or file body) is still being sent. */
int http_conn_busy(const http_conn_t *c);
/* Number of connections in WebSocket mode. */
int http_server_ws_count(const http_server_t *s);
```

`src/http.c` (whole file):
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
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>

#include "ws.h"

_Static_assert(HTTP_WS_OBUF_MAX <= HTTP_OBUF_MAX, "WS cap must not exceed the absolute ceiling");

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
        else if (header_is(line, n, "Transfer-Encoding")) r->chunked = 1;
        else if (header_is(line, n, "Content-Length")) {
            header_value(line, n, "Content-Length", tmp, sizeof tmp);
            char *end;
            unsigned long v = strtoul(tmp, &end, 10);
            if (*end || v > HTTP_IBUF) return -1;
            r->content_length = v;
        }
        line = eol + 2;
    }
    if (r->chunked) return -1;                           /* no chunked request bodies */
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
        if (cap > HTTP_OBUF_MAX) cap = HTTP_OBUF_MAX;   /* olen + n <= HTTP_OBUF_MAX here */
        uint8_t *nb = realloc(c->obuf, cap);
        if (!nb) return -1;
        c->obuf = nb;
        c->ocap = cap;
    }
    memcpy(c->obuf + c->olen, data, n);
    c->olen += n;
    return 0;
}

static void end_file_body(http_conn_t *c) {
    if (c->file_fd >= 0) close(c->file_fd);
    c->file_fd = -1;
    free(c->ext);
    c->ext = NULL;
    c->n_ext = c->next_ext = 0;
    c->file_rem = 0;
}

/* Send file extents after the in-memory part. Returns 1 when done, 0 to wait for POLLOUT. */
static int flush_file(http_conn_t *c) {
    while (c->next_ext < c->n_ext) {
        if (c->file_fd < 0) {
            const extent_t *e = &c->ext[c->next_ext];
            c->file_fd = open(e->path, O_RDONLY | O_CLOEXEC);
            if (c->file_fd < 0) { c->closing = 1; return 0; }   /* headers are out: can only abort */
            c->file_off = e->off;
            c->file_rem = e->len;
        }
        while (c->file_rem > 0) {
            off_t off = (off_t)c->file_off;
            size_t chunk = c->file_rem > (256u * 1024u) ? 256u * 1024u : (size_t)c->file_rem;
            ssize_t w = sendfile(c->fd, c->file_fd, &off, chunk);
            if (w > 0) { c->file_off += (uint64_t)w; c->file_rem -= (uint64_t)w; c->sent = 1; continue; }
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
            c->closing = 1;                              /* peer gone, or the file shrank */
            return 0;
        }
        close(c->file_fd);
        c->file_fd = -1;
        c->next_ext++;
    }
    end_file_body(c);
    return 1;
}

static void flush(http_conn_t *c) {
    while (c->ooff < c->olen) {
        ssize_t w = send(c->fd, c->obuf + c->ooff, c->olen - c->ooff, MSG_NOSIGNAL);
        if (w > 0) { c->ooff += (size_t)w; c->sent = 1; continue; }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        c->closing = 1;                                  /* peer gone */
        return;
    }
    c->ooff = c->olen = 0;
    if (c->ocap > HTTP_OBUF_KEEP) {                      /* don't sit on a burst-sized buffer */
        free(c->obuf);
        c->obuf = NULL;
        c->ocap = 0;
    }
    if (c->ext && !flush_file(c)) return;
    if (c->close_after_write) c->closing = 1;
}

size_t http_conn_backlog(const http_conn_t *c) { return c->olen - c->ooff; }

int http_conn_busy(const http_conn_t *c) { return http_conn_backlog(c) > 0 || c->ext != NULL; }

static const char *reason(int status) {
    switch (status) {
    case 101: return "Switching Protocols";
    case 200: return "OK";
    case 206: return "Partial Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 416: return "Range Not Satisfiable";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

static int queue_head(http_conn_t *c, int status, const char *content_type, const char *extra, uint64_t len) {
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %llu\r\n%sConnection: %s\r\n\r\n",
                     status, reason(status), content_type, (unsigned long long)len,
                     extra ? extra : "Cache-Control: no-store\r\n", c->keep_alive ? "keep-alive" : "close");
    if (n < 0 || (size_t)n >= sizeof head) return -1;
    return queue(c, head, (size_t)n);
}

void http_respond_ex(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                     const void *body, size_t len) {
    if (queue_head(c, status, content_type, extra_headers, len) != 0 || (len && queue(c, body, len) != 0)) {
        c->closing = 1;
        return;
    }
    if (!c->keep_alive) c->close_after_write = 1;
    flush(c);
}

void http_respond(http_conn_t *c, int status, const char *content_type, const void *body, size_t len) {
    http_respond_ex(c, status, content_type, NULL, body, len);
}

void http_respond_extents(http_conn_t *c, int status, const char *content_type, const char *extra_headers,
                          const extent_t *ext, size_t n, uint64_t total) {
    if (queue_head(c, status, content_type, extra_headers, total) != 0) { c->closing = 1; return; }
    if (n > 0 && total > 0) {
        c->ext = malloc(n * sizeof *ext);
        if (!c->ext) { c->closing = 1; return; }
        memcpy(c->ext, ext, n * sizeof *ext);
        c->n_ext = n;
        c->next_ext = 0;
        c->file_fd = -1;
    }
    if (!c->keep_alive) c->close_after_write = 1;
    flush(c);
}

int http_parse_range(const char *range, uint64_t total, uint64_t *start, uint64_t *end) {
    if (strncmp(range, "bytes=", 6) != 0 || strchr(range, ',')) return 0;
    const char *p = range + 6;
    char *e;
    if (*p == '-') {                                     /* suffix: last N bytes */
        unsigned long long n = strtoull(p + 1, &e, 10);
        if (e == p + 1 || *e) return 0;
        if (n == 0 || total == 0) return -1;
        *start = n >= total ? 0 : total - n;
        *end = total - 1;
        return 1;
    }
    unsigned long long a = strtoull(p, &e, 10);
    if (e == p || *e != '-') return 0;
    if (a >= total) return -1;
    const char *q = e + 1;
    if (*q == '\0') { *start = a; *end = total - 1; return 1; }
    unsigned long long b = strtoull(q, &e, 10);
    if (*e || b < a) return 0;
    *start = a;
    *end = b >= total ? total - 1 : b;
    return 1;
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
    if (c->close_after_write || c->closing) return -1;   /* nothing after a CLOSE / on a dying conn */
    size_t hl = ws_frame_header(h, opcode, len);
    if (http_conn_backlog(c) + hl + len > HTTP_WS_OBUF_MAX) return -1;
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
    if (c->ext) end_file_body(c);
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
        /* One response in flight per HTTP connection: stop reading while it is queued, so
         * TCP backpressure reaches the client. Nothing more is read once we are closing. */
        short ev = 0;
        int pending = http_conn_busy(c);
        if (!c->close_after_write && (c->mode == CONN_WS || !pending)) ev |= POLLIN;
        if (pending) ev |= POLLOUT;
        pfd[n] = (struct pollfd){ .fd = c->fd, .events = ev };
        s->pfd_conn[n++] = i;
    }
    return n;
}

static void accept_all(http_server_t *s, uint64_t now_ms) {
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
        slot->file_fd = -1;
        slot->mode = CONN_HTTP;
        slot->last_activity_ms = now_ms;
    }
}

static void handle_http_input(http_server_t *s, http_conn_t *c) {
    while (c->ilen > 0 && c->mode == CONN_HTTP && !c->closing && !c->close_after_write &&
           !http_conn_busy(c)) {                         /* next request only after this response */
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

static void handle_input(http_server_t *s, http_conn_t *c) {
    if (c->mode == CONN_HTTP) handle_http_input(s, c);
    if (c->mode == CONN_WS && c->ilen > 0 && !c->closing) handle_ws_input(s, c);
}

void http_server_handle(http_server_t *s, const struct pollfd *pfd, size_t n, uint64_t now_ms) {
    for (size_t k = 0; k < n; k++) {
        int idx = s->pfd_conn[k];
        if (idx < 0) {
            if (pfd[k].revents & POLLIN) accept_all(s, now_ms);
            continue;
        }
        http_conn_t *c = &s->conns[idx];
        if (c->mode == CONN_FREE || c->fd != pfd[k].fd) continue;
        if (pfd[k].revents & (POLLERR | POLLNVAL)) c->closing = 1;
        if (!c->closing && (pfd[k].events & POLLIN) && (pfd[k].revents & (POLLIN | POLLHUP))) {
            ssize_t r = recv(c->fd, c->ibuf + c->ilen, sizeof c->ibuf - c->ilen, 0);
            if (r > 0) {
                c->ilen += (size_t)r;
                c->last_activity_ms = now_ms;
                handle_input(s, c);
            } else if (r == 0) {                         /* peer half-closed */
                if (http_conn_busy(c)) c->close_after_write = 1;      /* deliver what is queued */
                else c->closing = 1;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                c->closing = 1;
            }
        }
        /* POLLHUP without reading: flush to find out whether the peer is gone (send fails). */
        if (!c->closing && (pfd[k].revents & (POLLOUT | POLLHUP))) {
            flush(c);
            /* the response is out: answer the next pipelined request */
            if (!c->closing && c->mode == CONN_HTTP && c->ilen > 0 && !http_conn_busy(c)) handle_input(s, c);
        }
        if (c->sent) { c->last_activity_ms = now_ms; c->sent = 0; }
        if (c->closing) conn_free(s, c);
    }
    /* connections closed by a send failure while serving another connection */
    for (int i = 0; i < HTTP_MAX_CONNS; i++)
        if (s->conns[i].mode != CONN_FREE && s->conns[i].closing) conn_free(s, &s->conns[i]);
}

void http_server_tick(http_server_t *s, uint64_t now_ms) {
    for (int i = 0; i < HTTP_MAX_CONNS; i++) {
        http_conn_t *c = &s->conns[i];
        if (c->mode == CONN_FREE) continue;
        if (c->sent) { c->last_activity_ms = now_ms; c->sent = 0; }   /* sends made outside handle() */
        uint64_t limit = c->mode == CONN_WS ? HTTP_WS_IDLE_MS : HTTP_IDLE_MS;
        if (c->closing || now_ms - c->last_activity_ms > limit) conn_free(s, c);
    }
}
```

- [ ] **Step 5: Run and see it pass**

Run: `make test`
Expected: `test_http_files` reports `55 checks, 0 failed`, and every Plan 1 suite is still at 0 failed (`test_http` at 406).

- [ ] **Step 6: Commit**

```bash
git add firmware/luckfox/camd/Makefile firmware/luckfox/camd/src/extent.h firmware/luckfox/camd/src/http.h \
        firmware/luckfox/camd/src/http.c firmware/luckfox/camd/test/test_http_files.c
git commit -m "feat(camd): sendfile file bodies over extents, Range, extra headers; reject chunked requests"
```

---

### Task 3: Read back fMP4 files (init length, playable duration)

**Files:**
- Modify: `firmware/luckfox/camd/src/fmp4.h`, `src/fmp4.c` (whole files below)
- Test: `firmware/luckfox/camd/test/test_fmp4.c` (whole file below)

**Interfaces:**
- Produces: `int fmp4_probe_file(const char *path, uint64_t *init_len, uint64_t *duration)`.
  - `*init_len` is the length of ftyp + moov.
  - `*duration` (90 kHz, optional) is the sum of the trun sample durations of every fragment whose `mdat` is complete. A part cut off by a power loss therefore reports only what is actually playable.
  - Returns 0, or -1 if the file is unreadable or is not ftyp + moov.

- [ ] **Step 1: Write the failing test.** `test_fmp4.c` gains `probes_init_length_and_playable_duration`. Whole file:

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

static void probes_init_length_and_playable_duration(void) {
    size_t cap = fx.size * 2;
    uint8_t *buf = malloc(cap);
    uint32_t seq = 1; uint64_t dts = 0; size_t init_len;
    size_t len = write_part(buf, cap, 0, nsamples, &seq, &dts, &init_len);
    save("build/fmp4_probe.mp4", buf, len);
    uint64_t il = 0, dur = 0;
    CHECK_EQ(fmp4_probe_file("build/fmp4_probe.mp4", &il, &dur), 0);
    CHECK_EQ(il, init_len);
    CHECK_EQ(dur, 120 * 3000);
    il = 0;
    CHECK_EQ(fmp4_probe_file("build/fmp4_probe.mp4", &il, NULL), 0);   /* init only */
    CHECK_EQ(il, init_len);
    save("build/fmp4_cut.mp4", buf, len - 100);         /* power cut inside the last mdat */
    CHECK_EQ(fmp4_probe_file("build/fmp4_cut.mp4", &il, &dur), 0);
    CHECK_EQ(dur, 90 * 3000);                           /* three complete GOP fragments */
    save("build/fmp4_initonly.mp4", buf, init_len);
    CHECK_EQ(fmp4_probe_file("build/fmp4_initonly.mp4", &il, &dur), 0);
    CHECK_EQ(dur, 0);
    save("build/fmp4_garbage.mp4", (const uint8_t *)"not an mp4 at all", 17);
    CHECK_EQ(fmp4_probe_file("build/fmp4_garbage.mp4", &il, &dur), -1);
    CHECK_EQ(fmp4_probe_file("build/does-not-exist.mp4", &il, &dur), -1);
    free(buf);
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
          RUN(parts_concatenate_into_one_stream); RUN(probes_init_length_and_playable_duration);
          RUN(fragment_size_is_exact); RUN(ts_delta_handles_wrap_and_jumps);
          for (size_t i = 0; i < nsamples; i++) free(sample_buf[i]); annexb_free(&fx))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_fmp4`
Expected: `implicit declaration of function 'fmp4_probe_file'`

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

/* Inspect a file written by this module (or any fMP4): *init_len = bytes of ftyp + moov.
 * If duration is not NULL it receives the summed sample durations (90 kHz) of every fragment whose
 * mdat is complete, so a part cut short by power loss reports what is actually playable.
 * Returns 0, or -1 if the file cannot be read or does not start with ftyp + moov. */
int fmp4_probe_file(const char *path, uint64_t *init_len, uint64_t *duration);

/* Duration between two 32-bit RTP timestamps. Falls back to FMP4_DEFAULT_DURATION when
 * the step is zero, backwards, or longer than 10 s (stream restart). */
uint32_t fmp4_ts_delta(uint32_t prev_ts, uint32_t ts);
```

`src/fmp4.c`:
```c
#include "fmp4.h"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

/* ---------- reading ---------- */

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Sum of sample durations in one moof (box payload, after its 8-byte header). */
static uint64_t moof_duration(const uint8_t *p, size_t n) {
    uint64_t total = 0;
    for (size_t i = 0; i + 8 <= n;) {                   /* children of moof */
        uint32_t sz = rd32(p + i);
        if (sz < 8 || i + sz > n) break;
        if (!memcmp(p + i + 4, "traf", 4)) {
            uint32_t default_dur = 0;
            for (size_t j = i + 8; j + 8 <= i + sz;) {  /* children of traf */
                uint32_t bs = rd32(p + j);
                if (bs < 8 || j + bs > i + sz) break;
                const uint8_t *b = p + j + 8;
                size_t bl = bs - 8;
                if (!memcmp(p + j + 4, "tfhd", 4) && bl >= 8) {
                    uint32_t fl = rd32(b) & 0xffffff;
                    size_t o = 8;                       /* version/flags + track_ID */
                    if (fl & 0x01) o += 8;
                    if (fl & 0x02) o += 4;
                    if ((fl & 0x08) && o + 4 <= bl) default_dur = rd32(b + o);
                } else if (!memcmp(p + j + 4, "trun", 4) && bl >= 8) {
                    uint32_t fl = rd32(b) & 0xffffff;
                    uint32_t count = rd32(b + 4);
                    size_t o = 8;
                    if (fl & 0x001) o += 4;
                    if (fl & 0x004) o += 4;
                    size_t per = (size_t)(((fl & 0x100) != 0) + ((fl & 0x200) != 0) + ((fl & 0x400) != 0) +
                                          ((fl & 0x800) != 0)) * 4;
                    for (uint32_t k = 0; k < count && o + per <= bl; k++, o += per)
                        total += (fl & 0x100) ? rd32(b + o) : default_dur;
                }
                j += bs;
            }
        }
        i += sz;
    }
    return total;
}

int fmp4_probe_file(const char *path, uint64_t *init_len, uint64_t *duration) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    uint64_t size = (uint64_t)st.st_size, pos = 0, total = 0, pending = 0;
    int seen = 0, ok = -1;                              /* boxes seen: ftyp=1, moov=2 */
    uint8_t *moof = NULL;
    while (pos + 8 <= size) {
        uint8_t h[16];
        if (pread(fd, h, 16 <= size - pos ? 16 : 8, (off_t)pos) < 8) break;
        uint64_t bs = rd32(h), hl = 8;
        if (bs == 1) { if (size - pos < 16) break; bs = ((uint64_t)rd32(h + 8) << 32) | rd32(h + 12); hl = 16; }
        else if (bs == 0) bs = size - pos;
        if (bs < hl) break;
        if (seen < 2) {
            if (memcmp(h + 4, seen == 0 ? "ftyp" : "moov", 4) != 0) break;
            if (pos + bs > size) break;
            if (++seen == 2) { *init_len = pos + bs; ok = 0; if (!duration) break; }
        } else if (!memcmp(h + 4, "moof", 4)) {
            if (bs > 1u << 20 || pos + bs > size) break;
            moof = realloc(moof, (size_t)bs);
            if (!moof || pread(fd, moof, (size_t)bs, (off_t)pos) != (ssize_t)bs) break;
            pending = moof_duration(moof + hl, (size_t)(bs - hl));
        } else if (!memcmp(h + 4, "mdat", 4)) {
            if (pos + bs > size) break;                 /* cut short: not playable */
            total += pending;
            pending = 0;
        }
        pos += bs;
    }
    free(moof);
    close(fd);
    if (ok == 0 && duration) *duration = total;
    return ok;
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `test_fmp4` reports `34 checks, 0 failed`. All suites 0 failed.

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/fmp4.h firmware/luckfox/camd/src/fmp4.c firmware/luckfox/camd/test/test_fmp4.c
git commit -m "feat(camd): probe fMP4 files for init length and playable duration"
```

---

### Task 4: Storage (names, listing, index, joined extents, delete)

**Files:**
- Create: `firmware/luckfox/camd/test/fixture.h`, `test/fixture.c`
- Create: `firmware/luckfox/camd/src/storage.h`, `src/storage.c`
- Test: `firmware/luckfox/camd/test/test_storage.c`

**Interfaces:**
- Consumes: `extent_t` (Task 2), `fmp4_probe_file` (Task 3).
- Produces (test helper):
  - `fx_params`, `fx_samples[]`, `fx_count`;
  - `void fx_load(void)`, `void fx_free(void)`;
  - `size_t fx_write_part(const char *path, size_t from, size_t to, uint32_t *seq, uint64_t *dts, size_t *init_len)`.
- Produces (storage):
  - Constants `STORE_ID_LEN` (22) and `STORE_MAX_PARTS` (999). Types `store_part_t {n, bytes, duration_ms, recording}`, `store_session_t {id, seq, start_ms, parts, nparts, bytes, duration_ms, recording}` and `store_active_t {id, part, duration_ms}`.
  - Names: `store_valid_id`, `store_parse_part`, `store_make_id(out, seq, epoch_ms)` (UTC; <0 gives "notime"), `store_id_start_ms`, `store_next_seq`.
  - Paths: `store_session_dir`, `store_part_path`, `store_index_path`, `store_index_line`.
  - Listing: `store_list(rec_dir, active, &sessions, &n)` (newest first) and `store_list_free`, `store_total_bytes`.
  - `store_concat(rec_dir, id, &ext, &n, &total)`: part 1 in full, later parts from the end of their init segment.
  - `store_delete_session`, `store_delete_part`. Deleting the last part removes the session folder.

Behaviour:

- A part's duration comes from `index` when the part is listed there.
- A part missing from `index` (cut off by a crash) is measured with `fmp4_probe_file`.
- The part being recorded uses the duration passed in `active`, so the growing file is never probed.

- [ ] **Step 1: Write the test helper**

`test/fixture.h`:
```c
/* Test helper: the 4 s / 120-frame fixture as AVCC samples, and fMP4 parts written from it. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "fmp4.h"
#include "rtp_h264.h"

#define FX_PATH "test/fixtures/testsrc_640x360_30fps_4s.h264"

extern h264_params_t fx_params;     /* first SPS/PPS of the fixture, version 1 */
extern fmp4_sample_t fx_samples[];  /* one per frame, duration 3000, key on IDR */
extern size_t fx_count;             /* 120 */

void fx_load(void);                 /* exits if the fixture is missing */
void fx_free(void);
/* Write frames [from, to) as a part (init + one fragment per GOP), continuing *seq / *dts.
 * Returns the file size, 0 on error; *init_len receives the init segment length. */
size_t fx_write_part(const char *path, size_t from, size_t to, uint32_t *seq, uint64_t *dts, size_t *init_len);
```

`test/fixture.c`:
```c
#include "fixture.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "annexb.h"

h264_params_t fx_params;
fmp4_sample_t fx_samples[256];
size_t fx_count;
static annexb_t fx;
static uint8_t *bufs[256];

void fx_load(void) {
    if (annexb_load(FX_PATH, &fx) != 0) { fprintf(stderr, "missing %s\n", FX_PATH); exit(1); }
    uint8_t *cur = malloc(fx.size);
    size_t cl = 0;
    for (size_t i = 0; i < fx.count && fx_count < 256; i++) {
        const nal_ref_t *n = &fx.nals[i];
        int t = n->p[0] & 0x1f;
        if (t == 7 && !fx_params.sps_len) { memcpy(fx_params.sps, n->p, n->len); fx_params.sps_len = n->len; continue; }
        if (t == 8 && !fx_params.pps_len) { memcpy(fx_params.pps, n->p, n->len); fx_params.pps_len = n->len; continue; }
        if (t == 7 || t == 8 || t == 9) continue;
        uint8_t *o = cur + cl;
        o[0] = (uint8_t)(n->len >> 24); o[1] = (uint8_t)(n->len >> 16); o[2] = (uint8_t)(n->len >> 8); o[3] = (uint8_t)n->len;
        memcpy(o + 4, n->p, n->len);
        cl += 4 + n->len;
        if (t == 1 || t == 5) {
            bufs[fx_count] = cur;
            fx_samples[fx_count++] = (fmp4_sample_t){ cur, cl, FMP4_DEFAULT_DURATION, t == 5 };
            cur = malloc(fx.size);
            cl = 0;
        }
    }
    free(cur);
    fx_params.version = 1;
}

void fx_free(void) {
    for (size_t i = 0; i < fx_count; i++) free(bufs[i]);
    fx_count = 0;
    annexb_free(&fx);
}

size_t fx_write_part(const char *path, size_t from, size_t to, uint32_t *seq, uint64_t *dts, size_t *init_len) {
    size_t cap = fx.size * 2 + 4096;
    uint8_t *buf = malloc(cap);
    size_t len = fmp4_init_segment(buf, cap, &fx_params);
    *init_len = len;
    for (size_t i = from; i < to;) {
        size_t j = i + 1;
        while (j < to && !fx_samples[j].key) j++;
        size_t n = fmp4_fragment(buf + len, cap - len, (*seq)++, *dts, &fx_samples[i], j - i);
        if (!n) { free(buf); return 0; }
        len += n;
        for (size_t k = i; k < j; k++) *dts += fx_samples[k].duration;
        i = j;
    }
    FILE *f = fopen(path, "wb");
    if (!f) { free(buf); return 0; }
    fwrite(buf, 1, len, f);
    fclose(f);
    free(buf);
    return len;
}
```

- [ ] **Step 2: Write the failing test**

`test/test_storage.c`:
```c
#include "test.h"
#include "fixture.h"
#include "storage.h"

#include <sys/stat.h>
#include <unistd.h>

static char rec[64];

static void mkpath(const char *id) {
    char p[256];
    snprintf(p, sizeof p, "%s/%s", rec, id);
    mkdir(p, 0755);
}

static size_t part(const char *id, int n, size_t from, size_t to, uint32_t *seq, uint64_t *dts) {
    char p[256];
    size_t il;
    store_part_path(p, sizeof p, rec, id, n);
    return fx_write_part(p, from, to, seq, dts, &il);
}

static void append_index(const char *id, int n, uint32_t ms) {
    char p[256], line[32];
    store_index_path(p, sizeof p, rec, id);
    store_index_line(line, sizeof line, n, ms);
    FILE *f = fopen(p, "a"); fputs(line, f); fclose(f);
}

static void names(void) {
    CHECK(store_valid_id("00042_20261109-153012"));
    CHECK(store_valid_id("00001_notime"));
    CHECK(!store_valid_id("0042_20261109-153012"));
    CHECK(!store_valid_id("00042_20261109_153012"));
    CHECK(!store_valid_id("../etc"));
    CHECK(!store_valid_id("00042_notime/../x"));
    CHECK(!store_valid_id(""));
    CHECK_EQ(store_parse_part("001"), 1);
    CHECK_EQ(store_parse_part("999"), 999);
    CHECK_EQ(store_parse_part("000"), -1);
    CHECK_EQ(store_parse_part("01"), -1);
    CHECK_EQ(store_parse_part("001.mp4"), -1);
    CHECK_EQ(store_parse_part("1a2"), -1);
    char id[STORE_ID_LEN];
    store_make_id(id, 42, 1794238212000LL);              /* 2026-11-09 15:30:12 UTC */
    CHECK_STR(id, "00042_20261109-153012");
    CHECK_EQ(store_id_start_ms(id), 1794238212000LL);
    store_make_id(id, 7, -1);
    CHECK_STR(id, "00007_notime");
    CHECK_EQ(store_id_start_ms(id), -1);
}

static void next_seq(void) {
    CHECK_EQ(store_next_seq("/nonexistent/rec"), 1);
    CHECK_EQ(store_next_seq(rec), 1);
    mkpath("00003_notime");
    mkpath("00010_20261109-000000");
    mkpath("junk");
    CHECK_EQ(store_next_seq(rec), 11);
    char p[256];
    snprintf(p, sizeof p, "%s/00003_notime", rec); rmdir(p);
    snprintf(p, sizeof p, "%s/00010_20261109-000000", rec); rmdir(p);
    snprintf(p, sizeof p, "%s/junk", rec); rmdir(p);
}

static void lists_sessions_and_parts(void) {
    const char *a = "00001_20261109-100000", *b = "00002_notime";
    mkpath(a); mkpath(b);
    uint32_t seq = 1; uint64_t dts = 0;
    size_t a1 = part(a, 1, 0, 60, &seq, &dts);
    size_t a2 = part(a, 2, 60, 120, &seq, &dts);
    append_index(a, 1, 2000);                            /* part 2 closed by a "crash": no index line */
    seq = 1; dts = 0;
    size_t b1 = part(b, 1, 0, 30, &seq, &dts);
    size_t b2 = part(b, 2, 30, 60, &seq, &dts);          /* being recorded */
    append_index(b, 1, 1000);
    store_active_t act = { b, 2, 1234 };
    store_session_t *s; size_t n;
    CHECK_EQ(store_list(rec, &act, &s, &n), 0);
    CHECK_EQ(n, 2);
    CHECK_STR(s[0].id, b);                               /* newest first */
    CHECK_EQ(s[0].recording, 1);
    CHECK_EQ(s[0].nparts, 2);
    CHECK_EQ(s[0].parts[1].recording, 1);
    CHECK_EQ(s[0].parts[1].duration_ms, 1234);
    CHECK_EQ(s[0].duration_ms, 2234);
    CHECK_EQ(s[0].start_ms, -1);
    CHECK_STR(s[1].id, a);
    CHECK_EQ(s[1].recording, 0);
    CHECK_EQ(s[1].nparts, 2);
    CHECK_EQ(s[1].parts[0].n, 1);
    CHECK_EQ(s[1].parts[0].duration_ms, 2000);
    CHECK_EQ(s[1].parts[1].duration_ms, 2000);           /* probed: 60 frames */
    CHECK_EQ(s[1].parts[0].bytes, a1);
    CHECK_EQ(s[1].bytes, a1 + a2);
    CHECK_EQ(store_total_bytes(s, n), a1 + a2 + b1 + b2);
    store_list_free(s, n);
}

static void joins_parts_into_one_stream(void) {
    const char *a = "00001_20261109-100000";
    extent_t *ext; size_t n; uint64_t total;
    CHECK_EQ(store_concat(rec, a, &ext, &n, &total), 0);
    CHECK_EQ(n, 2);
    CHECK_EQ(ext[0].off, 0);
    CHECK(ext[1].off > 0);                               /* part 2 starts after its init */
    CHECK_EQ(total, ext[0].len + ext[1].len);
    /* materialise the joined stream and check it plays as 120 frames / 4 s */
    char out[256];
    snprintf(out, sizeof out, "%s/joined.mp4", rec);
    FILE *o = fopen(out, "wb");
    for (size_t i = 0; i < n; i++) {
        FILE *f = fopen(ext[i].path, "rb");
        fseek(f, (long)ext[i].off, SEEK_SET);
        uint8_t *buf = malloc(ext[i].len);
        CHECK_EQ(fread(buf, 1, ext[i].len, f), ext[i].len);
        fwrite(buf, 1, ext[i].len, o);
        free(buf);
        fclose(f);
    }
    fclose(o);
    uint64_t il, ticks;
    CHECK_EQ(fmp4_probe_file(out, &il, &ticks), 0);
    CHECK_EQ(ticks, 120 * 3000);
    unlink(out);
    free(ext);
    CHECK_EQ(store_concat(rec, "00099_notime", &ext, &n, &total), -1);
    CHECK_EQ(store_concat(rec, "../x", &ext, &n, &total), -1);
}

static void deletes(void) {
    const char *a = "00001_20261109-100000", *b = "00002_notime";
    CHECK_EQ(store_delete_part(rec, a, 2), 0);
    store_session_t *s; size_t n;
    store_list(rec, NULL, &s, &n);
    CHECK_EQ(n, 2);
    CHECK_EQ(s[1].nparts, 1);
    store_list_free(s, n);
    CHECK_EQ(store_delete_part(rec, a, 2), -1);           /* already gone */
    CHECK_EQ(store_delete_part(rec, a, 1), 0);            /* last part: session removed */
    char p[256];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", rec, a);
    CHECK(stat(p, &st) != 0);
    CHECK_EQ(store_delete_session(rec, b), 0);
    snprintf(p, sizeof p, "%s/%s", rec, b);
    CHECK(stat(p, &st) != 0);
    CHECK_EQ(store_delete_session(rec, b), -1);
    CHECK_EQ(store_delete_session(rec, "../etc"), -1);
    store_list(rec, NULL, &s, &n);
    CHECK_EQ(n, 0);
    store_list_free(s, n);
}

TEST_MAIN(fx_load(); snprintf(rec, sizeof rec, "/tmp/camd-store-XXXXXX"); if (!mkdtemp(rec)) return 1;
          RUN(names); RUN(next_seq); RUN(lists_sessions_and_parts); RUN(joins_parts_into_one_stream); RUN(deletes);
          rmdir(rec); fx_free())
```

- [ ] **Step 3: Run it and see it fail**

Run: `make build/test_storage`
Expected: `storage.h: No such file or directory`

- [ ] **Step 4: Implement**

`src/storage.h`:
```c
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

/* All sessions, newest first. Returns 0 or -1 (rec_dir unreadable; a missing rec_dir is empty). */
int store_list(const char *rec_dir, const store_active_t *active, store_session_t **out, size_t *n);
void store_list_free(store_session_t *s, size_t n);
uint64_t store_total_bytes(const store_session_t *s, size_t n);

/* One playable stream for a whole session (spec §5.3): part 1 in full, later parts without their
 * init segment. *ext is malloc'd. Returns 0, or -1 (unknown session, unreadable part). */
int store_concat(const char *rec_dir, const char *id, extent_t **ext, size_t *n, uint64_t *total);

/* Return 0, or -1 (not found / I/O error). Deleting the last part removes the session. */
int store_delete_session(const char *rec_dir, const char *id);
int store_delete_part(const char *rec_dir, const char *id, int n);
```

`src/storage.c`:
```c
#include "storage.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fmp4.h"

/* ---------- names ---------- */

static int digits(const char *s, int n) {
    for (int i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) return 0;
    return 1;
}

int store_valid_id(const char *id) {
    size_t len = strlen(id);
    if (len < 7 || !digits(id, 5) || id[5] != '_') return 0;
    if (len == 12 && !strcmp(id + 6, "notime")) return 1;
    return len == 21 && digits(id + 6, 8) && id[14] == '-' && digits(id + 15, 6);
}

int store_parse_part(const char *name) {
    if (strlen(name) != 3 || !digits(name, 3)) return -1;
    int n = atoi(name);
    return n >= 1 ? n : -1;
}

void store_make_id(char out[STORE_ID_LEN], int seq, int64_t epoch_ms) {
    if (epoch_ms < 0) { snprintf(out, STORE_ID_LEN, "%05d_notime", seq % 100000); return; }
    time_t t = (time_t)(epoch_ms / 1000);
    struct tm tm;
    gmtime_r(&t, &tm);
    char tmp[64];                                       /* wide enough for any int; fields are bounded */
    snprintf(tmp, sizeof tmp, "%05d_%04d%02d%02d-%02d%02d%02d", seq % 100000, (tm.tm_year + 1900) % 10000,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    snprintf(out, STORE_ID_LEN, "%.21s", tmp);
}

int64_t store_id_start_ms(const char *id) {
    if (!store_valid_id(id) || strlen(id) != 21) return -1;
    struct tm tm = { 0 };
    char b[5] = { 0 };
    memcpy(b, id + 6, 4); tm.tm_year = atoi(b) - 1900;
    b[2] = 0;
    memcpy(b, id + 10, 2); tm.tm_mon = atoi(b) - 1;
    memcpy(b, id + 12, 2); tm.tm_mday = atoi(b);
    memcpy(b, id + 15, 2); tm.tm_hour = atoi(b);
    memcpy(b, id + 17, 2); tm.tm_min = atoi(b);
    memcpy(b, id + 19, 2); tm.tm_sec = atoi(b);
    return (int64_t)timegm(&tm) * 1000;
}

int store_next_seq(const char *rec_dir) {
    DIR *d = opendir(rec_dir);
    if (!d) return 1;
    int max = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!store_valid_id(e->d_name)) continue;
        int seq = atoi(e->d_name);
        if (seq > max) max = seq;
    }
    closedir(d);
    return max + 1;
}

/* ---------- paths ---------- */

static int fit(int n, size_t cap) { return n < 0 || (size_t)n >= cap ? -1 : 0; }

int store_session_dir(char *out, size_t cap, const char *rec_dir, const char *id) {
    return fit(snprintf(out, cap, "%s/%s", rec_dir, id), cap);
}

int store_part_path(char *out, size_t cap, const char *rec_dir, const char *id, int n) {
    return fit(snprintf(out, cap, "%s/%s/%03d.mp4", rec_dir, id, n), cap);
}

int store_index_path(char *out, size_t cap, const char *rec_dir, const char *id) {
    return fit(snprintf(out, cap, "%s/%s/index", rec_dir, id), cap);
}

int store_index_line(char *out, size_t cap, int n, uint32_t duration_ms) {
    return fit(snprintf(out, cap, "%03d %u\n", n, duration_ms), cap);
}

/* ---------- listing ---------- */

/* Durations recorded in index: dur[n] for n in 1..STORE_MAX_PARTS, UINT32_MAX = not listed. */
static void read_index(const char *rec_dir, const char *id, uint32_t *dur) {
    for (int i = 0; i <= STORE_MAX_PARTS; i++) dur[i] = UINT32_MAX;
    char path[EXTENT_PATH_MAX];
    if (store_index_path(path, sizeof path, rec_dir, id) != 0) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    int n;
    unsigned ms;
    while (fscanf(f, "%d %u", &n, &ms) == 2)
        if (n >= 1 && n <= STORE_MAX_PARTS) dur[n] = ms;
    fclose(f);
}

static int cmp_part(const void *a, const void *b) {
    return ((const store_part_t *)a)->n - ((const store_part_t *)b)->n;
}

static int load_session(const char *rec_dir, const char *id, const store_active_t *active, store_session_t *out) {
    memset(out, 0, sizeof *out);
    snprintf(out->id, sizeof out->id, "%s", id);
    out->seq = atoi(id);
    out->start_ms = store_id_start_ms(id);
    char dir[EXTENT_PATH_MAX];
    if (store_session_dir(dir, sizeof dir, rec_dir, id) != 0) return -1;
    DIR *d = opendir(dir);
    if (!d) return -1;
    uint32_t *dur = malloc((STORE_MAX_PARTS + 1) * sizeof *dur);
    if (!dur) { closedir(d); return -1; }
    read_index(rec_dir, id, dur);
    int is_active = active && active->id && !strcmp(active->id, id);
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        size_t len = strlen(e->d_name);
        if (len != 7 || strcmp(e->d_name + 3, ".mp4") != 0) continue;
        char num[4] = { e->d_name[0], e->d_name[1], e->d_name[2], 0 };
        int n = store_parse_part(num);
        if (n < 1) continue;
        char path[EXTENT_PATH_MAX];
        struct stat st;
        if (store_part_path(path, sizeof path, rec_dir, id, n) != 0 || stat(path, &st) != 0) continue;
        if (out->nparts == cap) {
            cap = cap ? cap * 2 : 8;
            store_part_t *np = realloc(out->parts, cap * sizeof *np);
            if (!np) break;
            out->parts = np;
        }
        store_part_t *p = &out->parts[out->nparts++];
        p->n = n;
        p->bytes = (uint64_t)st.st_size;
        p->recording = is_active && active->part == n;
        if (p->recording) {
            p->duration_ms = active->duration_ms;
        } else if (dur[n] != UINT32_MAX) {
            p->duration_ms = dur[n];
        } else {                                        /* closed by a crash: measure what is playable */
            uint64_t il, ticks = 0;
            p->duration_ms = fmp4_probe_file(path, &il, &ticks) == 0 ? (uint32_t)(ticks / 90) : 0;
        }
        out->bytes += p->bytes;
        out->duration_ms += p->duration_ms;
        out->recording |= p->recording;
    }
    closedir(d);
    free(dur);
    if (out->nparts) qsort(out->parts, out->nparts, sizeof *out->parts, cmp_part);
    return 0;
}

static int cmp_session(const void *a, const void *b) {
    return ((const store_session_t *)b)->seq - ((const store_session_t *)a)->seq;   /* newest first */
}

int store_list(const char *rec_dir, const store_active_t *active, store_session_t **out, size_t *n) {
    *out = NULL;
    *n = 0;
    DIR *d = opendir(rec_dir);
    if (!d) return errno == ENOENT ? 0 : -1;
    size_t cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!store_valid_id(e->d_name)) continue;
        store_session_t s;
        if (load_session(rec_dir, e->d_name, active, &s) != 0) continue;
        if (s.nparts == 0 && !(active && active->id && !strcmp(active->id, s.id))) { free(s.parts); continue; }
        if (*n == cap) {
            cap = cap ? cap * 2 : 16;
            store_session_t *ns = realloc(*out, cap * sizeof *ns);
            if (!ns) { free(s.parts); break; }
            *out = ns;
        }
        (*out)[(*n)++] = s;
    }
    closedir(d);
    if (*n) qsort(*out, *n, sizeof **out, cmp_session);
    return 0;
}

void store_list_free(store_session_t *s, size_t n) {
    for (size_t i = 0; i < n; i++) free(s[i].parts);
    free(s);
}

uint64_t store_total_bytes(const store_session_t *s, size_t n) {
    uint64_t t = 0;
    for (size_t i = 0; i < n; i++) t += s[i].bytes;
    return t;
}

/* ---------- joined stream ---------- */

int store_concat(const char *rec_dir, const char *id, extent_t **ext, size_t *n, uint64_t *total) {
    *ext = NULL;
    *n = 0;
    *total = 0;
    if (!store_valid_id(id)) return -1;
    store_session_t s;
    if (load_session(rec_dir, id, NULL, &s) != 0 || s.nparts == 0) { free(s.parts); return -1; }
    *ext = calloc(s.nparts, sizeof **ext);
    if (!*ext) { free(s.parts); return -1; }
    for (size_t i = 0; i < s.nparts; i++) {
        extent_t *e = &(*ext)[i];
        uint64_t init_len = 0;
        if (store_part_path(e->path, sizeof e->path, rec_dir, id, s.parts[i].n) != 0 ||
            fmp4_probe_file(e->path, &init_len, NULL) != 0) {
            free(*ext); *ext = NULL; free(s.parts);
            return -1;
        }
        e->off = i == 0 ? 0 : init_len;               /* later parts: fragments only */
        e->len = s.parts[i].bytes - e->off;
        *total += e->len;
    }
    *n = s.nparts;
    free(s.parts);
    return 0;
}

/* ---------- deleting ---------- */

static int remove_index_entry(const char *rec_dir, const char *id, int n) {
    char path[EXTENT_PATH_MAX], tmp[EXTENT_PATH_MAX + 8];
    if (store_index_path(path, sizeof path, rec_dir, id) != 0) return -1;
    FILE *in = fopen(path, "r");
    if (!in) return 0;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *out = fopen(tmp, "w");
    if (!out) { fclose(in); return -1; }
    int pn;
    unsigned ms;
    while (fscanf(in, "%d %u", &pn, &ms) == 2)
        if (pn != n) fprintf(out, "%03d %u\n", pn, ms);
    fclose(in);
    if (fclose(out) != 0) return -1;
    return rename(tmp, path);
}

static int remove_session_dir(const char *rec_dir, const char *id) {
    char path[EXTENT_PATH_MAX];
    if (store_index_path(path, sizeof path, rec_dir, id) == 0) unlink(path);
    if (store_session_dir(path, sizeof path, rec_dir, id) != 0) return -1;
    return rmdir(path);
}

int store_delete_part(const char *rec_dir, const char *id, int n) {
    if (!store_valid_id(id) || n < 1 || n > STORE_MAX_PARTS) return -1;
    char path[EXTENT_PATH_MAX];
    if (store_part_path(path, sizeof path, rec_dir, id, n) != 0 || unlink(path) != 0) return -1;
    remove_index_entry(rec_dir, id, n);
    store_session_t s;
    if (load_session(rec_dir, id, NULL, &s) == 0) {
        size_t left = s.nparts;
        free(s.parts);
        if (left == 0) remove_session_dir(rec_dir, id);
    }
    return 0;
}

int store_delete_session(const char *rec_dir, const char *id) {
    if (!store_valid_id(id)) return -1;
    store_session_t s;
    if (load_session(rec_dir, id, NULL, &s) != 0) return -1;
    for (size_t i = 0; i < s.nparts; i++) {
        char path[EXTENT_PATH_MAX];
        if (store_part_path(path, sizeof path, rec_dir, id, s.parts[i].n) == 0) unlink(path);
    }
    free(s.parts);
    return remove_session_dir(rec_dir, id);
}
```

- [ ] **Step 5: Run and see it pass**

Run: `make test`
Expected: `test_storage` reports `60 checks, 0 failed`, with no UBSan output. All suites 0 failed.

- [ ] **Step 6: Commit**

```bash
git add firmware/luckfox/camd/test/fixture.h firmware/luckfox/camd/test/fixture.c firmware/luckfox/camd/src/storage.h \
        firmware/luckfox/camd/src/storage.c firmware/luckfox/camd/test/test_storage.c
git commit -m "feat(camd): recording storage — names, listing, index, joined extents, delete"
```

---

### Task 5: SD writer thread

**Files:**
- Create: `firmware/luckfox/camd/src/writer.h`, `src/writer.c`
- Test: `firmware/luckfox/camd/test/test_writer.c`

**Interfaces:**
- Produces:
  - `writer_t`.
  - `int writer_start(writer_t*, size_t max_queued, unsigned sync_ms)`, `void writer_stop(writer_t*)`. Stop drains the queue, then joins.
  - `int writer_open(writer_t*, const char *dir, const char *path, const uint8_t *init, size_t len)`. It runs `mkdir dir` and then truncates the file.
  - `int writer_write(writer_t*, uint8_t *data, size_t len)`. It takes ownership of `data` on 0. On -1 (queue full) the caller still owns it.
  - `int writer_close(writer_t*, const char *index_path, const char *index_line)`.
  - `int writer_error(writer_t*)` (first errno), `void writer_clear_error(writer_t*)`, `size_t writer_queued(writer_t*)`, `void writer_wait_idle(writer_t*)`, `void writer_hold(writer_t*, int on)` (tests only).

Behaviour:

- The thread blocks every signal. Signals stay with the main loop.
- `fdatasync` runs every `sync_ms` while a file is open, and always on close.

- [ ] **Step 1: Write the failing test**

`test/test_writer.c`:
```c
#include "test.h"
#include "writer.h"

#include <sys/stat.h>
#include <unistd.h>

static char tmp[64];

static size_t file_size(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 ? (size_t)st.st_size : (size_t)-1;
}

static uint8_t *dup_bytes(const char *s) {
    uint8_t *b = malloc(strlen(s));
    memcpy(b, s, strlen(s));
    return b;
}

static void writes_file_and_index(void) {
    writer_t w;
    CHECK_EQ(writer_start(&w, 1 << 20, 5000), 0);
    char dir[128], file[160], idx[160];
    snprintf(dir, sizeof dir, "%s/s1", tmp);
    snprintf(file, sizeof file, "%s/001.mp4", dir);
    snprintf(idx, sizeof idx, "%s/index", dir);
    CHECK_EQ(writer_open(&w, dir, file, (const uint8_t *)"INIT", 4), 0);
    CHECK_EQ(writer_write(&w, dup_bytes("hello "), 6), 0);
    CHECK_EQ(writer_write(&w, dup_bytes("world"), 5), 0);
    CHECK_EQ(writer_close(&w, idx, "001 1500\n"), 0);
    writer_wait_idle(&w);
    CHECK_EQ(writer_error(&w), 0);
    CHECK_EQ(w.written, 15);
    FILE *f = fopen(file, "rb");
    char buf[32] = { 0 };
    CHECK(f && fread(buf, 1, sizeof buf, f) == 15);
    if (f) fclose(f);
    CHECK_STR(buf, "INIThello world");
    f = fopen(idx, "r");
    char line[32] = { 0 };
    CHECK(f && fgets(line, sizeof line, f));
    if (f) fclose(f);
    CHECK_STR(line, "001 1500\n");
    writer_stop(&w);
    unlink(file); unlink(idx); rmdir(dir);
}

static void bounded_queue_rejects_without_taking_ownership(void) {
    writer_t w;
    writer_start(&w, 10, 5000);
    char dir[128], file[160];
    snprintf(dir, sizeof dir, "%s/s2", tmp);
    snprintf(file, sizeof file, "%s/001.mp4", dir);
    writer_hold(&w, 1);                                 /* simulate a stalled card */
    writer_open(&w, dir, file, (const uint8_t *)"I", 1);
    uint8_t *a = dup_bytes("12345678");
    uint8_t *b = dup_bytes("abcdef");
    CHECK_EQ(writer_write(&w, a, 8), 0);
    CHECK_EQ(writer_queued(&w), 8);
    CHECK_EQ(writer_write(&w, b, 6), -1);               /* 8 + 6 > 10: caller still owns b */
    free(b);
    writer_hold(&w, 0);
    writer_wait_idle(&w);
    CHECK_EQ(writer_queued(&w), 0);
    CHECK_EQ(file_size(file), 9);
    writer_stop(&w);
    unlink(file); rmdir(dir);
}

static void latches_errors(void) {
    writer_t w;
    writer_start(&w, 1 << 20, 5000);
    writer_open(&w, "/proc/camd-no-such-dir", "/proc/camd-no-such-dir/001.mp4", (const uint8_t *)"I", 1);
    writer_write(&w, dup_bytes("x"), 1);                /* dropped: no open file */
    writer_wait_idle(&w);
    CHECK(writer_error(&w) != 0);
    CHECK_EQ(w.written, 0);
    writer_clear_error(&w);
    CHECK_EQ(writer_error(&w), 0);
    writer_stop(&w);
}

static void stop_drains_queue(void) {
    writer_t w;
    writer_start(&w, 1 << 20, 0);                       /* sync after every write */
    char dir[128], file[160];
    snprintf(dir, sizeof dir, "%s/s3", tmp);
    snprintf(file, sizeof file, "%s/001.mp4", dir);
    writer_open(&w, dir, file, (const uint8_t *)"I", 1);
    for (int i = 0; i < 100; i++) writer_write(&w, dup_bytes("0123456789"), 10);
    writer_stop(&w);                                    /* returns only after everything is on disk */
    CHECK_EQ(file_size(file), 1001);
    unlink(file); rmdir(dir);
}

TEST_MAIN(snprintf(tmp, sizeof tmp, "/tmp/camd-writer-XXXXXX"); if (!mkdtemp(tmp)) return 1;
          RUN(writes_file_and_index); RUN(bounded_queue_rejects_without_taking_ownership);
          RUN(latches_errors); RUN(stop_drains_queue); rmdir(tmp))
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_writer`
Expected: `writer.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/writer.h`:
```c
/* SD-card writer thread (spec §3, §5.2): the only code that blocks on the card.
 * The main loop queues OPEN / DATA / CLOSE messages; the thread performs them in order,
 * calls fdatasync every sync_ms while a file is open, and on CLOSE syncs, closes and appends
 * a line to the session index. Errors are latched and read with writer_error(). */
#pragma once
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

typedef struct wr_msg wr_msg_t;

typedef struct {
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;          /* work available / queue drained */
    wr_msg_t *head, *tail;
    size_t queued;              /* DATA bytes waiting */
    size_t max_queued;
    unsigned sync_ms;
    int busy;                   /* the thread is processing a message */
    int stopping;
    int hold;                   /* tests: pause processing */
    int error;                  /* first errno seen, 0 = none */
    uint64_t written;           /* bytes written to files */
    int started;
} writer_t;

int writer_start(writer_t *w, size_t max_queued, unsigned sync_ms);   /* 0 or -1 */
void writer_stop(writer_t *w);                                        /* drains the queue, joins */

/* Create dir if needed and start a new file with these first bytes. 0 or -1 (out of memory). */
int writer_open(writer_t *w, const char *dir, const char *path, const uint8_t *init, size_t len);
/* Queue bytes for the open file; takes ownership of data (malloc'd) on success.
 * Returns -1 without taking ownership if max_queued would be exceeded. */
int writer_write(writer_t *w, uint8_t *data, size_t len);
/* Sync and close the file, then append index_line to index_path. 0 or -1. */
int writer_close(writer_t *w, const char *index_path, const char *index_line);

int writer_error(writer_t *w);          /* errno of the first failure, 0 if none */
void writer_clear_error(writer_t *w);
size_t writer_queued(writer_t *w);
void writer_wait_idle(writer_t *w);     /* block until every queued message is done */
void writer_hold(writer_t *w, int on);  /* tests only */
```

`src/writer.c`:
```c
#include "writer.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef enum { WR_OPEN, WR_DATA, WR_CLOSE } wr_op_t;

struct wr_msg {
    wr_op_t op;
    char path[256];     /* OPEN: file; CLOSE: index */
    char dir[256];      /* OPEN */
    char line[64];      /* CLOSE */
    uint8_t *data;      /* OPEN: init copy; DATA: owned buffer */
    size_t len;
    wr_msg_t *next;
};

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int write_all(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void fail(writer_t *w, int err) {
    pthread_mutex_lock(&w->mu);
    if (!w->error) w->error = err ? err : EIO;
    pthread_mutex_unlock(&w->mu);
}

static void *run(void *arg) {
    writer_t *w = arg;
    int fd = -1;
    uint64_t last_sync = 0;
    for (;;) {
        pthread_mutex_lock(&w->mu);
        while ((!w->head || w->hold) && !(w->stopping && !w->head)) pthread_cond_wait(&w->cv, &w->mu);
        if (!w->head) { pthread_mutex_unlock(&w->mu); break; }        /* stopping and drained */
        wr_msg_t *m = w->head;
        w->head = m->next;
        if (!w->head) w->tail = NULL;
        if (m->op == WR_DATA) w->queued -= m->len;
        w->busy = 1;
        pthread_mutex_unlock(&w->mu);

        size_t wrote = 0;
        if (m->op == WR_OPEN) {
            if (fd >= 0) close(fd);
            if (mkdir(m->dir, 0755) != 0 && errno != EEXIST) { fail(w, errno); fd = -1; }
            else if ((fd = open(m->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) fail(w, errno);
            else if (write_all(fd, m->data, m->len) != 0) { fail(w, errno); close(fd); fd = -1; }
            else wrote = m->len;
            last_sync = mono_ms();
        } else if (m->op == WR_DATA) {
            if (fd >= 0) {
                if (write_all(fd, m->data, m->len) != 0) { fail(w, errno); close(fd); fd = -1; }
                else wrote = m->len;
                uint64_t now = mono_ms();
                if (fd >= 0 && now - last_sync >= w->sync_ms) {
                    if (fdatasync(fd) != 0) fail(w, errno);
                    last_sync = now;
                }
            }
        } else {                                        /* WR_CLOSE */
            if (fd >= 0) {
                if (fdatasync(fd) != 0) fail(w, errno);
                close(fd);
                fd = -1;
                int ifd = open(m->path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
                if (ifd < 0 || write_all(ifd, (const uint8_t *)m->line, strlen(m->line)) != 0) fail(w, errno);
                if (ifd >= 0) { fdatasync(ifd); close(ifd); }
            }
        }
        free(m->data);
        free(m);

        pthread_mutex_lock(&w->mu);
        w->written += wrote;
        w->busy = 0;
        pthread_cond_broadcast(&w->cv);                 /* wake writer_wait_idle */
        pthread_mutex_unlock(&w->mu);
    }
    if (fd >= 0) { fdatasync(fd); close(fd); }
    return NULL;
}

int writer_start(writer_t *w, size_t max_queued, unsigned sync_ms) {
    memset(w, 0, sizeof *w);
    w->max_queued = max_queued;
    w->sync_ms = sync_ms;
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);            /* signals stay with the main thread */
    int rc = pthread_create(&w->thread, NULL, run, w);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (rc != 0) return -1;
    w->started = 1;
    return 0;
}

void writer_stop(writer_t *w) {
    if (!w->started) return;
    pthread_mutex_lock(&w->mu);
    w->stopping = 1;
    w->hold = 0;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
    pthread_join(w->thread, NULL);
    pthread_mutex_destroy(&w->mu);
    pthread_cond_destroy(&w->cv);
    w->started = 0;
}

static void push(writer_t *w, wr_msg_t *m) {
    m->next = NULL;
    if (w->tail) w->tail->next = m; else w->head = m;
    w->tail = m;
    pthread_cond_broadcast(&w->cv);
}

int writer_open(writer_t *w, const char *dir, const char *path, const uint8_t *init, size_t len) {
    wr_msg_t *m = calloc(1, sizeof *m);
    if (!m || !(m->data = malloc(len ? len : 1))) { free(m); return -1; }
    m->op = WR_OPEN;
    snprintf(m->dir, sizeof m->dir, "%s", dir);
    snprintf(m->path, sizeof m->path, "%s", path);
    memcpy(m->data, init, len);
    m->len = len;
    pthread_mutex_lock(&w->mu);
    push(w, m);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int writer_write(writer_t *w, uint8_t *data, size_t len) {
    pthread_mutex_lock(&w->mu);
    if (w->queued + len > w->max_queued) { pthread_mutex_unlock(&w->mu); return -1; }
    wr_msg_t *m = calloc(1, sizeof *m);
    if (!m) { pthread_mutex_unlock(&w->mu); return -1; }
    m->op = WR_DATA;
    m->data = data;
    m->len = len;
    w->queued += len;
    push(w, m);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int writer_close(writer_t *w, const char *index_path, const char *index_line) {
    wr_msg_t *m = calloc(1, sizeof *m);
    if (!m) return -1;
    m->op = WR_CLOSE;
    snprintf(m->path, sizeof m->path, "%s", index_path);
    snprintf(m->line, sizeof m->line, "%s", index_line);
    pthread_mutex_lock(&w->mu);
    push(w, m);
    pthread_mutex_unlock(&w->mu);
    return 0;
}

int writer_error(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    int e = w->error;
    pthread_mutex_unlock(&w->mu);
    return e;
}

void writer_clear_error(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    w->error = 0;
    pthread_mutex_unlock(&w->mu);
}

size_t writer_queued(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    size_t q = w->queued;
    pthread_mutex_unlock(&w->mu);
    return q;
}

void writer_wait_idle(writer_t *w) {
    pthread_mutex_lock(&w->mu);
    while (w->head || w->busy) pthread_cond_wait(&w->cv, &w->mu);
    pthread_mutex_unlock(&w->mu);
}

void writer_hold(writer_t *w, int on) {
    pthread_mutex_lock(&w->mu);
    w->hold = on;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->mu);
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `test_writer` reports `20 checks, 0 failed`. All suites 0 failed.

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/writer.h firmware/luckfox/camd/src/writer.c firmware/luckfox/camd/test/test_writer.c
git commit -m "feat(camd): SD writer thread with bounded queue and periodic fdatasync"
```

---

### Task 6: Recorder (sessions, parts, GOP fragments, guards)

**Files:**
- Create: `firmware/luckfox/camd/src/recorder.h`, `src/recorder.c`
- Test: `firmware/luckfox/camd/test/test_recorder.c`

**Interfaces:**
- Consumes: `au_t`, `h264_params_t` (Plan 1); `fmp4_*`; `store_*` (Task 4); `writer_*` (Task 5).
- Produces:
  - Types `rec_state_t {REC_IDLE, REC_ARMED, REC_RECORDING}`, `rec_stop_t {REC_STOP_NONE, REC_STOP_USER, REC_STOP_DISK_FULL, REC_STOP_QUOTA, REC_STOP_WRITE_ERROR}`, `rec_free_fn` and `recorder_t`. Fields read by `api`: `state`, `stop_reason`, `id`, `part`, `gaps`, `used`, `max_used`, `min_free`, `rec_dir`, `free_bytes`, `writer`.
  - Constants `REC_GOP_MAX`, `REC_QUEUE_MAX`, `REC_SYNC_MS`.
  - Lifecycle: `int rec_init(recorder_t*, const char *rec_dir, int segment_sec, int min_free_mb, int max_used_mb, rec_free_fn, size_t queue_max)` (`NULL` free function means statvfs), `void rec_free(recorder_t*)`.
  - Control: `int rec_start(recorder_t*, int64_t epoch_ms, uint64_t now_ms)`. It returns -1 with `stop_reason` set to `disk_full` or `quota`. Also `void rec_stop(recorder_t*, uint64_t now_ms)`, `void rec_on_au(recorder_t*, const au_t*, const h264_params_t*, uint64_t now_ms)`, `void rec_tick(recorder_t*, uint64_t now_ms)` and `void rec_set_used(recorder_t*, uint64_t)`.
  - Queries: `uint32_t rec_session_ms(const recorder_t*)`, `uint32_t rec_part_ms(const recorder_t*)`, `const char *rec_stop_reason_name(rec_stop_t)`.

The session number is tracked in `recorder_t.next_seq` as well as on disk. The writer creates session folders asynchronously, so a stop followed straight away by a start (or a parameter change) would otherwise reuse a number. The test `back_to_back_sessions_get_distinct_numbers` pins this down: it failed about 3 times in 30 runs before the fix.

- [ ] **Step 1: Write the failing test**

`test/test_recorder.c`:
```c
#include "test.h"
#include "fixture.h"
#include "recorder.h"

#include <sys/stat.h>
#include <unistd.h>

static char rec[64];
static uint64_t fake_free = 1ull << 40;
static uint64_t free_fn(const char *dir) { (void)dir; return fake_free; }

static void feed(recorder_t *r, const h264_params_t *p, size_t from, size_t to) {
    for (size_t i = from; i < to; i++) {
        au_t au = { fx_samples[i].data, fx_samples[i].len, 0xfffff000u + (uint32_t)i * 3000, fx_samples[i].key };
        rec_on_au(r, &au, p, 1000 + i);
    }
}

static void wipe(void) {
    store_session_t *s; size_t n;
    store_list(rec, NULL, &s, &n);
    for (size_t i = 0; i < n; i++) store_delete_session(rec, s[i].id);
    store_list_free(s, n);
}

static uint64_t part_ticks(const char *id, int n, uint64_t *init_len) {
    char p[256];
    uint64_t il = 0, t = 0;
    store_part_path(p, sizeof p, rec, id, n);
    if (fmp4_probe_file(p, &il, &t) != 0) return (uint64_t)-1;
    if (init_len) *init_len = il;
    return t;
}

static void starts_at_keyframe_rotates_and_joins(void) {
    recorder_t r;
    CHECK_EQ(rec_init(&r, rec, 1, 0, 1000, free_fn, REC_QUEUE_MAX), 0);
    feed(&r, &fx_params, 0, 5);                         /* idle: nothing happens */
    CHECK_EQ(rec_start(&r, 1794238212000LL, 0), 0);
    CHECK_EQ(r.state, REC_ARMED);
    feed(&r, &fx_params, 5, 29);                        /* armed, mid-GOP: still waiting */
    CHECK_EQ(r.state, REC_ARMED);
    feed(&r, &fx_params, 29, 120);                      /* starts at the IDR at frame 30 */
    CHECK_EQ(r.state, REC_RECORDING);
    CHECK_STR(r.id, "00001_20261109-153012");
    CHECK_EQ(r.part, 3);                                /* 1 s segments: 30-59, 60-89, 90-... */
    CHECK_EQ(rec_session_ms(&r), 3000);
    rec_stop(&r, 2000);
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_USER);
    writer_wait_idle(&r.writer);
    CHECK_EQ(writer_error(&r.writer), 0);
    uint64_t il1, il2, il3;
    CHECK_EQ(part_ticks(r.id, 1, &il1), 90000);
    CHECK_EQ(part_ticks(r.id, 2, &il2), 90000);
    CHECK_EQ(part_ticks(r.id, 3, &il3), 90000);
    CHECK_EQ(il1, il2); CHECK_EQ(il2, il3);
    store_session_t *s; size_t n;
    store_list(rec, NULL, &s, &n);
    CHECK_EQ(n, 1);
    CHECK_EQ(s[0].nparts, 3);
    CHECK_EQ(s[0].duration_ms, 3000);                   /* from the index lines */
    CHECK_EQ(s[0].parts[2].duration_ms, 1000);
    store_list_free(s, n);
    /* the session joins into one continuous stream */
    extent_t *ext; size_t ne; uint64_t total;
    CHECK_EQ(store_concat(rec, "00001_20261109-153012", &ext, &ne, &total), 0);
    char joined[256];
    snprintf(joined, sizeof joined, "%s/joined.mp4", rec);
    FILE *o = fopen(joined, "wb");
    for (size_t i = 0; i < ne; i++) {
        FILE *f = fopen(ext[i].path, "rb");
        fseek(f, (long)ext[i].off, SEEK_SET);
        uint8_t *b = malloc(ext[i].len);
        fwrite(b, 1, fread(b, 1, ext[i].len, f), o);
        free(b); fclose(f);
    }
    fclose(o);
    free(ext);
    uint64_t il, t;
    CHECK_EQ(fmp4_probe_file(joined, &il, &t), 0);
    CHECK_EQ(t, 270000);
    char cmd[512];
    snprintf(cmd, sizeof cmd, "ffprobe -v error -count_frames -select_streams v:0 "
             "-show_entries stream=nb_read_frames -of csv=p=0 %s", joined);
    FILE *pp = popen(cmd, "r");
    char line[64] = "";
    if (pp) { if (!fgets(line, sizeof line, pp)) line[0] = 0; pclose(pp); }
    CHECK_EQ(atoi(line), 90);                           /* frames 30..119 */
    unlink(joined);
    rec_free(&r);
    wipe();
}

static void stop_mid_gop_keeps_partial_gop(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 45);
    CHECK_EQ(rec_part_ms(&r), 1500);
    rec_stop(&r, 0);
    writer_wait_idle(&r.writer);
    CHECK_STR(r.id, "00001_notime");
    CHECK_EQ(part_ticks(r.id, 1, NULL), 45 * 3000);
    rec_free(&r);
    wipe();
}

static void new_parameters_start_a_new_session(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    rec_start(&r, 1794238212000LL, 0);
    feed(&r, &fx_params, 0, 60);
    h264_params_t p2 = fx_params;
    p2.version = 2;
    feed(&r, &p2, 60, 120);                             /* frame 60 is an IDR */
    CHECK_STR(r.id, "00002_20261109-153014");           /* started 2 s later */
    rec_stop(&r, 0);
    writer_wait_idle(&r.writer);
    CHECK_EQ(part_ticks("00001_20261109-153012", 1, NULL), 60 * 3000);
    CHECK_EQ(part_ticks("00002_20261109-153014", 1, NULL), 60 * 3000);
    rec_free(&r);
    wipe();
}

static void back_to_back_sessions_get_distinct_numbers(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    writer_hold(&r.writer, 1);                          /* no folder exists yet when session 2 starts */
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 30);
    rec_stop(&r, 0);
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 30, 60);
    CHECK_STR(r.id, "00002_notime");
    rec_stop(&r, 0);
    writer_hold(&r.writer, 0);
    writer_wait_idle(&r.writer);
    CHECK_EQ(part_ticks("00001_notime", 1, NULL), 30 * 3000);
    CHECK_EQ(part_ticks("00002_notime", 1, NULL), 30 * 3000);
    rec_free(&r);
    wipe();
}

static void full_queue_drops_gops_but_file_stays_valid(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 0, 1000, free_fn, 20000);   /* queue smaller than one IDR GOP */
    writer_hold(&r.writer, 1);                          /* card stalls */
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 120);
    rec_stop(&r, 0);
    CHECK(r.gaps > 0);
    writer_hold(&r.writer, 0);
    writer_wait_idle(&r.writer);
    uint64_t t = part_ticks(r.id, 1, NULL);
    CHECK(t != (uint64_t)-1);                           /* still a readable fMP4 */
    CHECK(t < 120 * 3000);
    rec_free(&r);
    wipe();
}

static void space_guards(void) {
    recorder_t r;
    rec_init(&r, rec, 300, 200, 1000, free_fn, REC_QUEUE_MAX);
    fake_free = 100ull << 20;                           /* below min_free (200 MiB) */
    CHECK_EQ(rec_start(&r, -1, 0), -1);
    CHECK_EQ(r.stop_reason, REC_STOP_DISK_FULL);
    CHECK_EQ(r.state, REC_IDLE);
    fake_free = 1ull << 40;
    CHECK_EQ(rec_start(&r, -1, 10000), 0);
    feed(&r, &fx_params, 0, 60);
    fake_free = 100ull << 20;                           /* card fills up while recording */
    for (size_t i = 60; i < 120; i++) {
        au_t au = { fx_samples[i].data, fx_samples[i].len, 0xfffff000u + (uint32_t)i * 3000, fx_samples[i].key };
        rec_on_au(&r, &au, &fx_params, 20000 + i);      /* > 1 s later: free space re-read */
    }
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_DISK_FULL);
    writer_wait_idle(&r.writer);
    /* GOP 0-29 was written; GOP 30-59 was due at frame 60, when the card was already full */
    CHECK_EQ(part_ticks(r.id, 1, NULL), 30 * 3000);
    fake_free = 1ull << 40;
    rec_free(&r);
    wipe();

    rec_init(&r, rec, 300, 0, 0, free_fn, REC_QUEUE_MAX); /* max_used 0 MiB: quota exhausted */
    CHECK_EQ(rec_start(&r, -1, 0), 0);                  /* nothing used yet */
    feed(&r, &fx_params, 0, 30);
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_QUOTA);
    rec_free(&r);
    wipe();
}

static void write_errors_stop_recording(void) {
    recorder_t r;
    rec_init(&r, "/proc/camd-cannot-write", 300, 0, 1000, free_fn, REC_QUEUE_MAX);
    rec_start(&r, -1, 0);
    feed(&r, &fx_params, 0, 31);
    writer_wait_idle(&r.writer);
    rec_tick(&r, 0);
    CHECK_EQ(r.state, REC_IDLE);
    CHECK_EQ(r.stop_reason, REC_STOP_WRITE_ERROR);
    CHECK_STR(rec_stop_reason_name(r.stop_reason), "write_error");
    rec_free(&r);
}

TEST_MAIN(fx_load(); snprintf(rec, sizeof rec, "/tmp/camd-rec-XXXXXX"); if (!mkdtemp(rec)) return 1;
          RUN(starts_at_keyframe_rotates_and_joins); RUN(stop_mid_gop_keeps_partial_gop);
          RUN(new_parameters_start_a_new_session); RUN(back_to_back_sessions_get_distinct_numbers);
          RUN(full_queue_drops_gops_but_file_stays_valid);
          RUN(space_guards); RUN(write_errors_stop_recording); rmdir(rec); fx_free())
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_recorder`
Expected: `recorder.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/recorder.h`:
```c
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
```

`src/recorder.c`:
```c
#include "recorder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>

#include "fmp4.h"

static uint64_t statvfs_free(const char *dir) {
    struct statvfs v;
    if (statvfs(dir, &v) != 0) return 0;
    return (uint64_t)v.f_bavail * (uint64_t)v.f_frsize;
}

int rec_init(recorder_t *r, const char *rec_dir, int segment_sec, int min_free_mb, int max_used_mb,
             rec_free_fn free_fn, size_t queue_max) {
    memset(r, 0, sizeof *r);
    snprintf(r->rec_dir, sizeof r->rec_dir, "%s", rec_dir);
    r->segment_ticks = (uint64_t)segment_sec * FMP4_TIMESCALE;
    r->min_free = (uint64_t)min_free_mb << 20;
    r->max_used = (uint64_t)max_used_mb << 20;
    r->free_bytes = free_fn ? free_fn : statvfs_free;
    r->gop = malloc(REC_GOP_MAX);
    if (!r->gop) return -1;
    store_session_t *s;
    size_t n;
    if (store_list(rec_dir, NULL, &s, &n) == 0) { r->used = store_total_bytes(s, n); store_list_free(s, n); }
    return writer_start(&r->writer, queue_max, REC_SYNC_MS);
}

void rec_free(recorder_t *r) {
    rec_stop(r, 0);
    writer_stop(&r->writer);
    free(r->gop);
    r->gop = NULL;
}

void rec_set_used(recorder_t *r, uint64_t bytes) { r->used = bytes; }

const char *rec_stop_reason_name(rec_stop_t s) {
    switch (s) {
    case REC_STOP_USER: return "user";
    case REC_STOP_DISK_FULL: return "disk_full";
    case REC_STOP_QUOTA: return "quota";
    case REC_STOP_WRITE_ERROR: return "write_error";
    default: return "";
    }
}

static uint64_t free_now(recorder_t *r, uint64_t now_ms) {
    if (!r->have_free || now_ms - r->free_checked_ms >= 1000) {
        r->free_cache = r->free_bytes(r->rec_dir);
        r->free_checked_ms = now_ms;
        r->have_free = 1;
    }
    return r->free_cache;
}

/* Space check before writing `more` bytes. Sets stop_reason and returns -1 when out of room. */
static int room_for(recorder_t *r, uint64_t more, uint64_t now_ms) {
    if (free_now(r, now_ms) < r->min_free + more) { r->stop_reason = REC_STOP_DISK_FULL; return -1; }
    if (r->used + more > r->max_used) { r->stop_reason = REC_STOP_QUOTA; return -1; }
    return 0;
}

int rec_start(recorder_t *r, int64_t epoch_ms, uint64_t now_ms) {
    if (r->state != REC_IDLE) return 0;
    r->have_free = 0;                                   /* fresh reading */
    if (room_for(r, 0, now_ms) != 0) return -1;
    writer_clear_error(&r->writer);
    r->stop_reason = REC_STOP_NONE;
    r->start_epoch_ms = epoch_ms;
    r->state = REC_ARMED;
    return 0;
}

/* ---------- parts ---------- */

static void open_part(recorder_t *r) {
    char dir[EXTENT_PATH_MAX], path[EXTENT_PATH_MAX];
    store_session_dir(dir, sizeof dir, r->rec_dir, r->id);
    store_part_path(path, sizeof path, r->rec_dir, r->id, r->part);
    writer_open(&r->writer, dir, path, r->init, r->init_len);
    r->used += r->init_len;
    r->part_start_dts = r->dts;
}

static void close_part(recorder_t *r) {
    char idx[EXTENT_PATH_MAX], line[64];
    store_index_path(idx, sizeof idx, r->rec_dir, r->id);
    store_index_line(line, sizeof line, r->part, (uint32_t)((r->dts - r->part_start_dts) / 90));
    writer_close(&r->writer, idx, line);
}

/* Write the collected GOP as one fragment. last_duration: duration of its final frame. */
static void flush_gop(recorder_t *r, uint32_t last_duration, uint64_t now_ms) {
    if (r->nframes == 0) return;
    fmp4_sample_t s[256];
    uint64_t total = 0;
    for (size_t i = 0; i < r->nframes; i++) {
        uint32_t d = i + 1 < r->nframes ? fmp4_ts_delta(r->frames[i].ts, r->frames[i + 1].ts) : last_duration;
        s[i] = (fmp4_sample_t){ r->gop + r->frames[i].off, r->frames[i].len, d, r->frames[i].key };
        total += d;
    }
    size_t need = fmp4_fragment_size(s, r->nframes);
    uint8_t *buf = r->gop_dropped ? NULL : malloc(need);
    int written = 0;
    if (buf && room_for(r, need, now_ms) == 0) {
        size_t n = fmp4_fragment(buf, need, r->seq, r->dts, s, r->nframes);
        if (n && writer_write(&r->writer, buf, n) == 0) {
            r->used += n;
            written = 1;
        }
    }
    if (!written) {
        free(buf);
        if (r->stop_reason == REC_STOP_NONE) r->gaps++;   /* dropped (queue full / GOP too big) */
    }
    r->seq++;                                           /* keep numbering and time continuous */
    r->dts += total;
    r->nframes = 0;
    r->gop_len = 0;
    r->gop_dropped = 0;
}

static void end_session(recorder_t *r, uint32_t last_duration, uint64_t now_ms) {
    flush_gop(r, last_duration, now_ms);
    close_part(r);
    r->state = REC_IDLE;
}

void rec_stop(recorder_t *r, uint64_t now_ms) {
    if (r->state == REC_RECORDING) {
        uint32_t last = r->nframes >= 2 ? fmp4_ts_delta(r->frames[r->nframes - 2].ts, r->frames[r->nframes - 1].ts)
                                        : FMP4_DEFAULT_DURATION;
        end_session(r, last, now_ms);
        if (r->stop_reason == REC_STOP_NONE) r->stop_reason = REC_STOP_USER;
    }
    r->state = REC_IDLE;
}

static void begin_session(recorder_t *r, const h264_params_t *p) {
    int on_disk = store_next_seq(r->rec_dir);
    if (on_disk > r->next_seq) r->next_seq = on_disk;
    store_make_id(r->id, r->next_seq++, r->start_epoch_ms);
    r->part = 1;
    r->seq = 1;
    r->dts = 0;
    r->session_start_dts = 0;
    r->params_version = p->version;
    r->state = REC_RECORDING;
    open_part(r);
}

static void add_frame(recorder_t *r, const au_t *au) {
    const size_t max = sizeof r->frames / sizeof r->frames[0];
    if (r->nframes == max) {                            /* absurdly long GOP: keep timing, drop data */
        r->gop_dropped = 1;
        r->frames[max - 1].ts = au->ts90k;
        return;
    }
    rec_frame_t *f = &r->frames[r->nframes++];
    f->ts = au->ts90k;
    f->key = au->key;
    f->off = r->gop_len;
    f->len = 0;
    if (r->gop_dropped || r->gop_len + au->len > REC_GOP_MAX) { r->gop_dropped = 1; return; }
    f->len = au->len;
    memcpy(r->gop + r->gop_len, au->data, au->len);
    r->gop_len += au->len;
}

void rec_on_au(recorder_t *r, const au_t *au, const h264_params_t *p, uint64_t now_ms) {
    if (r->state == REC_IDLE) return;
    if (r->state == REC_RECORDING && p->version != r->params_version) {
        /* camera reconfigured: close this session, continue in a new one */
        uint32_t last = r->nframes ? fmp4_ts_delta(r->frames[r->nframes - 1].ts, au->ts90k) : FMP4_DEFAULT_DURATION;
        end_session(r, last, now_ms);
        if (r->stop_reason != REC_STOP_NONE) return;
        if (r->start_epoch_ms >= 0) r->start_epoch_ms += (int64_t)((r->dts - r->session_start_dts) / 90);
        r->state = REC_ARMED;
    }
    if (r->state == REC_ARMED) {
        if (!au->key) return;
        r->init_len = fmp4_init_segment(r->init, sizeof r->init, p);
        if (!r->init_len) return;
        if (room_for(r, r->init_len, now_ms) != 0) { r->state = REC_IDLE; return; }
        begin_session(r, p);
        add_frame(r, au);
        return;
    }
    /* recording */
    if (au->key && r->nframes) {
        flush_gop(r, fmp4_ts_delta(r->frames[r->nframes - 1].ts, au->ts90k), now_ms);
        if (r->stop_reason != REC_STOP_NONE) {          /* ran out of room while writing */
            close_part(r);
            r->state = REC_IDLE;
            return;
        }
        if (r->dts - r->part_start_dts >= r->segment_ticks && r->part < STORE_MAX_PARTS) {
            close_part(r);
            r->part++;
            open_part(r);
        }
    }
    add_frame(r, au);
}

void rec_tick(recorder_t *r, uint64_t now_ms) {
    (void)now_ms;
    if (r->state != REC_IDLE && writer_error(&r->writer)) {
        r->stop_reason = REC_STOP_WRITE_ERROR;
        r->nframes = 0;
        r->gop_len = 0;
        if (r->state == REC_RECORDING) close_part(r);
        r->state = REC_IDLE;
    }
}

static uint32_t pending_ticks(const recorder_t *r) {
    if (r->nframes == 0) return 0;
    return (uint32_t)(r->frames[r->nframes - 1].ts - r->frames[0].ts) + FMP4_DEFAULT_DURATION;
}

uint32_t rec_session_ms(const recorder_t *r) {
    if (r->state != REC_RECORDING) return 0;
    return (uint32_t)((r->dts - r->session_start_dts + pending_ticks(r)) / 90);
}

uint32_t rec_part_ms(const recorder_t *r) {
    if (r->state != REC_RECORDING) return 0;
    return (uint32_t)((r->dts - r->part_start_dts + pending_ticks(r)) / 90);
}
```

- [ ] **Step 4: Run and see it pass, repeatedly, then under ThreadSanitizer**

Run: `make test`
Expected: `test_recorder` reports `49 checks, 0 failed`.

Run: `for i in $(seq 20); do ./build/test_recorder 2>&1 | grep -q " 0 failed" || echo FAIL; done`
Expected: no output.

Run:
```bash
cc -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -pthread -Wall -Wextra -Werror -Isrc -Itest -g -O1 -fsanitize=thread \
   -o build/test_recorder_tsan test/test_recorder.c $(ls src/*.c | grep -v main.c) test/annexb.c test/fixture.c
setarch -R ./build/test_recorder_tsan 2>&1 | grep -E "WARNING|checks"
```
Expected: `49 checks, 0 failed` and no `WARNING: ThreadSanitizer` lines. `setarch -R` works around TSan on high-ASLR kernels.

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/recorder.h firmware/luckfox/camd/src/recorder.c firmware/luckfox/camd/test/test_recorder.c
git commit -m "feat(camd): recorder — keyframe-aligned sessions, 5-minute parts, space guards"
```

---

### Task 7: HTTP API (record, time, sessions, files, delete)

**Files:**
- Create: `firmware/luckfox/camd/src/api.h`, `src/api.c`
- Test: `firmware/luckfox/camd/test/test_api.c`

**Interfaces:**
- Consumes: `http_*` (Task 2), `store_*` (Task 4), `rec_*` (Task 6), `cfg_t`.
- Produces:
  - `api_t {cfg, rec, rtsp_connected, fps, kbps, live_clients, lost_packets, wall_ms(), set_wall_ms()}`. main fills the camera fields before each request.
  - `int api_request(api_t*, http_conn_t*, const http_req_t*, uint64_t now_ms)`. Returns 1 if handled. A known path with the wrong method gets 405.
  - `int api_parse_epoch_ms(const char*, size_t, int64_t*)` and `API_CLOCK_VALID_MS` (2024-01-01).

`GET /api/status` JSON fields, as used by the page:

| Group | Fields |
|---|---|
| Camera | `rtsp_connected`, `fps`, `bitrate_kbps`, `live_clients`, `lost_packets` |
| Recording | `recording`, `armed`, `session`, `part`, `rec_ms`, `part_ms`, `stop_reason`, `gaps` |
| Storage | `free_bytes`, `used_bytes`, `cap_bytes`, `min_free_bytes`, `segment_sec` |
| Clock | `clock_set` |

`GET /api/sessions` returns `[{id, start_ms, duration_ms, bytes, recording, parts:[{n, duration_ms, bytes, recording}]}]`.

- [ ] **Step 1: Write the failing test.** It drives a real HTTP server and recorder on a temp folder, with a fake clock and no camera.

`test/test_api.c`:
```c
#include "test.h"
#include "api.h"
#include "fixture.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static char rec_dir[64];
static int64_t fake_wall = 0;                 /* "1970": clock not set */
static int64_t set_calls_value = -1;
static int64_t wall(void) { return fake_wall; }
static int set_wall(int64_t t) { set_calls_value = t; fake_wall = t; return 0; }
static uint64_t free_fn(const char *d) { (void)d; return 1ull << 40; }

static cfg_t cfg;
static recorder_t rec;
static api_t api;
static http_server_t srv;

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)ctx; (void)s;
    if (!api_request(&api, c, r, 0)) http_respond(c, 404, "text/plain", "nope\n", 5);
}

static void pump(int rounds) {
    for (int i = 0; i < rounds; i++) {
        struct pollfd pfd[HTTP_MAX_CONNS + 1];
        size_t n = http_server_pollfds(&srv, pfd, HTTP_MAX_CONNS + 1);
        if (poll(pfd, n, 2) > 0) http_server_handle(&srv, pfd, n, 0);
    }
}

typedef struct { int status; char head[2048]; uint8_t *body; size_t body_len; } resp_t;

/* One request on a fresh connection (Connection: close), full response read. */
static resp_t req(const char *method, const char *path, const char *extra, const char *body) {
    resp_t out = { 0 };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)http_server_port(&srv)) };
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    connect(fd, (struct sockaddr *)&a, sizeof a);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    char r[1024];
    int n = snprintf(r, sizeof r, "%s %s HTTP/1.1\r\nConnection: close\r\n%sContent-Length: %zu\r\n\r\n%s", method, path,
                     extra ? extra : "", body ? strlen(body) : 0, body ? body : "");
    send(fd, r, (size_t)n, 0);
    size_t cap = 8 << 20, got = 0;
    uint8_t *buf = malloc(cap);
    for (int i = 0; i < 100000; i++) {
        pump(1);
        ssize_t k = recv(fd, buf + got, cap - got, 0);
        if (k > 0) got += (size_t)k;
        else if (k == 0) break;
    }
    close(fd);
    uint8_t *sep = memmem(buf, got, "\r\n\r\n", 4);
    if (!sep) { free(buf); return out; }
    size_t hl = (size_t)(sep - buf);
    memcpy(out.head, buf, hl < sizeof out.head - 1 ? hl : sizeof out.head - 1);
    out.status = atoi(out.head + 9);
    out.body_len = got - hl - 4;
    out.body = malloc(out.body_len + 1);
    memcpy(out.body, sep + 4, out.body_len);
    out.body[out.body_len] = 0;
    free(buf);
    return out;
}

static void feed(size_t from, size_t to) {
    for (size_t i = from; i < to; i++) {
        au_t au = { fx_samples[i].data, fx_samples[i].len, (uint32_t)i * 3000, fx_samples[i].key };
        rec_on_au(&rec, &au, &fx_params, 0);
    }
}

static int has(const resp_t *r, const char *s) { return r->body && strstr((const char *)r->body, s) != NULL; }

static void status_and_start_guards(void) {
    resp_t r = req("GET", "/api/status", NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"recording\":false"));
    CHECK(has(&r, "\"clock_set\":false"));
    CHECK(has(&r, "\"segment_sec\":1"));
    free(r.body);
    r = req("POST", "/api/record/start", NULL, NULL);    /* no camera stream yet */
    CHECK_EQ(r.status, 409);
    CHECK(has(&r, "no_stream"));
    free(r.body);
    r = req("GET", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 405);
    free(r.body);
    r = req("GET", "/api/nothing", NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
}

static void sets_clock_from_browser(void) {
    resp_t r = req("POST", "/api/time", NULL, "{\"epoch_ms\":1794238212000}");
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"changed\":true"));
    CHECK_EQ(set_calls_value, 1794238212000LL);
    free(r.body);
    set_calls_value = -1;
    r = req("POST", "/api/time", NULL, "{\"epoch_ms\": 1794238213000}");   /* 1 s off: leave it */
    CHECK(has(&r, "\"changed\":false"));
    CHECK_EQ(set_calls_value, -1);
    free(r.body);
    r = req("POST", "/api/time", NULL, "{\"epoch_ms\":5}");
    CHECK_EQ(r.status, 400);
    free(r.body);
    r = req("POST", "/api/time", NULL, "garbage");
    CHECK_EQ(r.status, 400);
    free(r.body);
    int64_t t;
    CHECK_EQ(api_parse_epoch_ms("{\"epoch_ms\":42}", 15, &t), 0);
    CHECK_EQ(t, 42);
}

static char id[STORE_ID_LEN];

static void records_lists_and_serves(void) {
    api.rtsp_connected = 1;
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"armed\":true"));
    free(r.body);
    feed(0, 120);                                        /* 1 s parts: 0-29, 30-59, 60-89, 90-... */
    snprintf(id, sizeof id, "%s", rec.id);
    CHECK_STR(id, "00001_20261109-153012");              /* named from the clock set above */
    r = req("GET", "/api/status", NULL, NULL);
    CHECK(has(&r, "\"recording\":true"));
    CHECK(has(&r, "\"part\":4"));
    free(r.body);
    writer_wait_idle(&rec.writer);
    r = req("GET", "/api/sessions", NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"id\":\"00001_20261109-153012\""));
    CHECK(has(&r, "\"start_ms\":1794238212000"));
    CHECK(has(&r, "{\"n\":4,"));
    CHECK(has(&r, "\"recording\":true}]"));              /* last part is the live one */
    free(r.body);

    char path[128];
    snprintf(path, sizeof path, "/files/%s.mp4", id);
    r = req("GET", path, NULL, NULL);
    CHECK_EQ(r.status, 409);                             /* whole session while recording */
    free(r.body);
    snprintf(path, sizeof path, "/files/%s/004.mp4", id);
    r = req("GET", path, NULL, NULL);
    CHECK_EQ(r.status, 409);                             /* the live part */
    free(r.body);
    snprintf(path, sizeof path, "/files/%s/001.mp4", id);
    r = req("GET", path, NULL, NULL);                    /* a finished part of the live session is fine */
    CHECK_EQ(r.status, 200);
    CHECK(strstr(r.head, "Accept-Ranges: bytes") != NULL);
    CHECK(strstr(r.head, "Content-Disposition: inline; filename=\"00001_20261109-153012_001.mp4\"") != NULL);
    CHECK(r.body_len > 1000 && !memcmp(r.body + 4, "ftyp", 4));
    free(r.body);
    r = req("GET", path, "Range: bytes=4-7\r\n", NULL);
    CHECK_EQ(r.status, 206);
    CHECK_EQ(r.body_len, 4);
    CHECK(!memcmp(r.body, "ftyp", 4));
    free(r.body);
    r = req("GET", path, "Range: bytes=99999999-\r\n", NULL);
    CHECK_EQ(r.status, 416);
    free(r.body);

    r = req("POST", "/api/record/stop", NULL, NULL);
    CHECK(has(&r, "\"recording\":false"));
    CHECK(has(&r, "\"stop_reason\":\"user\""));
    free(r.body);
    writer_wait_idle(&rec.writer);
    snprintf(path, sizeof path, "/files/%s.mp4?dl=1", id);
    r = req("GET", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    CHECK(strstr(r.head, "attachment; filename=\"00001_20261109-153012.mp4\"") != NULL);
    char out[128];
    snprintf(out, sizeof out, "%s/download.mp4", rec_dir);
    FILE *f = fopen(out, "wb"); fwrite(r.body, 1, r.body_len, f); fclose(f);
    uint64_t il, ticks;
    CHECK_EQ(fmp4_probe_file(out, &il, &ticks), 0);
    CHECK_EQ(ticks, 120 * 3000);                         /* all four parts, joined */
    unlink(out);
    free(r.body);
    snprintf(path, sizeof path, "/files/%s.mp4", id);
    r = req("GET", path, "Range: bytes=-100\r\n", NULL); /* tail of the joined stream */
    CHECK_EQ(r.status, 206);
    CHECK_EQ(r.body_len, 100);
    free(r.body);
}

static void deletes_parts_and_sessions(void) {
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s/002", id);
    resp_t r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    r = req("GET", "/api/sessions", NULL, NULL);
    CHECK(!has(&r, "{\"n\":2,"));
    CHECK(has(&r, "{\"n\":3,"));
    free(r.body);
    snprintf(path, sizeof path, "/api/sessions/%s", id);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
    r = req("DELETE", "/api/sessions/../etc", NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
    r = req("GET", "/files/../../etc/passwd", NULL, NULL);
    CHECK_EQ(r.status, 404);
    free(r.body);
    r = req("GET", "/api/sessions", NULL, NULL);
    CHECK_STR((const char *)r.body, "[]");
    free(r.body);
    CHECK_EQ(rec.used, 0);
}

static void setup(void) {
    fx_load();
    snprintf(rec_dir, sizeof rec_dir, "/tmp/camd-api-XXXXXX");
    if (!mkdtemp(rec_dir)) exit(1);
    cfg_defaults(&cfg);
    snprintf(cfg.rec_dir, sizeof cfg.rec_dir, "%s", rec_dir);
    cfg.segment_sec = 1;
    rec_init(&rec, rec_dir, 1, 0, 1000, free_fn, REC_QUEUE_MAX);
    api = (api_t){ .cfg = &cfg, .rec = &rec, .wall_ms = wall, .set_wall_ms = set_wall };
    http_server_init(&srv, "127.0.0.1", 0, on_request, NULL, NULL, NULL);
}

static void teardown(void) {
    http_server_free(&srv);
    rec_free(&rec);
    rmdir(rec_dir);
    fx_free();
}

TEST_MAIN(setup(); RUN(status_and_start_guards); RUN(sets_clock_from_browser); RUN(records_lists_and_serves);
          RUN(deletes_parts_and_sessions); teardown())
```

- [ ] **Step 2: Run it and see it fail**

Run: `make build/test_api`
Expected: `api.h: No such file or directory`

- [ ] **Step 3: Implement**

`src/api.h`:
```c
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
    /* clocks, injectable for tests */
    int64_t (*wall_ms)(void);               /* CLOCK_REALTIME in ms */
    int (*set_wall_ms)(int64_t epoch_ms);   /* 0 or -1 */
} api_t;

#define API_CLOCK_VALID_MS 1704067200000LL /* 2024-01-01T00:00:00Z: earlier means "not set" */

/* Handle a request. Returns 1 if the path belongs to the API (a response was sent), 0 if not. */
int api_request(api_t *a, http_conn_t *c, const http_req_t *r, uint64_t now_ms);

/* Exposed for tests. */
int api_parse_epoch_ms(const char *body, size_t len, int64_t *out);   /* 0 or -1 */
```

`src/api.c`:
```c
#include "api.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "storage.h"

/* ---------- small JSON builder ---------- */

typedef struct {
    char *p;
    size_t len, cap;
    int oom;
} jb_t;

static void jb(jb_t *b, const char *fmt, ...) {
    if (b->oom) return;
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int n = vsnprintf(b->p ? b->p + b->len : NULL, b->p ? b->cap - b->len : 0, fmt, ap);
        va_end(ap);
        if (n < 0) { b->oom = 1; return; }
        if (b->p && b->len + (size_t)n < b->cap) { b->len += (size_t)n; return; }
        size_t cap = b->cap ? b->cap * 2 : 1024;
        while (cap < b->len + (size_t)n + 1) cap *= 2;
        char *np = realloc(b->p, cap);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = cap;
    }
}

static void send_json(http_conn_t *c, int status, jb_t *b) {
    if (b->oom) http_respond(c, 500, "application/json", "{\"error\":\"oom\"}", 15);
    else http_respond(c, status, "application/json", b->p, b->len);
    free(b->p);
}

static void send_error(http_conn_t *c, int status, const char *code) {
    jb_t b = { 0 };
    jb(&b, "{\"error\":\"%s\"}", code);
    send_json(c, status, &b);
}

/* ---------- status ---------- */

static int clock_set(api_t *a) { return a->wall_ms() >= API_CLOCK_VALID_MS; }

static void status_json(api_t *a, jb_t *b, uint64_t now_ms) {
    recorder_t *r = a->rec;
    uint64_t free_bytes = r->free_bytes(r->rec_dir);
    (void)now_ms;
    jb(b, "{\"rtsp_connected\":%s,\"fps\":%.1f,\"bitrate_kbps\":%.0f,\"live_clients\":%d,\"lost_packets\":%llu,",
       a->rtsp_connected ? "true" : "false", a->fps, a->kbps, a->live_clients, (unsigned long long)a->lost_packets);
    jb(b, "\"recording\":%s,\"armed\":%s,\"session\":\"%s\",\"part\":%d,\"rec_ms\":%u,\"part_ms\":%u,"
          "\"stop_reason\":\"%s\",\"gaps\":%llu,",
       r->state == REC_RECORDING ? "true" : "false", r->state == REC_ARMED ? "true" : "false",
       r->state == REC_RECORDING ? r->id : "", r->state == REC_RECORDING ? r->part : 0,
       rec_session_ms(r), rec_part_ms(r), rec_stop_reason_name(r->stop_reason), (unsigned long long)r->gaps);
    jb(b, "\"free_bytes\":%llu,\"used_bytes\":%llu,\"cap_bytes\":%llu,\"min_free_bytes\":%llu,"
          "\"segment_sec\":%d,\"clock_set\":%s}",
       (unsigned long long)free_bytes, (unsigned long long)r->used, (unsigned long long)r->max_used,
       (unsigned long long)r->min_free, a->cfg->segment_sec, clock_set(a) ? "true" : "false");
}

static void h_status(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)rest;
    jb_t b = { 0 };
    status_json(a, &b, now);
    send_json(c, 200, &b);
}

/* ---------- recording ---------- */

static void h_start(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)rest;
    if (!a->rtsp_connected && a->rec->state == REC_IDLE) { send_error(c, 409, "no_stream"); return; }
    int64_t wall = a->wall_ms();
    if (rec_start(a->rec, wall >= API_CLOCK_VALID_MS ? wall : -1, now) != 0) {
        send_error(c, 409, rec_stop_reason_name(a->rec->stop_reason));
        return;
    }
    h_status(a, c, r, rest, now);
}

static void h_stop(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    rec_stop(a->rec, now);
    h_status(a, c, r, rest, now);
}

int api_parse_epoch_ms(const char *body, size_t len, int64_t *out) {
    char buf[256];
    if (len >= sizeof buf) return -1;
    memcpy(buf, body, len);
    buf[len] = '\0';
    const char *k = strstr(buf, "\"epoch_ms\"");
    if (!k) return -1;
    k += 10;
    while (*k == ' ' || *k == ':') k++;
    char *end;
    long long v = strtoll(k, &end, 10);
    if (end == k) return -1;
    *out = v;
    return 0;
}

static void h_time(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)rest; (void)now;
    int64_t t;
    if (api_parse_epoch_ms((const char *)r->body, r->content_length, &t) != 0 || t < API_CLOCK_VALID_MS) {
        send_error(c, 400, "bad_time");
        return;
    }
    int64_t diff = t - a->wall_ms();
    int changed = 0;
    if (diff >= 2000 || diff <= -2000) {
        if (a->set_wall_ms(t) != 0) { send_error(c, 500, "set_time_failed"); return; }
        changed = 1;
    }
    jb_t b = { 0 };
    jb(&b, "{\"ok\":true,\"changed\":%s}", changed ? "true" : "false");
    send_json(c, 200, &b);
}

/* ---------- recordings ---------- */

static store_active_t active_of(const recorder_t *r) {
    store_active_t act = { NULL, 0, 0 };
    if (r->state == REC_RECORDING) { act.id = r->id; act.part = r->part; act.duration_ms = rec_part_ms(r); }
    return act;
}

static void h_sessions(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)rest; (void)now;
    store_active_t act = active_of(a->rec);
    store_session_t *s;
    size_t n;
    if (store_list(a->rec->rec_dir, &act, &s, &n) != 0) { send_error(c, 500, "storage"); return; }
    jb_t b = { 0 };
    jb(&b, "[");
    for (size_t i = 0; i < n; i++) {
        jb(&b, "%s{\"id\":\"%s\",\"start_ms\":%lld,\"duration_ms\":%u,\"bytes\":%llu,\"recording\":%s,\"parts\":[",
           i ? "," : "", s[i].id, (long long)s[i].start_ms, s[i].duration_ms, (unsigned long long)s[i].bytes,
           s[i].recording ? "true" : "false");
        for (size_t k = 0; k < s[i].nparts; k++)
            jb(&b, "%s{\"n\":%d,\"duration_ms\":%u,\"bytes\":%llu,\"recording\":%s}", k ? "," : "", s[i].parts[k].n,
               s[i].parts[k].duration_ms, (unsigned long long)s[i].parts[k].bytes,
               s[i].parts[k].recording ? "true" : "false");
        jb(&b, "]}");
    }
    jb(&b, "]");
    store_list_free(s, n);
    send_json(c, 200, &b);
}

/* rest = "<id>" or "<id>/<NNN>" (with or without ".mp4" as given by want_ext). Returns 0 and fills id/part
 * (part 0 = whole session), or -1. */
static int parse_target(const char *rest, int want_ext, char id[STORE_ID_LEN], int *part) {
    char buf[64];
    size_t len = strlen(rest);
    if (len >= sizeof buf) return -1;
    memcpy(buf, rest, len + 1);
    if (want_ext) {
        if (len < 5 || strcmp(buf + len - 4, ".mp4") != 0) return -1;
        buf[len - 4] = '\0';
    }
    char *slash = strchr(buf, '/');
    *part = 0;
    if (slash) {
        *slash = '\0';
        if ((*part = store_parse_part(slash + 1)) < 1) return -1;
    }
    if (!store_valid_id(buf)) return -1;
    memcpy(id, buf, strlen(buf) + 1);
    return 0;
}

static void h_files(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)now;
    char id[STORE_ID_LEN];
    int part;
    if (parse_target(rest, 1, id, &part) != 0) { send_error(c, 404, "not_found"); return; }
    const recorder_t *rec = a->rec;
    int active = rec->state == REC_RECORDING && !strcmp(rec->id, id);
    if (active && (part == 0 || part == rec->part)) { send_error(c, 409, "recording"); return; }

    extent_t *ext = NULL, one;
    size_t n = 0;
    uint64_t total = 0;
    if (part == 0) {
        if (store_concat(rec->rec_dir, id, &ext, &n, &total) != 0) { send_error(c, 404, "not_found"); return; }
    } else {
        struct stat st;
        if (store_part_path(one.path, sizeof one.path, rec->rec_dir, id, part) != 0 || stat(one.path, &st) != 0) {
            send_error(c, 404, "not_found");
            return;
        }
        one.off = 0;
        one.len = (uint64_t)st.st_size;
        ext = &one;
        n = 1;
        total = one.len;
    }

    char name[48];
    if (part) snprintf(name, sizeof name, "%s_%03d.mp4", id, part);
    else snprintf(name, sizeof name, "%s.mp4", id);
    const char *disp = strstr(r->query, "dl=1") ? "attachment" : "inline";
    char head[384];
    uint64_t start, end;
    int rr = r->range[0] ? http_parse_range(r->range, total, &start, &end) : 0;
    if (rr < 0) {
        snprintf(head, sizeof head, "Content-Range: bytes */%llu\r\n", (unsigned long long)total);
        http_respond_ex(c, 416, "text/plain", head, "", 0);
    } else if (rr == 1) {
        extent_t *slice = malloc(n * sizeof *slice);
        size_t sn = slice ? extent_slice(ext, n, start, end, slice) : 0;
        snprintf(head, sizeof head,
                 "Accept-Ranges: bytes\r\nContent-Range: bytes %llu-%llu/%llu\r\n"
                 "Content-Disposition: %s; filename=\"%s\"\r\nCache-Control: no-cache\r\n",
                 (unsigned long long)start, (unsigned long long)end, (unsigned long long)total, disp, name);
        if (slice) http_respond_extents(c, 206, "video/mp4", head, slice, sn, end - start + 1);
        else send_error(c, 500, "oom");
        free(slice);
    } else {
        snprintf(head, sizeof head, "Accept-Ranges: bytes\r\nContent-Disposition: %s; filename=\"%s\"\r\n"
                 "Cache-Control: no-cache\r\n", disp, name);
        http_respond_extents(c, 200, "video/mp4", head, ext, n, total);
    }
    if (ext != &one) free(ext);
}

static void refresh_used(recorder_t *r) {
    store_session_t *s;
    size_t n;
    if (store_list(r->rec_dir, NULL, &s, &n) == 0) { rec_set_used(r, store_total_bytes(s, n)); store_list_free(s, n); }
}

static void h_delete(api_t *a, http_conn_t *c, const http_req_t *r, const char *rest, uint64_t now) {
    (void)r; (void)now;
    char id[STORE_ID_LEN];
    int part;
    if (parse_target(rest, 0, id, &part) != 0) { send_error(c, 404, "not_found"); return; }
    if (a->rec->state == REC_RECORDING && !strcmp(a->rec->id, id)) { send_error(c, 409, "recording"); return; }
    int rc = part ? store_delete_part(a->rec->rec_dir, id, part) : store_delete_session(a->rec->rec_dir, id);
    if (rc != 0) { send_error(c, 404, "not_found"); return; }
    refresh_used(a->rec);
    http_respond(c, 200, "application/json", "{\"ok\":true}", 11);
}

/* ---------- routing ---------- */

typedef void (*handler_fn)(api_t *, http_conn_t *, const http_req_t *, const char *rest, uint64_t now);

static const struct {
    const char *method;
    const char *path;
    int prefix;                 /* path is a prefix; the remainder is passed as `rest` */
    handler_fn fn;
} routes[] = {
    { "GET", "/api/status", 0, h_status },
    { "POST", "/api/record/start", 0, h_start },
    { "POST", "/api/record/stop", 0, h_stop },
    { "POST", "/api/time", 0, h_time },
    { "GET", "/api/sessions", 0, h_sessions },
    { "DELETE", "/api/sessions/", 1, h_delete },
    { "GET", "/files/", 1, h_files },
};

int api_request(api_t *a, http_conn_t *c, const http_req_t *r, uint64_t now_ms) {
    int path_known = 0;
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        size_t pl = strlen(routes[i].path);
        int match = routes[i].prefix ? strncmp(r->path, routes[i].path, pl) == 0 && r->path[pl]
                                     : strcmp(r->path, routes[i].path) == 0;
        if (!match) continue;
        path_known = 1;
        if (strcmp(r->method, routes[i].method) != 0) continue;
        routes[i].fn(a, c, r, routes[i].prefix ? r->path + pl : "", now_ms);
        return 1;
    }
    if (path_known) { send_error(c, 405, "method_not_allowed"); return 1; }
    return 0;
}
```

- [ ] **Step 4: Run and see it pass**

Run: `make test`
Expected: `test_api` reports `54 checks, 0 failed`. All 13 suites 0 failed.

- [ ] **Step 5: Commit**

```bash
git add firmware/luckfox/camd/src/api.h firmware/luckfox/camd/src/api.c firmware/luckfox/camd/test/test_api.c
git commit -m "feat(camd): HTTP API for recording, clock, sessions, files and delete"
```

---

### Task 8: Wire it up — main, full UI, dev tools, end-to-end on the PC

**Files:**
- Modify: `firmware/luckfox/camd/src/main.c` (whole file below)
- Modify: `firmware/luckfox/camd/web/index.html` (generated once by the script in Step 2)
- Create: `firmware/luckfox/camd/tools/cdp_live_check.mjs`, `tools/cdp_record_check.mjs`

**Interfaces:**
- Consumes: everything above. The page uses the ids listed in Plan 1 Task 10, plus `playerVideo`, `recLabel`, `recClock`, `tallyTime`, `storeLeft`, `meter` and `filesCount`.
- Produces: the finished Plan 2 daemon and page.

- [ ] **Step 1: Replace `src/main.c`**

```c
/* camd: pulls H.264 from rkipc over RTSP; serves the web UI, live view, recording and files.
 *
 * usage: camd [-c /userdata/camd.conf] [key=value ...]
 * Command-line key=value pairs override the config file (see config.h). */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "api.h"
#include "config.h"
#include "http.h"
#include "live_hub.h"
#include "recorder.h"
#include "rtp_h264.h"
#include "rtsp_client.h"
#include "web_assets.h"
#include "ws.h"

/* http.h states the WS output cap as a number; it must hold the hub's worst case. */
_Static_assert(HTTP_WS_OBUF_MAX >= HUB_BACKLOG_MAX + RTP_H264_AU_MAX + 4096, "HTTP_WS_OBUF_MAX too small for the hub");

typedef struct {
    cfg_t cfg;
    rtsp_client_t rtsp;
    rtp_h264_t rtp;
    live_hub_t hub;
    http_server_t http;
    recorder_t rec;
    api_t api;
    uint32_t rtsp_gen;
    uint64_t now;                      /* monotonic ms of the current loop iteration */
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

static int64_t wall_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int set_wall_ms(int64_t epoch_ms) {
    struct timespec ts = { .tv_sec = (time_t)(epoch_ms / 1000), .tv_nsec = (long)(epoch_ms % 1000) * 1000000L };
    return clock_settime(CLOCK_REALTIME, &ts);
}

/* ---- media path ---- */

static void on_au(void *ctx, const au_t *au) {
    app_t *a = ctx;
    a->win_frames++;
    a->win_bytes += au->len;
    hub_on_au(&a->hub, au, &a->rtp.params);
    rec_on_au(&a->rec, au, &a->rtp.params, a->now);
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

static void on_request(void *ctx, http_server_t *s, http_conn_t *c, const http_req_t *r) {
    (void)s;
    app_t *a = ctx;
    int get = strcmp(r->method, "GET") == 0;
    if (get && strcmp(r->path, "/") == 0) {
        serve_index(a, c);
    } else if (get && strcmp(r->path, "/live") == 0) {
        if (hub_count(&a->hub) >= HUB_MAX_CLIENTS) { http_respond(c, 503, "text/plain", "too many viewers\n", 17); return; }
        if (http_ws_accept(c, r) != 0) { http_respond(c, 400, "text/plain", "websocket only\n", 15); return; }
        if (hub_add(&a->hub, c) != 0) c->closing = 1;   /* no hub slot: don't keep an idle WS */
    } else {
        a->api.rtsp_connected = a->rtsp.state == RTSP_PLAYING;
        a->api.fps = a->fps;
        a->api.kbps = a->kbps;
        a->api.live_clients = hub_count(&a->hub);
        a->api.lost_packets = a->rtp.lost_packets;
        if (!api_request(&a->api, c, r, a->now)) http_respond(c, 404, "text/plain", "not found\n", 10);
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
        fprintf(stderr, "camd: rtsp=%s fps=%.1f kbps=%.0f viewers=%d lost=%llu dropped=%llu rec=%s gaps=%llu\n",
                a->rtsp.state == RTSP_PLAYING ? "playing" : "down", a->fps, a->kbps, hub_count(&a->hub),
                (unsigned long long)a->rtp.lost_packets, (unsigned long long)a->rtp.dropped_aus,
                a->rec.state == REC_RECORDING ? a->rec.id : "-", (unsigned long long)a->rec.gaps);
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
    if (mkdir(a->cfg.rec_dir, 0755) != 0 && errno != EEXIST)
        fprintf(stderr, "camd: cannot create %s: %s (recording will fail)\n", a->cfg.rec_dir, strerror(errno));
    if (rec_init(&a->rec, a->cfg.rec_dir, a->cfg.segment_sec, a->cfg.min_free_mb, a->cfg.max_used_mb, NULL,
                 REC_QUEUE_MAX) != 0) {
        fprintf(stderr, "camd: cannot start the recorder\n");
        return 1;
    }
    a->api = (api_t){ .cfg = &a->cfg, .rec = &a->rec, .wall_ms = wall_ms, .set_wall_ms = set_wall_ms };
    if (rtsp_client_init(&a->rtsp, a->cfg.rtsp_url, on_rtp, on_param, a) != 0) {
        fprintf(stderr, "camd: bad rtsp_url '%s' (numeric IPv4 only)\n", a->cfg.rtsp_url);
        return 2;
    }
    if (http_server_init(&a->http, "0.0.0.0", a->cfg.http_port, on_request, NULL, on_close, a) != 0) {
        fprintf(stderr, "camd: cannot listen on port %d: %s\n", a->cfg.http_port, strerror(errno));
        return 1;
    }
    fprintf(stderr, "camd: http on :%d, camera %s, recordings in %s\n", a->cfg.http_port, a->cfg.rtsp_url,
            a->cfg.rec_dir);

    a->win_start_ms = a->last_log_ms = now_ms();
    while (!stop_requested) {
        uint64_t now = a->now = now_ms();
        rtsp_client_tick(&a->rtsp, now);
        struct pollfd pfd[HTTP_MAX_CONNS + 2];
        size_t n = 0;
        int have_rtsp = rtsp_client_pollfd(&a->rtsp, &pfd[0]);
        if (have_rtsp) n = 1;
        size_t hn = http_server_pollfds(&a->http, pfd + n, HTTP_MAX_CONNS + 1);
        int r = poll(pfd, n + hn, 50);
        if (r < 0 && errno != EINTR) { perror("camd: poll"); break; }
        now = a->now = now_ms();
        if (r > 0) {
            if (have_rtsp && pfd[0].revents) rtsp_client_handle(&a->rtsp, pfd[0].revents, now);
            http_server_handle(&a->http, pfd + n, hn, now);
        }
        http_server_tick(&a->http, now);
        rec_tick(&a->rec, now);
        update_stats(a, now);
    }

    fprintf(stderr, "camd: stopping\n");
    rec_free(&a->rec);                                  /* closes the current part cleanly */
    http_server_free(&a->http);
    rtsp_client_close(&a->rtsp, now_ms());
    hub_free(&a->hub);
    rtp_h264_free(&a->rtp);
    return 0;
}
```

- [ ] **Step 2: Upgrade the page.** Save this script to `/tmp/make_index_v2.py`, run it once from `firmware/luckfox/camd/`, and do **not** commit it.

```python
#!/usr/bin/env python3
"""One-off: turn the live-only web/index.html (Plan 1) into the full UI (Plan 2).

Enables the record button, wires storage, recordings, playback, delete and clock sync to the
API, and fixes the live player's QuotaExceededError path (the shifted fragment was lost).
Save as /tmp/make_index_v2.py and run once from firmware/luckfox/camd/:  python3 /tmp/make_index_v2.py
"""
import re

PATH = "web/index.html"

QUOTA_OLD = """  function pump() {
    if (!sb || sb.updating || !queue.length) return;
    try {
      sb.appendBuffer(queue.shift());
    } catch (e) {
      if (e.name === 'QuotaExceededError') trim(true); else reconnect();
    }
  }"""
QUOTA_NEW = """  function pump() {
    if (!sb || sb.updating || !queue.length) return;
    const seg = queue.shift();
    try {
      sb.appendBuffer(seg);
    } catch (e) {
      if (e.name === 'QuotaExceededError') { queue.unshift(seg); trim(true); } else reconnect();
    }
  }"""

STATUS_START = "  // ---- camera status ----"

APP_SCRIPT = r"""  // ---- formatting ----
  const MON = ['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'];
  const pad = (n) => String(n).padStart(2, '0');
  const hms = (s) => `${pad(Math.floor(s / 3600))}:${pad(Math.floor(s / 60) % 60)}:${pad(Math.floor(s % 60))}`;
  const mmss = (ms) => { const s = Math.round(ms / 1000); return `${pad(Math.floor(s / 60))}:${pad(s % 60)}`; };
  const dur = (ms) => { const s = Math.round(ms / 1000); return s >= 3600 ? `${Math.floor(s / 3600)} h ${Math.floor(s / 60) % 60} min` : s >= 60 ? `${Math.round(s / 60)} min` : `${s} s`; };
  const fmtSize = (b) => b >= 1e9 ? `${(b / 1e9).toFixed(1)} GB` : b >= 1e6 ? `${Math.round(b / 1e6)} MB` : b > 0 ? `${Math.max(1, Math.round(b / 1e3))} kB` : '0 MB';
  const every = (sec) => sec < 60 ? `${sec} s` : `${Math.round(sec / 60)} min`;
  const fmtWhen = (ms) => {
    if (ms == null || ms < 0) return 'Unknown time';
    const d = new Date(ms);
    const year = d.getFullYear() === new Date().getFullYear() ? '' : ` ${d.getFullYear()}`;
    return `${pad(d.getDate())} ${MON[d.getMonth()]}${year} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
  };
  const partName = (n) => String(n).padStart(3, '0');
  const ICON_PLAY = '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M8 5.5v13l10.5-6.5z"/></svg>';
  const ICON_DL = '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 4v11m0 0-4.5-4.5M12 15l4.5-4.5M5 19.5h14"/></svg>';
  const ICON_DEL = '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M4.5 7h15M9.5 7V4.5h5V7m-8 0 .8 12.5h9.4L17.5 7"/></svg>';

  let toastTimer;
  function toast(msg) {
    const t = $('toast');
    t.textContent = msg;
    t.classList.add('show');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => t.classList.remove('show'), 2600);
  }

  async function api(method, path, body) {
    const r = await fetch(path, { method, cache: 'no-store', headers: body ? { 'Content-Type': 'application/json' } : {},
                                  body: body ? JSON.stringify(body) : undefined });
    let data = null;
    try { data = await r.json(); } catch {}
    return { ok: r.ok, status: r.status, data };
  }

  // ---- status: camera, recording, storage ----
  const STOP_TEXT = { disk_full: 'Stopped: the card is full', quota: 'Stopped: recording space used up',
                      write_error: 'Stopped: could not write to the card' };
  let st = null, stAt = 0, busy = false, lastKey = '';

  function renderStatus() {
    const s = st;
    if (!s) return;
    $('vfStats').textContent = `${Math.round(s.fps)} fps   ${(s.bitrate_kbps / 1000).toFixed(1)} Mbps`;
    $('conn').textContent = s.rtsp_connected ? 'Camera connected' : 'No picture';
    $('conn').dataset.state = s.rtsp_connected ? 'on' : 'off';
    $('stRtsp').textContent = s.rtsp_connected ? 'OK' : 'Lost, reconnecting';
    $('stRtsp').className = s.rtsp_connected ? '' : 'bad';
    $('stViewers').textContent = String(s.live_clients);
    $('stClock').textContent = s.clock_set ? 'Set' : 'Not set';
    $('stClock').className = s.clock_set ? 'num' : 'bad num';
    $('stGaps').textContent = s.gaps ? `About ${s.gaps} s` : 'None';
    $('stGaps').className = s.gaps ? 'bad num' : 'num';
    if (!s.rtsp_connected && body.dataset.live === 'ok') setLive('offline');

    const on = s.recording || s.armed;
    body.dataset.rec = s.recording ? 'on' : 'off';
    $('recLabel').textContent = on ? 'Stop' : 'Record';
    $('recBtn').disabled = busy || (!on && (!s.rtsp_connected || body.dataset.space === 'full'));
    $('recSub').textContent = s.recording ? `Part ${s.part}, new part every ${every(s.segment_sec)}`
      : s.armed ? 'Starting at the next keyframe' : (STOP_TEXT[s.stop_reason] || 'Not recording');
    body.dataset.clock = s.clock_set ? 'set' : 'unset';

    const cap = s.cap_bytes, used = s.used_bytes;
    const left = Math.max(0, Math.min(cap - used, s.free_bytes - s.min_free_bytes));
    $('meterBar').style.width = `${Math.min(100, (used / cap) * 100)}%`;
    $('meter').setAttribute('aria-valuenow', String(Math.round(used / 1e6)));
    $('meter').setAttribute('aria-valuemax', String(Math.round(cap / 1e6)));
    $('storeUsed').textContent = `${fmtSize(used)} of ${fmtSize(cap)} used`;
    const bps = Math.max(s.bitrate_kbps, 300) * 125;          /* bytes per second, floor 0.3 Mbps */
    const hours = left / bps / 3600;
    $('storeLeft').textContent = left <= 0 ? 'No recording time left'
      : `About ${Math.floor(hours)} h ${Math.round((hours % 1) * 60)} min of recording left`;
    body.dataset.space = (s.stop_reason === 'disk_full' || s.stop_reason === 'quota' || left <= 0) ? 'full'
      : left < Math.min(cap * 0.1, 500e6) ? 'low' : 'ok';
    tick();
  }

  function tick() {                                          /* smooth timer between polls */
    if (!st) return;
    const ms = st.recording ? st.rec_ms + (Date.now() - stAt) : 0;
    $('recClock').textContent = hms(ms / 1000);
    $('tallyTime').textContent = 'REC ' + hms(ms / 1000);
  }
  setInterval(tick, 250);

  async function pollStatus() {
    try {
      const r = await api('GET', '/api/status');
      if (!r.ok) throw new Error();
      st = r.data;
      stAt = Date.now();
      renderStatus();
      const key = `${st.recording}|${st.session}|${st.part}`;
      if (key !== lastKey) { lastKey = key; loadSessions(); }
    } catch {
      $('conn').textContent = 'Camera unreachable';
      $('conn').dataset.state = 'off';
    }
  }

  $('recBtn').addEventListener('click', async () => {
    if (!st || busy) return;
    busy = true;
    renderStatus();
    const stopping = st.recording || st.armed;
    const r = await api('POST', stopping ? '/api/record/stop' : '/api/record/start');
    busy = false;
    if (r.ok) { st = r.data; stAt = Date.now(); toast(stopping ? 'Recording stopped. It is at the top of Recordings.' : 'Recording started'); }
    else toast(r.data && r.data.error === 'no_stream' ? 'No picture from the camera, so nothing to record'
              : STOP_TEXT[r.data && r.data.error] || 'Could not start recording');
    renderStatus();
    loadSessions();
  });

  // ---- recordings ----
  let sessions = [];
  const expanded = new Set();
  const collapsedLive = new Set();
  const sum = (ss, k) => ss.parts.reduce((a, p) => a + p[k], 0);
  const sessionUrl = (ss) => `/files/${ss.id}.mp4`;
  const partUrl = (ss, n) => `/files/${ss.id}/${partName(n)}.mp4`;

  async function loadSessions() {
    const r = await api('GET', '/api/sessions').catch(() => null);
    if (!r || !r.ok) return;
    sessions = r.data;
    renderFiles();
  }

  function renderFiles() {
    const ul = $('files');
    const focusId = document.activeElement && document.activeElement.getAttribute('aria-controls');
    ul.textContent = '';
    $('filesCount').textContent = `${sessions.length} ${sessions.length === 1 ? 'recording' : 'recordings'}`;
    if (!sessions.length) {
      ul.innerHTML = '<li class="empty">No recordings yet. Press Record to make the first one.</li>';
      return;
    }
    for (const ss of sessions) {
      const live = ss.recording;
      const many = ss.parts.length > 1 || live;
      const open = many && (expanded.has(ss.id) || (live && !collapsedLive.has(ss.id)));
      const off = live ? 'aria-disabled="true" tabindex="-1"' : '';
      const li = document.createElement('li');
      li.className = 'session';
      let from = 0;
      const parts = ss.parts.map((p) => {
        const a = from;
        from += p.duration_ms;
        const offp = p.recording ? 'aria-disabled="true" tabindex="-1"' : '';
        return `<li class="part" data-n="${p.n}">
            <span class="pmeta num"><span>Part ${p.n}</span><span class="muted">${mmss(a)}–${mmss(a + p.duration_ms)}</span><span class="muted">${fmtSize(p.bytes)}</span></span>
            <span class="actions">
              <button type="button" class="btn icon" data-act="play" aria-label="Play part ${p.n}" title="Play part ${p.n}" ${offp}>${ICON_PLAY}</button>
              <a class="btn icon" data-act="dl" href="${partUrl(ss, p.n)}?dl=1" download aria-label="Download part ${p.n}" title="Download part ${p.n}" ${offp}>${ICON_DL}</a>
              <button type="button" class="btn icon danger" data-act="del" aria-label="Delete part ${p.n}" title="Delete part ${p.n}" ${off}>${ICON_DEL}</button>
            </span>
          </li>`;
      }).join('');
      li.innerHTML = `
        <div class="srow">
          <button type="button" class="disc" ${many ? `aria-expanded="${open}" aria-controls="parts-${ss.id}"` : 'disabled'}>
            <span class="chev" aria-hidden="true"></span>
            <span><span class="when">${fmtWhen(ss.start_ms)}</span>${live ? '<span class="badge">Recording</span>' : ''}</span>
            <span class="meta num"><span>${dur(ss.duration_ms)}</span><span>${fmtSize(ss.bytes)}</span><span>${ss.parts.length} ${ss.parts.length === 1 ? 'part' : 'parts'}</span></span>
          </button>
          <div class="actions">
            <button type="button" class="btn" data-act="play" ${off}>Play</button>
            <a class="btn" data-act="dl" href="${sessionUrl(ss)}?dl=1" download ${off}>${ss.parts.length > 1 ? 'Download all' : 'Download'}</a>
            <button type="button" class="btn danger" data-act="del" ${off}>Delete</button>
          </div>
        </div>
        ${many ? `<ul class="parts" id="parts-${ss.id}" ${open ? '' : 'hidden'}>${parts}</ul>` : ''}`;
      const disc = li.querySelector('.disc');
      if (many) disc.addEventListener('click', () => {
        const nowOpen = disc.getAttribute('aria-expanded') !== 'true';
        if (live) { nowOpen ? collapsedLive.delete(ss.id) : collapsedLive.add(ss.id); }
        else { nowOpen ? expanded.add(ss.id) : expanded.delete(ss.id); }
        renderFiles();
      });
      if (!live) {
        li.querySelector('.srow [data-act="play"]').addEventListener('click', () => play(ss));
        li.querySelector('.srow [data-act="del"]').addEventListener('click', () => askDelete(ss));
      }
      for (const row of li.querySelectorAll('.part')) {
        const n = Number(row.dataset.n);
        const p = ss.parts.find((x) => x.n === n);
        if (!p.recording) row.querySelector('[data-act="play"]').addEventListener('click', () => play(ss, n));
        if (!live) row.querySelector('[data-act="del"]').addEventListener('click', () => askDelete(ss, n));
      }
      ul.append(li);
    }
    if (focusId) document.querySelector(`[aria-controls="${focusId}"]`)?.focus();
  }

  const player = $('player');
  const playerVideo = $('playerVideo');
  function play(ss, n) {
    $('playerTitle').textContent = `${fmtWhen(ss.start_ms)} recording`;
    if (n) {
      const idx = ss.parts.findIndex((x) => x.n === n);
      const from = ss.parts.slice(0, idx).reduce((a, p) => a + p.duration_ms, 0);
      const p = ss.parts[idx];
      $('playerSub').textContent = `Part ${n} of ${ss.parts.length}, ${mmss(from)}–${mmss(from + p.duration_ms)}`;
      playerVideo.src = partUrl(ss, n);
    } else {
      $('playerSub').textContent = ss.parts.length > 1 ? `All ${ss.parts.length} parts, ${dur(ss.duration_ms)}` : dur(ss.duration_ms);
      playerVideo.src = sessionUrl(ss);
    }
    player.showModal();
    playerVideo.play().catch(() => {});
  }
  player.addEventListener('close', () => { playerVideo.pause(); playerVideo.removeAttribute('src'); playerVideo.load(); });

  function askDelete(ss, n) {
    const d = $('confirm');
    const part = n ? ss.parts.find((x) => x.n === n) : null;
    const bytes = part ? part.bytes : ss.bytes;
    $('confirmTitle').textContent = part ? `Delete part ${n} of the ${fmtWhen(ss.start_ms)} recording?` : `Delete the ${fmtWhen(ss.start_ms)} recording?`;
    $('confirmBody').textContent = part
      ? `${fmtSize(bytes)} will be removed from the camera's card. The other parts stay. This can't be undone.`
      : `All ${ss.parts.length} ${ss.parts.length === 1 ? 'part' : 'parts'} (${fmtSize(bytes)}) will be removed from the camera's card. This can't be undone.`;
    d.returnValue = '';
    d.onclose = async () => {
      const go = d.returnValue === 'delete';
      d.returnValue = '';
      if (!go) return;
      const r = await api('DELETE', part ? `/api/sessions/${ss.id}/${partName(n)}` : `/api/sessions/${ss.id}`);
      toast(r.ok ? (part ? 'Part deleted' : 'Recording deleted') : 'Could not delete: it may be recording');
      loadSessions();
      pollStatus();
    };
    d.showModal();
  }

  // ---- start ----
  api('POST', '/api/time', { epoch_ms: Date.now() }).finally(pollStatus);
  setInterval(pollStatus, 2000);
  setInterval(() => { if (document.visibilityState === 'visible') loadSessions(); }, 15000);
  connect();
})();
</script>"""


def sub_once(pattern, repl, text, flags=re.S):
    new, n = re.subn(pattern, lambda _m: repl, text, count=1, flags=flags)
    assert n == 1, f"pattern not found: {pattern[:60]}"
    return new


def main():
    s = open(PATH, encoding="utf-8").read()
    assert QUOTA_OLD in s
    s = s.replace(QUOTA_OLD, QUOTA_NEW, 1)
    i = s.index(STATUS_START)
    j = s.index("})();\n</script>", i) + len("})();\n</script>")
    s = s[:i] + APP_SCRIPT + s[j:]
    s = sub_once(r'<button type="button" class="rec-btn" id="recBtn" disabled>', '<button type="button" class="rec-btn" id="recBtn">', s)
    s = sub_once(r'<span class="sub" id="recSub">Recording comes in the next build</span>', '<span class="sub" id="recSub">Not recording</span>', s)
    s = sub_once(r'<ul class="files-list" id="files"><li class="empty">Recording comes in the next build.</li></ul>',
                 '<ul class="files-list" id="files"><li class="empty">Loading recordings…</li></ul>', s)
    s = sub_once(r'<video controls playsinline preload="metadata"></video>\s*<span class="player-note">.*?</span>',
                 '<video id="playerVideo" controls playsinline preload="metadata"></video>', s)
    s = sub_once(r"\.player-note \{[^}]*\}\n", "", s)
    s = sub_once(r'<button class="btn solid-danger" value="delete">Delete file</button>',
                 '<button class="btn solid-danger" value="delete">Delete</button>', s)
    open(PATH, "w", encoding="utf-8").write(s)
    print(f"wrote {PATH} ({len(s.encode())} bytes)")


if __name__ == "__main__":
    main()
```

Run: `python3 /tmp/make_index_v2.py && grep -c 'Recording comes\|player-note' web/index.html`
Expected: `wrote web/index.html (54517 bytes)` then `0`.

Run: `node -e "const s=require('fs').readFileSync('web/index.html','utf8');for(const m of s.matchAll(/<script>([\s\S]*?)<\/script>/g))new Function(m[1]);console.log('ok')"`
Expected: `ok`

- [ ] **Step 3: Add the DevTools check tools**

`tools/cdp_live_check.mjs`:
```javascript
// Live-view check of a running camd page through the Chrome DevTools protocol: prints the player
// state at t=3 s and t=6 s (expect live "ok", currentTime advancing ~3 s, readyState 4) and saves a screenshot.
// usage: google-chrome --headless=new --autoplay-policy=no-user-gesture-required --remote-debugging-port=9333 \
//          --user-data-dir=build/chrome-prof http://127.0.0.1:8090/ &
//        node --experimental-websocket tools/cdp_live_check.mjs 9333 build/live.png
const [port, out] = process.argv.slice(2);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let targets;
for (let i = 0; i < 50; i++) {
  try { targets = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (targets.some(t => t.type === 'page')) break; } catch {}
  await sleep(200);
}
const page = targets.find((t) => t.type === 'page');
const ws = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((r) => ws.addEventListener('open', r));
let id = 0; const pending = new Map();
ws.addEventListener('message', (ev) => { const m = JSON.parse(ev.data); if (pending.has(m.id)) { pending.get(m.id)(m.result); pending.delete(m.id); } });
const call = (method, params = {}) => new Promise((r) => { const i = ++id; pending.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const evalJs = async (expr) => (await call('Runtime.evaluate', { expression: expr, returnByValue: true })).result.value;
const probe = `(() => { const v = document.getElementById('live'); const b = v.buffered;
  return { live: document.body.dataset.live, res: document.getElementById('vfRes').textContent,
    t: +v.currentTime.toFixed(2), paused: v.paused, ready: v.readyState, w: v.videoWidth, h: v.videoHeight,
    buffered: b.length ? [+b.start(0).toFixed(2), +b.end(b.length-1).toFixed(2)] : [],
    delay: document.getElementById('vfDelay').textContent, box: [v.clientWidth, v.clientHeight], err: v.error && v.error.message }; })()`;
await sleep(3000);
console.log('t=3s', JSON.stringify(await evalJs(probe)));
await sleep(3000);
console.log('t=6s', JSON.stringify(await evalJs(probe)));
const shot = await call('Page.captureScreenshot', { format: 'png' });
(await import('fs')).writeFileSync(out, Buffer.from(shot.data, 'base64'));
ws.close();
```

`tools/cdp_record_check.mjs`:
```javascript
// End-to-end UI check of a running camd page through the Chrome DevTools protocol:
// record 25 s, stop, list, play the joined session and seek, download, delete a part and the session.
// usage: google-chrome --headless=new --autoplay-policy=no-user-gesture-required --remote-debugging-port=9340 \
//          --user-data-dir=build/chrome-e2e http://127.0.0.1:8091/ &
//        node --experimental-websocket tools/cdp_record_check.mjs 9340 build/e2e.png
// Run camd with segment_sec=10 so 25 s gives three parts.
const [port, shot] = process.argv.slice(2);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let t; for (let i = 0; i < 50; i++) { try { t = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (t.some(x => x.type === 'page')) break; } catch {} await sleep(200); }
const ws = new WebSocket(t.find(x => x.type === 'page').webSocketDebuggerUrl); await new Promise(r => ws.addEventListener('open', r));
let id = 0; const pend = new Map(); ws.addEventListener('message', e => { const m = JSON.parse(e.data); if (pend.has(m.id)) { pend.get(m.id)(m.result); pend.delete(m.id); } });
const call = (method, params = {}) => new Promise(r => { const i = ++id; pend.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const ev = async (expr) => { const r = await call('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true }); if (r.exceptionDetails) return { EXC: r.exceptionDetails.exception?.description }; return r.result.value; };
const ui = `(() => ({ rec: document.body.dataset.rec, live: document.body.dataset.live, space: document.body.dataset.space, clock: document.body.dataset.clock,
  btn: document.getElementById('recLabel').textContent, btnDisabled: document.getElementById('recBtn').disabled,
  sub: document.getElementById('recSub').textContent, clockTxt: document.getElementById('recClock').textContent,
  store: document.getElementById('storeUsed').textContent, left: document.getElementById('storeLeft').textContent,
  files: [...document.querySelectorAll('#files .session')].map(li => li.querySelector('.srow').innerText.replace(/\\s+/g,' ').trim()),
  parts: document.querySelectorAll('#files .part').length }))()`;
await sleep(4000);
console.log('start  ', JSON.stringify(await ev(ui)));
await ev(`document.getElementById('recBtn').click(), 1`);
await sleep(25000);
console.log('rec 25s', JSON.stringify(await ev(ui)));
await ev(`document.getElementById('recBtn').click(), 1`);
await sleep(3000);
console.log('stopped', JSON.stringify(await ev(ui)));
// play the whole session and seek
console.log('play   ', JSON.stringify(await ev(`new Promise(res => { const b = document.querySelector('#files .session .srow [data-act="play"]'); b.click();
  const v = document.getElementById('playerVideo'); const t0 = performance.now();
  v.addEventListener('loadedmetadata', () => { const d = v.duration; v.addEventListener('seeked', () => res({ open: document.getElementById('player').open, src: v.getAttribute('src'), duration: d, seekedTo: v.currentTime, ms: Math.round(performance.now() - t0), sub: document.getElementById('playerSub').textContent }), { once: true }); v.currentTime = 15; }, { once: true });
  setTimeout(() => res({ timeout: true, ready: v.readyState, err: v.error && v.error.message }), 8000); })`)));
await ev(`document.getElementById('player').close(), 1`);
// download link
console.log('dl     ', JSON.stringify(await ev(`(async () => { const a = document.querySelector('#files .session .srow [data-act="dl"]'); const r = await fetch(a.href); const b = await r.arrayBuffer();
  return { href: a.getAttribute('href'), status: r.status, disp: r.headers.get('content-disposition'), bytes: b.byteLength }; })()`)));
// expand and delete one part, then the session
await ev(`document.querySelector('#files .session .disc').click(), 1`); await sleep(300);
console.log('expand ', JSON.stringify(await ev(ui)));
await ev(`document.querySelector('#files .part [data-act="del"]').click(), 1`); await sleep(300);
console.log('confirm', JSON.stringify(await ev(`({ open: document.getElementById('confirm').open, title: document.getElementById('confirmTitle').textContent })`)));
await ev(`document.querySelector('#confirm button[value="delete"]').click(), 1`); await sleep(1500);
console.log('delpart', JSON.stringify(await ev(ui)));
await ev(`document.querySelector('#files .session .srow [data-act="del"]').click(), 1`); await sleep(300);
await ev(`document.querySelector('#confirm button[value="delete"]').click(), 1`); await sleep(1500);
console.log('delsess', JSON.stringify(await ev(ui)));
const s = await call('Page.captureScreenshot', { format: 'png' });
(await import('fs')).writeFileSync(shot, Buffer.from(s.data, 'base64'));
ws.close();
```

- [ ] **Step 4: Build**

Run: `make test && make host && make arm`
Expected: all 13 suites 0 failed. `build/camd` and `build/camd-arm` link with no warnings.

- [ ] **Step 5: End to end on the PC with the fake camera.** Use PIDs to stop everything. Never `pkill -f` a pattern that appears in your own command line.

```bash
mkdir -p build/rec-e2e && rm -rf build/rec-e2e/*
python3 tools/fake_camera.py --port 8554 test/fixtures/testsrc_640x360_30fps_4s.h264 > build/fake.log 2>&1 & FC=$!
./build/camd -c /dev/null rtsp_url=rtsp://127.0.0.1:8554/live/0 http_port=8091 web_dir=web \
    "rec_dir=$PWD/build/rec-e2e" segment_sec=10 > build/camd.log 2>&1 & CD=$!
timeout 20 bash -c 'until curl -s localhost:8091/api/status | grep -q "rtsp_connected\":true"; do sleep 0.3; done'
google-chrome --headless=new --disable-gpu --autoplay-policy=no-user-gesture-required --window-size=1440,900 \
    --remote-debugging-port=9340 --user-data-dir=build/chrome-e2e http://127.0.0.1:8091/ > build/chrome.log 2>&1 & CH=$!
node --experimental-websocket tools/cdp_record_check.mjs 9340 build/e2e.png
kill $CH $CD $FC
```

Expected, matching the reference run from plan authoring:

| Line | Expected |
|---|---|
| `start` | `rec "off"`, `btn "Record"`, `files []` |
| `rec 25s` | `rec "on"`, `btn "Stop"`, `sub "Part 3, new part every 10 s"`, clock about `00:00:24`, one session marked Recording with 3 parts |
| `stopped` | the same session, about 25 s, 3 parts, `rec "off"` |
| `play` | dialog open, `src "/files/<id>.mp4"`, duration about 24.8, `seekedTo` 15, `sub "All 3 parts, 25 s"` |
| `dl` | `status 200`, disposition `attachment; filename="<id>.mp4"`, bytes > 0 |
| `confirm` | dialog open, title `Delete part 1 of the … recording?` |
| `delpart` | 2 parts left |
| `delsess` | `files []`, storage back to `0 MB of 4.7 GB used` |

- [ ] **Step 6: Commit**

```bash
git add firmware/luckfox/camd/src/main.c firmware/luckfox/camd/web/index.html \
        firmware/luckfox/camd/tools/cdp_live_check.mjs firmware/luckfox/camd/tools/cdp_record_check.mjs
git commit -m "feat(camd): recording, recordings list, playback and downloads in the web UI"
```

---

### Task 9: Record on the board

**Files:** none new.

**Interfaces:**
- Consumes: `build/camd-arm` (Task 8).
- Produces: a verified board run. Plan 3 adds autostart.

- [ ] **Step 1: Deploy and start with short parts**

```bash
scp build/camd-arm luckfox:/root/camd.new
ssh luckfox 'killall camd 2>/dev/null; sleep 1; mv /root/camd.new /root/camd; \
  (/root/camd -c /dev/null http_port=8080 rec_dir=/rec segment_sec=10 > /tmp/camd.log 2>&1 &)'
timeout 20 bash -c 'until curl -s 172.32.0.93:8080/api/status | grep -q "rtsp_connected\":true"; do sleep 0.5; done'
curl -s -X POST -d "{\"epoch_ms\":$(date +%s%3N)}" 172.32.0.93:8080/api/time
curl -s -X POST 172.32.0.93:8080/api/record/start
```
Expected: `{"ok":true,"changed":true}` (or `false` if the clock was already right), then status JSON with `"armed":true`.

- [ ] **Step 2: Measure while recording with a viewer connected.** Keep `http://172.32.0.93:8080/` open in a browser or in headless Chrome.

```bash
timeout 40 bash -c 'until curl -s 172.32.0.93:8080/api/status | grep -q "\"part\":3"; do sleep 1; done'
ssh luckfox 'grep VmRSS /proc/$(pidof camd)/status; for i in 1 2 3; do top -b -n 1 | grep /root/camd | grep -v grep; sleep 2; done'
```
Expected: VmRSS ≤ 4096 kB (the reference run gave 1412 kB) and camd CPU ≤ 15 % (reference 0–8 %).

- [ ] **Step 3: Stop, download the joined session and verify it**

```bash
curl -s -X POST 172.32.0.93:8080/api/record/stop
ID=$(curl -s 172.32.0.93:8080/api/sessions | grep -o '"id":"[^"]*"' | head -1 | cut -d'"' -f4)
curl -s -o build/board_session.mp4 "172.32.0.93:8080/files/$ID.mp4?dl=1"
ffprobe -v error -count_frames -select_streams v:0 -show_entries stream=width,height,nb_read_frames:format=duration -of default=nw=1 build/board_session.mp4
ffmpeg -v error -i build/board_session.mp4 -f null - && echo "decode clean"
ssh luckfox "ls -l /rec/$ID; cat /rec/$ID/index"
```
Expected:

- 1920×1080, `nb_read_frames` ≈ 30 × duration (reference: 856 frames / 28.53 s);
- `decode clean`;
- 3 parts, with index lines `001 11000`, `002 10000`, `003 …`. The first part is one GOP longer because it rotates at the first keyframe after 10 s.

- [ ] **Step 4: Clean up and record the result**

```bash
curl -s -X DELETE "172.32.0.93:8080/api/sessions/$ID"
ssh luckfox 'killall camd; sleep 1; (/root/camd -c /dev/null http_port=8080 > /tmp/camd.log 2>&1 &)'   # default 5-min parts
git commit --allow-empty -m "test(camd): recording verified on board — <frames> frames/<s> s 1080p, RSS <kB> kB, CPU <pct>%"
```

---

## Plan 3 (after this plan lands)

- `make deploy`, `make deploy-rkipc`, and an inittab respawn entry.
- `/userdata/camd.conf` installed on the board.
- Acceptance checks A1–A10 (spec §8.5). These include Safari/iOS live view and seeking (A4), a power cut during recording (A5), and the Grid/theme toggles in a real browser.
