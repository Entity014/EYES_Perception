# camd Plan 3 — deploy, hardening and acceptance Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make camd start on boot and restart by itself on the Luckfox board, fix what Plan 2 carried over, and run every on-device acceptance check A1–A10 from the spec with recorded results.

**Architecture:**
- **Code changes (Tasks 1–3):**
  - stop never blocks the loop on a stalled card;
  - glibc malloc settings that keep RSS near the working set;
  - a stable "recording time left" estimate.
- **Board and tooling (Tasks 2 and 4):**
  - an inittab `::respawn:` wrapper and `make deploy`;
  - a load tool (3 WebSocket viewers, a download and RSS/CPU sampling);
  - a headless-Chrome UI check.
- **Acceptance (Tasks 5–7):** results go in `firmware/luckfox/camd/ACCEPTANCE.md`. Tasks 5–6 are run by an agent over SSH. Task 7 is done with the user on their phones, tablet and the power plug.

**Tech Stack:** C11 (static ARMv7 hard-float, glibc), BusyBox init/ash on the board, Python 3 stdlib (load tool), Node 20 + Chrome DevTools protocol (UI check), ffmpeg/ffprobe on the PC.

**Spec:** `docs/superpowers/specs/2026-11-09-luckfox-camd-design.md` (§8.3 config, §8.4 deploy, §8.5 acceptance table A1–A10, §9 UI).

## Global Constraints

- Board: Luckfox Pico Mini A at `root@172.32.0.93` over USB RNDIS (PC side is `172.32.0.100`). 33 MB RAM, about 12 MB free. camd RSS ≤ 4 MB, CPU ≤ 15 % (spec A7).
- **Never read or write the raw SD device `/dev/mmcblk1`.** It is a fake-capacity card and hangs at around 9–10 GiB. Use files on the mounted filesystems only.
- **rkipc:** never edit `/userdata/rkipc.ini` while rkipc runs (it rewrites the file on exit). Restart it only through `deploy/rkipc-restart.sh` (Task 2), which follows the safe order: `killall rkipc; killall udhcpc`, wait for exit, edit, then `setsid /oem/usr/bin/rkipc -a /oem/usr/share/iqfiles`.
- **Recordings:** delete board recordings only by explicit session id (`DELETE /api/sessions/<id>`). Never bulk-delete `/rec`.
- **Killing processes:** kill by PID or `killall camd`. Never `pkill -f` a pattern that also appears in your own command line.
- **Git:**
  - stage only explicit paths under `firmware/luckfox/` and `docs/`;
  - never touch `firmware/tools/usb-viewer/` or `firmware/tools/usb-viewer.zip` (the user's uncommitted work);
  - work on branch `feat/luckfox-camd`;
  - end each commit with your own harness's `Co-Authored-By:` trailer.
- Config file on the board: `/userdata/camd.conf`, `key=value`. The keys are `rtsp_url http_port rec_dir segment_sec min_free_mb max_used_mb`. Defaults (spec §8.3): `rtsp_url=rtsp://127.0.0.1:554/live/0`, `http_port=80`, `rec_dir=/rec`, `segment_sec=300`, `min_free_mb=200`, `max_used_mb=4500`.
- The UI is English only and uses JetBrains Mono. It must work on Chrome/Edge/Firefox (current) and Safari/iOS 17.1+.
- Builds:
  - `make test`: every suite at `0 failed`, ASan/UBSan clean;
  - `make host` and `make arm`: no warnings;
  - if `writer.c` or `recorder.c` changes, run `test_recorder` 20× and under TSan (the commands from Plan 2, Task 6):

    ```bash
    for i in $(seq 20); do ./build/test_recorder 2>&1 | grep -q " 0 failed" || echo FAIL; done
    cc -std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -pthread -Wall -Wextra -Werror -Isrc -Itest -g -O1 -fsanitize=thread \
       -o build/test_recorder_tsan test/test_recorder.c $(ls src/*.c | grep -v main.c) test/annexb.c test/fixture.c
    setarch -R ./build/test_recorder_tsan 2>&1 | grep -E "WARNING|checks"
    ```

    Expected: the loop prints nothing; TSan prints `N checks, 0 failed` and no `WARNING: ThreadSanitizer`.
- All commands below run from `firmware/luckfox/camd/` unless stated otherwise. The repo path contains spaces: always quote paths.

---

## File map

| File | Task | Responsibility |
|---|---|---|
| `src/writer.h`, `src/writer.c` | 1 | `writer_wait_idle_ms` (bounded wait); condvar on `CLOCK_MONOTONIC` |
| `src/api.h`, `src/api.c` | 1 | bounded stop; `repair_pending` + `api_tick` (lazy index repair) |
| `src/main.c` | 1, 2 | call `api_tick`; `mallopt` settings |
| `src/storage.h` | 1 | correct the `store_repair_index` comment |
| `test/test_api.c` | 1 | stalled-card stop test |
| `deploy/camd.conf`, `deploy/camd-run`, `deploy/install.sh`, `deploy/rkipc-restart.sh` | 2 | board install and boot |
| `Makefile` | 2, 3 | `deploy`, `deploy-rkipc`, `restart-rkipc`, `web-test` |
| `../config/README.md` | 2 | how camd is installed and started on the board |
| `web/index.html` | 3 | stable recording-time-left estimate |
| `tools/test_estimate.mjs` | 3 | unit test of the estimate functions |
| `tools/load_check.py` | 4 | viewers + download + RSS/CPU sampling with pass/fail |
| `tools/cdp_ui_check.mjs` | 4 | theme toggle, Grid toggle, layouts at phone/tablet/desktop |
| `ACCEPTANCE.md` | 5, 6, 7 | A1–A10 results |
| spec `§9` Extras line | 3 | describe the estimate |

---

### Task 1: Stop never blocks the loop on a stalled card

Plan 2's `h_stop` calls `writer_wait_idle`, which has no time limit. On a stalled card that freezes live view and the whole API. The fix: wait at most 1.5 s. If the writer is still busy, return anyway and let the main loop run the index repair once the writer is idle.

**Files:**
- Modify: `src/writer.h` (declaration after `writer_wait_idle`), `src/writer.c` (`writer_start` condvar init; new function after `writer_wait_idle`)
- Modify: `src/api.h`, `src/api.c` (`h_stop`, new `api_tick`)
- Modify: `src/main.c` (main loop, after `rec_tick`)
- Modify: `src/storage.h` (comment above `store_repair_index`)
- Test: `test/test_api.c`

**Interfaces:**
- Consumes:
  - `writer_idle(writer_t *)`;
  - `writer_hold(writer_t *, int)`;
  - `writer_wait_idle(writer_t *)`;
  - `store_repair_index(const char *rec_dir, const char *skip_id)`;
  - `recorder_t` fields `state`, `id`, `rec_dir`, `writer`;
  - `REC_IDLE` and `REC_RECORDING`.
- Produces:
  - `int writer_wait_idle_ms(writer_t *w, unsigned timeout_ms)`, which returns 0 when idle and -1 on timeout;
  - `#define API_STOP_WAIT_MS 1500`;
  - the `api_t` field `int repair_pending`;
  - `void api_tick(api_t *a)`.

- [ ] **Step 1: Write the failing tests** — add to `test/test_api.c` before `static void setup(void)`. Add `#include <time.h>` to the includes.

```c
static long ms_since(const struct timespec *t0) {
    struct timespec t1;
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return (long)(t1.tv_sec - t0->tv_sec) * 1000L + (t1.tv_nsec - t0->tv_nsec) / 1000000L;
}

/* A healthy card: Stop waits for the writer and repairs at once; nothing is left pending. */
static void stop_repairs_at_once(void) {
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    feed(0, 60);
    CHECK_EQ(rec.state, REC_RECORDING);
    char sid[STORE_ID_LEN];
    snprintf(sid, sizeof sid, "%s", rec.id);
    r = req("POST", "/api/record/stop", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    CHECK_EQ(api.repair_pending, 0);
    CHECK(writer_idle(&rec.writer));
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s", sid);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
}

/* A stalled card: Stop answers after at most API_STOP_WAIT_MS and the index repair runs later,
 * from api_tick, once the writer is idle. */
static void stop_is_bounded_on_a_stalled_card(void) {
    resp_t r = req("POST", "/api/record/start", NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
    feed(0, 60);
    CHECK_EQ(rec.state, REC_RECORDING);
    char sid[STORE_ID_LEN];
    snprintf(sid, sizeof sid, "%s", rec.id);
    writer_hold(&rec.writer, 1);                          /* the card stops answering */
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    r = req("POST", "/api/record/stop", NULL, NULL);
    long ms = ms_since(&t0);
    CHECK_EQ(r.status, 200);
    CHECK(has(&r, "\"recording\":false"));
    free(r.body);
    CHECK(ms >= API_STOP_WAIT_MS - 50);
    CHECK(ms < API_STOP_WAIT_MS + 1000);
    CHECK_EQ(api.repair_pending, 1);
    api_tick(&api);                                      /* writer still held: nothing to do yet */
    CHECK_EQ(api.repair_pending, 1);
    writer_hold(&rec.writer, 0);
    writer_wait_idle(&rec.writer);
    api_tick(&api);
    CHECK_EQ(api.repair_pending, 0);
    CHECK_EQ(store_repair_index(rec_dir, NULL), 0);      /* every closed part has its index line */
    char path[128];
    snprintf(path, sizeof path, "/api/sessions/%s", sid);
    r = req("DELETE", path, NULL, NULL);
    CHECK_EQ(r.status, 200);
    free(r.body);
}
```

Add both to `TEST_MAIN`, after `RUN(delete_waits_for_the_writer);`:

```c
          RUN(stop_repairs_at_once); RUN(stop_is_bounded_on_a_stalled_card);
```

- [ ] **Step 2: Run the tests and watch them fail**

Run: `make build/test_api`
Expected: compile errors `'api_t' has no member named 'repair_pending'`, `implicit declaration of function 'api_tick'` and `'API_STOP_WAIT_MS' undeclared`.

- [ ] **Step 3: Add the bounded wait to the writer**

In `src/writer.h`, after the `writer_wait_idle` line:

```c
/* Like writer_wait_idle, but gives up after timeout_ms. 0 = idle, -1 = still busy. */
int writer_wait_idle_ms(writer_t *w, unsigned timeout_ms);
```

In `src/writer.c` `writer_start`, replace `pthread_cond_init(&w->cv, NULL);` with:

```c
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);   /* /api/time may step the wall clock */
    pthread_cond_init(&w->cv, &ca);
    pthread_condattr_destroy(&ca);
```

In `src/writer.c`, after `writer_wait_idle`:

```c
int writer_wait_idle_ms(writer_t *w, unsigned timeout_ms) {
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += timeout_ms / 1000u;
    dl.tv_nsec += (long)(timeout_ms % 1000u) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&w->mu);
    int rc = 0;
    while (w->head || w->busy) {
        if (pthread_cond_timedwait(&w->cv, &w->mu, &dl) == ETIMEDOUT) {
            rc = (w->head || w->busy) ? -1 : 0;
            break;
        }
    }
    pthread_mutex_unlock(&w->mu);
    return rc;
}
```

(`<errno.h>` and `<time.h>` are already included in `writer.c`.)

- [ ] **Step 4: Bounded stop and lazy repair in the API**

In `src/api.h`:
- add `#define API_STOP_WAIT_MS 1500  /* longest a Stop request waits for the card */` next to `API_CLOCK_VALID_MS`;
- add a field to `api_t` after `lost_packets`:

```c
    int repair_pending;          /* a Stop timed out waiting for the writer: api_tick repairs later */
```

and a declaration after `api_request`:

```c
/* Call once per loop iteration: runs a deferred index repair once the writer is idle. */
void api_tick(api_t *a);
```

In `src/api.c`, replace the `if (was_recording) { ... }` block in `h_stop` with:

```c
    if (was_recording) {
        /* Wait a little so a healthy card finishes the CLOSE and nothing is left unindexed. A stalled
         * card must not freeze live view and the API: then the repair waits for api_tick. */
        if (writer_wait_idle_ms(&a->rec->writer, API_STOP_WAIT_MS) == 0) store_repair_index(a->rec->rec_dir, NULL);
        else a->repair_pending = 1;
    }
```

Add after `h_stop`:

```c
void api_tick(api_t *a) {
    if (!a->repair_pending || !writer_idle(&a->rec->writer)) return;
    a->repair_pending = 0;
    /* A new recording may have started meanwhile: never touch the session being written. */
    store_repair_index(a->rec->rec_dir, a->rec->state == REC_IDLE ? NULL : a->rec->id);
}
```

`api_tick` is a public function, so put it after the static handlers and before the `routes[]` table.

In `src/main.c`, add `api_tick(&a->api);` after `rec_tick(&a->rec, now);` in the main loop.

- [ ] **Step 5: Fix the stale storage.h comment**

Replace the comment above `store_repair_index` in `src/storage.h` with:

```c
/* Make sure every closed part has an index line ("NNN duration_ms"), probing each missing part
 * once, in every session except skip_id (the one being recorded; NULL = all). The index is
 * rewritten atomically (tmp + fdatasync + rename), which also drops a torn last line. The writer
 * must not be working on these sessions. Returns the number of lines added. */
```

- [ ] **Step 6: Run the tests and watch them pass**

Run: `make test 2>&1 | grep -E "checks|CHECK failed|error"`
Expected: every suite prints `N checks, 0 failed`. `test_api` has 2 more tests than before.

Run the TSan loop from Global Constraints (writer.c changed).
Expected: 20 clean runs and no `WARNING: ThreadSanitizer`.

Run: `make clean && make host arm 2>&1 | grep -iE "warning|error"`
Expected: no output.

- [ ] **Step 7: Commit**

```bash
git add src/writer.h src/writer.c src/api.h src/api.c src/main.c src/storage.h test/test_api.c
git commit -m "fix(camd): Stop waits at most 1.5 s for the card, index repair deferred to the loop"
```

---

### Task 2: Install on the board — respawn wrapper, config, `make deploy`, malloc settings

**Files:**
- Create: `deploy/camd.conf`, `deploy/camd-run`, `deploy/install.sh`, `deploy/rkipc-restart.sh`
- Modify: `Makefile` (new targets at the end), `src/main.c` (`mallopt` at the start of `main`)
- Modify: `../config/README.md` (new section at the end)

**Interfaces:**
- Consumes: `build/camd-arm` (`make arm`); `-c <conf>` and `key=value` arguments of camd; `../config/userdata/rkipc.ini`, `../config/oem/RkLunch.sh`.
- Produces: `make deploy`, `make deploy-rkipc` and `make restart-rkipc`, with the variable `BOARD ?= root@172.32.0.93`. On the board, `/usr/bin/camd`, `/usr/bin/camd-run`, `/userdata/camd.conf` and the inittab line `::respawn:/usr/bin/camd-run`. camd logs go to syslog with tag `camd` (`/var/log/messages`, in RAM, rotated by syslogd).

Board facts this task relies on (checked 2026-11-10):
- BusyBox init reads `/etc/inittab`, which has no camd line yet.
- `/etc/init.d/S21appinit` starts rkipc through `RkLunch.sh`.
- `/var/log` is a link to `/tmp`, a 16 MB tmpfs.
- `logger`, `killall` and `socat` exist.
- `scp` needs `-O`.

A camd that was started by hand earlier, from `/root/camd`, may still be running and holding port 80.

- [ ] **Step 1: malloc settings** — in `src/main.c` add `#include <malloc.h>` with the other system includes. Then add these lines as the first statements of `main`:

```c
#if defined(__GLIBC__) && !defined(__SANITIZE_ADDRESS__)
    /* GOP buffers (up to 1 MiB) and other big blocks come from mmap and go back to the kernel on
     * free; the writer thread shares the main arena. Keeps RSS near the working set (spec A7). */
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_MMAP_THRESHOLD, 64 * 1024);
    mallopt(M_TRIM_THRESHOLD, 128 * 1024);
#endif
```

Run: `make test 2>&1 | grep -E "checks|failed" | grep -v " 0 failed"; make host arm 2>&1 | grep -iE "warning|error"`
Expected: no output.

- [ ] **Step 2: Board files** — create them exactly as below.

`deploy/camd.conf`:

```
# camd settings (spec §8.3). make deploy copies this file to /userdata/camd.conf.
rtsp_url=rtsp://127.0.0.1:554/live/0
http_port=80
rec_dir=/rec
segment_sec=300
min_free_mb=200
max_used_mb=4500
```

`deploy/camd-run`:

```sh
#!/bin/sh
# Started by /etc/inittab (::respawn:/usr/bin/camd-run); init starts it again when it exits.
# camd's messages go to syslog: /var/log/messages (RAM, rotated by syslogd).
/usr/bin/camd -c /userdata/camd.conf 2>&1 | logger -t camd
sleep 2   # a camd that exits at once (bad config) must not spin the CPU in a respawn loop
```

`deploy/install.sh` (runs on the board through `ssh ... sh -s`):

```sh
# Installs the files make deploy copied to the board and (re)starts camd. Stops a recording in progress.
set -e
chmod 755 /usr/bin/camd.new /usr/bin/camd-run
old=$(pidof camd || true)
mv /usr/bin/camd.new /usr/bin/camd
[ -n "$old" ] && kill $old                       # SIGTERM: camd closes the current part cleanly
if ! grep -q '^::respawn:/usr/bin/camd-run$' /etc/inittab; then
    cp /etc/inittab /etc/inittab.before-camd
    echo '::respawn:/usr/bin/camd-run' >> /etc/inittab
    kill -HUP 1                                  # BusyBox init re-reads inittab and starts new entries
fi
i=0
while :; do
    new=$(pidof camd || true)
    [ -n "$new" ] && [ "$new" != "$old" ] && break
    i=$((i + 1))
    [ $i -le 15 ] || { echo "camd did not start; see /var/log/messages"; exit 1; }
    sleep 1
done
echo "camd running, pid $new"
```

`deploy/rkipc-restart.sh` (runs on the board; installs new rkipc files if `make deploy-rkipc` copied them, then restarts rkipc in the safe order):

```sh
# Restart rkipc safely: it rewrites /userdata/rkipc.ini on exit, and udhcpc inherits its sockets
# (keeping :554 bound), so stop both, wait, change files, then start rkipc again.
set -e
. /etc/profile
killall rkipc 2>/dev/null || true
killall udhcpc 2>/dev/null || true
i=0
while pidof rkipc >/dev/null; do
    i=$((i + 1))
    [ $i -le 20 ] || { echo "rkipc did not exit"; exit 1; }
    sleep 1
done
if [ -f /tmp/rkipc.ini.new ]; then
    cp /userdata/rkipc.ini /userdata/rkipc.ini.before-deploy
    mv /tmp/rkipc.ini.new /userdata/rkipc.ini
fi
if [ -f /tmp/RkLunch.sh.new ]; then
    mv /tmp/RkLunch.sh.new /oem/usr/bin/RkLunch.sh
    chmod 755 /oem/usr/bin/RkLunch.sh
fi
cd / && setsid /oem/usr/bin/rkipc -a /oem/usr/share/iqfiles >/tmp/rkipc.log 2>&1 </dev/null &
sleep 2
pidof rkipc >/dev/null && echo "rkipc running, pid $(pidof rkipc)"
```

- [ ] **Step 3: Makefile targets** — append to `Makefile`:

```make
# ---- board (spec §8.4) ----
BOARD ?= root@172.32.0.93
SSH   ?= ssh -o ConnectTimeout=5
SCP   ?= scp -O -o ConnectTimeout=5

# Binary, wrapper, config and (once) the inittab respawn line; restarts camd (stops a recording).
deploy: $(BUILD)/camd-arm
	$(SCP) $(BUILD)/camd-arm $(BOARD):/usr/bin/camd.new
	$(SCP) deploy/camd-run $(BOARD):/usr/bin/camd-run
	$(SCP) deploy/camd.conf $(BOARD):/userdata/camd.conf
	$(SSH) $(BOARD) 'sh -s' < deploy/install.sh

# Push the known-good rkipc baseline and restart rkipc in the safe order.
deploy-rkipc:
	$(SCP) ../config/userdata/rkipc.ini $(BOARD):/tmp/rkipc.ini.new
	$(SCP) ../config/oem/RkLunch.sh $(BOARD):/tmp/RkLunch.sh.new
	$(SSH) $(BOARD) 'sh -s' < deploy/rkipc-restart.sh

# Restart rkipc without changing its files (acceptance A10).
restart-rkipc:
	$(SSH) $(BOARD) 'sh -s' < deploy/rkipc-restart.sh

.PHONY: deploy deploy-rkipc restart-rkipc
```

If the Makefile already has a `.PHONY` line, add the three names to it instead of adding a second line.

Run: `make -n deploy | head -5`
Expected: the `scp -O` and `ssh` command lines, with no Makefile errors.

- [ ] **Step 4: Document it** — append to `../config/README.md`:

````markdown
## camd on the board

`make deploy` (in `firmware/luckfox/camd/`) installs:

| Board path | From | Notes |
|---|---|---|
| `/usr/bin/camd` | `build/camd-arm` | static ARMv7 binary |
| `/usr/bin/camd-run` | `camd/deploy/camd-run` | wrapper; logs to syslog with tag `camd` (`/var/log/messages`) |
| `/userdata/camd.conf` | `camd/deploy/camd.conf` | settings, spec §8.3 |
| `/etc/inittab` line `::respawn:/usr/bin/camd-run` | `camd/deploy/install.sh` | added once; backup at `/etc/inittab.before-camd` |

camd starts at boot after the rc scripts, retries RTSP until rkipc is up, and is restarted by init if it exits.

- **Restart camd:** `killall camd`.
- **Stop it for good:** remove the inittab line, then `kill -HUP 1; killall camd`.
- **Logs:** `grep camd /var/log/messages`.

`make deploy-rkipc` pushes `userdata/rkipc.ini` and `oem/RkLunch.sh` and restarts rkipc in the safe order. `make restart-rkipc` restarts rkipc only.
````

- [ ] **Step 5: Deploy and check** — this touches the board, so follow Global Constraints.

Run: `make deploy`
Expected: it ends with `camd running, pid N`.

Run: `ssh root@172.32.0.93 'grep -n camd-run /etc/inittab; ps | grep -E "camd|logger" | grep -v grep; grep camd /var/log/messages | tail -3'`
Expected: one inittab line. The processes `/bin/sh /usr/bin/camd-run`, `/usr/bin/camd -c /userdata/camd.conf` and `logger -t camd` are running. The log contains `camd: http on :80, camera rtsp://127.0.0.1:554/live/0, recordings in /rec`.

Run: `ssh root@172.32.0.93 'killall camd'; sleep 5; ssh root@172.32.0.93 'pidof camd'; curl -s -m5 http://172.32.0.93/api/status | head -c 120`
Expected: a new pid (respawned) and status JSON with `"rtsp_connected":true`.

Run `make deploy` a second time.
Expected: `camd running`, and still exactly one inittab line (`grep -c camd-run /etc/inittab` prints `1`).

- [ ] **Step 6: Commit**

```bash
git add src/main.c deploy/camd.conf deploy/camd-run deploy/install.sh deploy/rkipc-restart.sh Makefile ../config/README.md
git commit -m "feat(camd): make deploy with inittab respawn, rkipc restart targets, malloc settings"
```

---

### Task 3: A stable "recording time left" estimate

The user saw `About 33 h 5 min of recording left` swing up and down. The cause: the page divides the free bytes by the **live bitrate of the last second**. H.264 at this rkipc setting uses 0.2–2 Mbps depending on how much the scene moves (180–350 kbps was measured on a still scene). The fix has three parts:
- use the average bitrate of what has actually been recorded;
- fall back to a slowly smoothed live bitrate when there is less than 1 min of recordings;
- round the text, so it changes in steps instead of every poll.

This also fixes a rounding bug where the old formula could print `60 min`.

**Files:**
- Modify: `web/index.html` (estimate block in the script, the `bps`/`storeLeft` lines in `renderStatus`)
- Create: `tools/test_estimate.mjs`
- Modify: `Makefile` (`web-test` target)
- Modify: spec `docs/superpowers/specs/2026-11-09-luckfox-camd-design.md` §9 table, row "Extras"

**Interfaces:**
- Consumes: `/api/status` fields `bitrate_kbps`; the page's `sessions` array (from `/api/sessions`, items `{bytes, duration_ms, recording}`). `sessions` is declared with `let` before the first `pollStatus()` call, so `renderStatus` may read it.
- Produces: the page functions `smoothBps(prevBps, kbps)`, `recordedBps(list)` and `leftText(leftBytes, bps)`, between the markers `/* <estimate> */` and `/* </estimate> */`.

- [ ] **Step 1: Write the failing test** — create `tools/test_estimate.mjs`:

```js
// Unit test for the "recording time left" functions in web/index.html (between the <estimate> markers).
// usage: node tools/test_estimate.mjs web/index.html
import { readFileSync } from 'node:fs';
const src = readFileSync(process.argv[2] || 'web/index.html', 'utf8');
const m = src.match(/\/\* <estimate> \*\/([\s\S]*?)\/\* <\/estimate> \*\//);
if (!m) { console.error('FAIL: no <estimate> block in index.html'); process.exit(1); }
const { smoothBps, recordedBps, leftText } = new Function(`${m[1]}; return { smoothBps, recordedBps, leftText };`)();
let failed = 0, run = 0;
const eq = (got, want, what) => { run++; if (got !== want) { failed++; console.error(`FAIL ${what}: got ${JSON.stringify(got)}, want ${JSON.stringify(want)}`); } };

// leftText: rounding steps, no "60 min", h-only and min-only forms
eq(leftText(0, 1000), 'No recording time left', 'empty');
eq(leftText(30 * 1000, 1000), 'Less than 1 min of recording left', 'under a minute');
eq(leftText(45.4 * 60 * 1000, 1000), 'About 45 min of recording left', 'minutes');
eq(leftText(59.7 * 60 * 1000, 1000), 'About 1 h of recording left', '59.7 min rounds to 1 h, never "60 min"');
eq(leftText(95 * 60 * 1000, 1000), 'About 1 h 40 min of recording left', '10-min steps under 10 h');
eq(leftText(33.08 * 3600 * 1000, 1000), 'About 33 h of recording left', '30-min steps from 10 h');
eq(leftText(33.3 * 3600 * 1000, 1000), 'About 33 h 30 min of recording left', '30-min step up');

// recordedBps: finished sessions only, needs >= 60 s, bytes per second
eq(recordedBps([]), 0, 'no recordings');
eq(recordedBps([{ bytes: 1e6, duration_ms: 30000, recording: false }]), 0, 'under 60 s is not enough');
eq(recordedBps([{ bytes: 6e6, duration_ms: 60000, recording: false }, { bytes: 9e9, duration_ms: 1000, recording: true }]),
   100000, 'ignores the session being recorded');

// smoothBps: first value taken as is (floored at 0.3 Mbps), then moves 1/15 of the way per poll
eq(smoothBps(0, 2000), 250000, 'first sample');
eq(smoothBps(0, 100), 37500, 'floor 0.3 Mbps');
eq(smoothBps(250000, 300), 250000 + (37500 - 250000) / 15, 'one poll moves 1/15');

console.error(`${run} checks, ${failed} failed`);
process.exit(failed ? 1 : 0);
```

Append to `Makefile`:

```make
web-test:
	node tools/test_estimate.mjs web/index.html

.PHONY: web-test
```

(If `.PHONY` already lists names, add `web-test` there instead.)

Run: `make web-test`
Expected: `FAIL: no <estimate> block in index.html`, exit 1.

- [ ] **Step 2: Implement** — in `web/index.html`, put this block directly before `function renderStatus() {`:

```js
  /* <estimate> recording time left. The live bitrate swings 0.2–2 Mbps with the scene, so the
     estimate uses the average of what was actually recorded, and only falls back to a slowly
     smoothed live bitrate (about 30 s at one status poll every 2 s) while there is too little. */
  function smoothBps(prev, kbps) {
    const x = Math.max(kbps, 300) * 125;                    /* bytes per second, floor 0.3 Mbps */
    return prev ? prev + (x - prev) / 15 : x;
  }
  function recordedBps(list) {
    let bytes = 0, ms = 0;
    for (const s of list) if (!s.recording) { bytes += s.bytes; ms += s.duration_ms; }
    return ms >= 60000 ? bytes * 1000 / ms : 0;
  }
  function leftText(left, bps) {
    if (left <= 0) return 'No recording time left';
    const min = left / bps / 60;
    if (min < 1) return 'Less than 1 min of recording left';
    const step = min >= 600 ? 30 : min >= 60 ? 10 : 1;     /* the text changes in steps, not every poll */
    const m = Math.round(min / step) * step;
    const h = Math.floor(m / 60), r = m % 60;
    return `About ${h ? `${h} h` : ''}${h && r ? ' ' : ''}${r ? `${r} min` : ''} of recording left`;
  }
  /* </estimate> */
  let liveBps = 0;
```

In `renderStatus`, replace these four lines:

```js
    const bps = Math.max(s.bitrate_kbps, 300) * 125;          /* bytes per second, floor 0.3 Mbps */
    const hours = left / bps / 3600;
    $('storeLeft').textContent = left <= 0 ? 'No recording time left'
      : `About ${Math.floor(hours)} h ${Math.round((hours % 1) * 60)} min of recording left`;
```

with:

```js
    liveBps = smoothBps(liveBps, s.bitrate_kbps);
    $('storeLeft').textContent = leftText(left, recordedBps(sessions) || liveBps);
```

- [ ] **Step 3: Run and check**

Run: `make web-test`
Expected: `13 checks, 0 failed`.

Run: `node -e "const s=require('fs').readFileSync('web/index.html','utf8');for(const m of s.matchAll(/<script>([\s\S]*?)<\/script>/g)) new Function(m[1]);console.log('syntax ok')"`
Expected: `syntax ok`.

Run: `make test 2>&1 | grep -E "failed" | grep -v " 0 failed"; make host arm 2>&1 | grep -iE "warning|error"`
Expected: no output. The page is embedded in the binary, so the build must still succeed.

- [ ] **Step 4: Update the spec** — in the §9 table row `| Extras |`, replace `"About N h M min of recording left" estimate.` with:

`"About N h M min of recording left": free bytes over the average bitrate of finished recordings (a smoothed live bitrate until there is 1 min of them), rounded to 1/10/30-min steps.`

- [ ] **Step 5: Commit**

```bash
git add web/index.html tools/test_estimate.mjs Makefile ../../../docs/superpowers/specs/2026-11-09-luckfox-camd-design.md
git commit -m "fix(camd): recording-time-left uses the recorded bitrate and rounds, so it no longer swings"
```

---

### Task 4: Measurement and UI-check tools

**Files:**
- Create: `tools/load_check.py`, `tools/cdp_ui_check.mjs`

**Interfaces:**
- Consumes:
  - `GET /live`, a WebSocket that sends a JSON text `{"type":"meta",...}`, then a binary init segment (`ftyp`), then binary one-frame fragments (`moof` at bytes 4–8);
  - `HUB_MAX_CLIENTS 3`;
  - `/api/status`, `/api/record/start` and `/api/record/stop`;
  - the page element ids `themeBtn`, `gridBtn`, `thirds`, `files`, plus the classes `.stage` and `.side` (desktop layout ≥ 1024 px).
- Produces:
  - `python3 tools/load_check.py --host H [--port P] [--viewers N] [--seconds S] [--record] [--download PATH] [--sample ssh:USER@HOST|local]`. It prints a report and `RESULT PASS` or `RESULT FAIL`, and exits 0 or 1.
  - `node --experimental-websocket tools/cdp_ui_check.mjs <devtools-port> <url> <screenshot-prefix>`. It prints one line per check, `PASS name` or `FAIL name: detail`, and exits 0 or 1.

- [ ] **Step 1: Write `tools/load_check.py`**

```python
#!/usr/bin/env python3
"""Load check for camd (spec A7, A8): N live viewers, an optional download, optional recording,
and RSS/CPU of the camd process sampled once a second.

usage: python3 tools/load_check.py --host 172.32.0.93 --viewers 3 --seconds 120 --record \
           --download /files/<id>.mp4 --sample ssh:root@172.32.0.93
Pass: every viewer >= 28 fps in every 1-s window (after a 3 s warm-up), camd RSS <= 4096 kB,
average CPU <= 15 %, no new recording gaps. CPU from /proc/<pid>/stat with CLK_TCK = 100."""
import argparse, base64, json, os, socket, struct, subprocess, sys, threading, time, urllib.request

def http_json(base, method, path):
    req = urllib.request.Request(base + path, method=method, data=b"" if method == "POST" else None)
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"null")

class Reader:
    def __init__(self, s, rest): self.s, self.buf = s, bytearray(rest)
    def take(self, n):
        while len(self.buf) < n:
            d = self.s.recv(65536)
            if not d: raise ConnectionError("closed")
            self.buf += d
        out = bytes(self.buf[:n]); del self.buf[:n]; return out

def ws_open(host, port, path):
    s = socket.create_connection((host, port), timeout=5)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET {path} HTTP/1.1\r\nHost: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        d = s.recv(4096)
        if not d: raise ConnectionError("closed during handshake")
        buf += d
    head, rest = buf.split(b"\r\n\r\n", 1)
    status = head.split(b"\r\n", 1)[0].decode()
    if " 101 " not in status: raise ConnectionError(status)
    return s, Reader(s, rest)

def ws_send(s, op, data):                      # client frames are masked (RFC 6455)
    mask = os.urandom(4)
    n = len(data)
    hdr = bytes([0x80 | op]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n))
    s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

def ws_messages(s, r):
    msg, op0 = bytearray(), 0
    while True:
        b0, b1 = r.take(2)
        op, fin, n = b0 & 0x0F, b0 & 0x80, b1 & 0x7F
        if n == 126: n = struct.unpack(">H", r.take(2))[0]
        elif n == 127: n = struct.unpack(">Q", r.take(8))[0]
        mask = r.take(4) if b1 & 0x80 else None
        data = r.take(n)
        if mask: data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        if op == 8: return
        if op == 9: ws_send(s, 10, data); continue
        if op == 10: continue
        if op: op0 = op
        msg += data
        if fin:
            yield op0, bytes(msg)
            msg = bytearray()

def viewer(host, port, deadline, out):
    try:
        s, r = ws_open(host, port, "/live")
        s.settimeout(3)
        for op, data in ws_messages(s, r):
            if op == 2 and data[4:8] == b"moof": out["t"].append(time.monotonic())
            if time.monotonic() >= deadline: break
        s.close()
    except Exception as e:
        out["error"] = str(e)

def downloader(base, path, deadline, out):
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(base + path, timeout=10) as r:
                while time.monotonic() < deadline:
                    d = r.read(262144)
                    if not d: break
                    out["bytes"] += len(d)
            out["rounds"] += 1
        except Exception as e:
            out["error"] = str(e); return

SAMPLER = ('p=$(pidof camd); [ -n "$p" ] || { echo none; exit 1; }; '
           'while :; do set -- $(cut -d" " -f14,15 /proc/$p/stat); '
           'r=$(sed -n "s/^VmRSS: *\\([0-9]*\\).*/\\1/p" /proc/$p/status); echo "$1 $2 $r"; sleep 1; done')

def sampler(target, deadline, out):
    cmd = ["sh", "-c", SAMPLER] if target == "local" else ["ssh", "-o", "ConnectTimeout=5", target[4:], SAMPLER]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
    try:
        for line in p.stdout:
            if line.strip() == "none": out["error"] = "camd not running"; break
            ut, st, rss = (int(x) for x in line.split())
            out["s"].append((time.monotonic(), ut + st, rss))
            if time.monotonic() >= deadline: break
    finally:
        p.kill()

def windows(ts, t0, t1):
    return [sum(1 for t in ts if t0 + k <= t < t0 + k + 1) for k in range(int(t1 - t0))]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True); ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--viewers", type=int, default=3); ap.add_argument("--seconds", type=float, default=60)
    ap.add_argument("--record", action="store_true"); ap.add_argument("--download")
    ap.add_argument("--sample", help="ssh:USER@HOST or local")
    a = ap.parse_args()
    base = f"http://{a.host}:{a.port}"
    code, st0 = http_json(base, "GET", "/api/status")
    if code != 200: sys.exit(f"status {code}")
    if a.record:
        code, body = http_json(base, "POST", "/api/record/start")
        if code != 200: sys.exit(f"record start {code} {body}")
    start = time.monotonic(); deadline = start + a.seconds
    views = [{"t": [], "error": None} for _ in range(a.viewers)]
    dl = {"bytes": 0, "rounds": 0, "error": None}
    smp = {"s": [], "error": None}
    th = [threading.Thread(target=viewer, args=(a.host, a.port, deadline, v)) for v in views]
    if a.download: th.append(threading.Thread(target=downloader, args=(base, a.download, deadline, dl)))
    if a.sample: th.append(threading.Thread(target=sampler, args=(a.sample, deadline, smp)))
    for t in th: t.start()
    for t in th: t.join(a.seconds + 15)
    session = ""
    if a.record:
        session = http_json(base, "GET", "/api/status")[1].get("session", "")
        http_json(base, "POST", "/api/record/stop")
    code, st1 = http_json(base, "GET", "/api/status")
    ok = True
    print(f"duration {a.seconds:.0f} s, viewers {a.viewers}, record {a.record}, download {a.download or '-'}")
    for i, v in enumerate(views):
        w = windows(v["t"], start + 3, deadline - 0.5)
        gaps = [b - a_ for a_, b in zip(v["t"], v["t"][1:]) if a_ >= start + 3]
        fmin = min(w) if w else 0
        print(f"viewer {i + 1}: fragments {len(v['t'])}, fps min {fmin}, max gap {max(gaps) * 1000 if gaps else 0:.0f} ms"
              + (f", error {v['error']}" if v["error"] else ""))
        if fmin < 28 or v["error"]: ok = False
    if a.download:
        print(f"download: {dl['bytes'] / 1e6:.1f} MB in {a.seconds:.0f} s = {dl['bytes'] / 1e6 / a.seconds:.2f} MB/s, "
              f"{dl['rounds']} full rounds" + (f", error {dl['error']}" if dl["error"] else ""))
        if dl["error"]: ok = False
    if a.sample:
        s = smp["s"]
        if len(s) >= 2:
            cpu = [(b[1] - a_[1]) / (b[0] - a_[0]) for a_, b in zip(s, s[1:])]   # ticks/s = % at CLK_TCK 100
            avg = (s[-1][1] - s[0][1]) / (s[-1][0] - s[0][0])
            rss = max(x[2] for x in s)
            print(f"camd: RSS max {rss} kB, CPU avg {avg:.1f} % max {max(cpu):.1f} % ({len(s)} samples)")
            if rss > 4096 or avg > 15: ok = False
        else:
            print(f"camd: no samples ({smp['error']})"); ok = False
    g0, g1 = st0.get("gaps", 0), st1.get("gaps", 0)
    print(f"recording gaps: {g0} -> {g1}" + (f", session {session}" if session else ""))
    if a.record and g1 != g0 and g1 != 0: ok = False
    print("RESULT", "PASS" if ok else "FAIL")
    sys.exit(0 if ok else 1)

if __name__ == "__main__":
    main()
```

About the gaps check: `gaps` is never reset in `src/recorder.c` (it counts for the whole camd run). So "no new gaps" means the value after equals the value before. The line `if a.record and g1 != g0 and g1 != 0` checks exactly that. Leave it as written.

- [ ] **Step 2: Write `tools/cdp_ui_check.mjs`**

```js
// UI checks in headless Chrome (spec §9, §9.1): layout at phone/tablet/desktop sizes, the theme
// toggle (switch, persist across reload, switch back to following the system), and the Grid toggle.
// usage: google-chrome --headless=new --remote-debugging-port=9341 --user-data-dir=build/chrome-ui about:blank &
//        node --experimental-websocket tools/cdp_ui_check.mjs 9341 http://172.32.0.93/ build/ui
import { writeFileSync } from 'node:fs';
const [port, url, prefix] = process.argv.slice(2);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let t; for (let i = 0; i < 50; i++) { try { t = await (await fetch(`http://127.0.0.1:${port}/json`)).json(); if (t.some(x => x.type === 'page')) break; } catch {} await sleep(200); }
const ws = new WebSocket(t.find(x => x.type === 'page').webSocketDebuggerUrl); await new Promise(r => ws.addEventListener('open', r));
let id = 0; const pend = new Map(); ws.addEventListener('message', e => { const m = JSON.parse(e.data); if (pend.has(m.id)) { pend.get(m.id)(m.result); pend.delete(m.id); } });
const call = (method, params = {}) => new Promise(r => { const i = ++id; pend.set(i, r); ws.send(JSON.stringify({ id: i, method, params })); });
const ev = async (expr) => { const r = await call('Runtime.evaluate', { expression: expr, awaitPromise: true, returnByValue: true }); if (r.exceptionDetails) return { EXC: r.exceptionDetails.exception?.description }; return r.result.value; };
let failed = 0;
const check = (name, ok, detail) => { if (!ok) failed++; console.log(ok ? `PASS ${name}` : `FAIL ${name}: ${JSON.stringify(detail)}`); };
const load = async () => { await call('Page.navigate', { url }); await sleep(3000); };

await call('Page.enable');
await call('Emulation.setEmulatedMedia', { features: [{ name: 'prefers-color-scheme', value: 'light' }] });
const sizes = [['phone', 390, 844, true], ['tablet', 820, 1180, true], ['desktop', 1440, 900, false]];
for (const [name, w, h, mobile] of sizes) {
  await call('Emulation.setDeviceMetricsOverride', { width: w, height: h, deviceScaleFactor: 1, mobile });
  await load();
  const m = await ev(`(() => ({ sw: document.documentElement.scrollWidth, iw: innerWidth, sh: document.documentElement.scrollHeight, ih: innerHeight,
    stage: document.querySelector('.stage')?.getBoundingClientRect().bottom, side: document.querySelector('.side')?.getBoundingClientRect().bottom,
    filesOverflow: getComputedStyle(document.getElementById('files')).overflowY }))()`);
  check(`${name}: no horizontal scroll`, m.sw <= m.iw, m);
  if (name === 'desktop') {
    check('desktop: full viewport, page does not scroll', m.sh <= m.ih + 1, m);
    check('desktop: both columns end on the same line', m.stage !== undefined && Math.abs(m.stage - m.side) <= 2, m);
    check('desktop: recordings scroll inside their panel', ['auto', 'scroll'].includes(m.filesOverflow), m);
  }
  const shot = await call('Page.captureScreenshot', { format: 'png' });
  writeFileSync(`${prefix}-${name}.png`, Buffer.from(shot.data, 'base64'));
}

// theme toggle (system = light)
const bg = `getComputedStyle(document.body).backgroundColor`;
await ev(`localStorage.removeItem('color-scheme'), 1`); await load();
const bg0 = await ev(bg);
await ev(`document.getElementById('themeBtn').click(), 1`); await sleep(300);
const bg1 = await ev(bg), stored1 = await ev(`localStorage.getItem('color-scheme')`);
check('theme: toggle switches to dark', bg1 !== bg0 && stored1 === 'dark', { bg0, bg1, stored1 });
await load();
check('theme: choice survives reload', (await ev(bg)) === bg1, { after: await ev(bg) });
await ev(`document.getElementById('themeBtn').click(), 1`); await sleep(300);
const stored2 = await ev(`localStorage.getItem('color-scheme')`);
check('theme: back to system clears the stored choice', (await ev(bg)) === bg0 && stored2 === null, { stored2 });

// grid toggle
const grid = `({ hidden: document.getElementById('thirds').hidden, pressed: document.getElementById('gridBtn').getAttribute('aria-pressed') })`;
await ev(`document.getElementById('gridBtn').click(), 1`); await sleep(200);
const g1 = await ev(grid);
check('grid: on', g1.hidden === false && g1.pressed === 'true', g1);
await ev(`document.getElementById('gridBtn').click(), 1`); await sleep(200);
const g2 = await ev(grid);
check('grid: off', g2.hidden === true && g2.pressed === 'false', g2);

console.log(failed ? `${failed} FAILED` : 'ALL PASS');
ws.close();
process.exit(failed ? 1 : 0);
```

Note on the `localStorage` values: the spec (§9.1) says the stored value is the scheme picked, and that it is removed when the pick matches the system. Read the theme script in `web/index.html` to confirm that the value stored is `'dark'` or `'light'`. If the page stores something else, fix the expectation in the check script, not the page, and report it.

- [ ] **Step 3: Try both tools on the PC** — fake camera and host camd. Kill by PID afterwards.

```bash
make host
python3 tools/fake_camera.py --port 8554 test/fixtures/testsrc_640x360_30fps_4s.h264 > build/fake.log 2>&1 & FC=$!
sleep 1
build/camd rtsp_url=rtsp://127.0.0.1:8554/live/0 http_port=8092 "rec_dir=$PWD/build/rec-load" & CD=$!
sleep 3
python3 tools/load_check.py --host 127.0.0.1 --port 8092 --viewers 3 --seconds 20 --record --sample local
google-chrome --headless=new --remote-debugging-port=9341 --user-data-dir="$PWD/build/chrome-ui" about:blank & GC=$!
node --experimental-websocket tools/cdp_ui_check.mjs 9341 http://127.0.0.1:8092/ build/ui
kill $GC $CD $FC
```

Expected:
- `load_check` prints 3 viewer lines with `fps min` ≥ 28, plus a `camd: RSS max ... CPU avg ...` line and `RESULT PASS`. On the PC, ASan makes RSS large. If RSS is the only failing line, that is expected: say so in the report and do not change the thresholds.
- `cdp_ui_check` prints `ALL PASS`.

Open `build/ui-phone.png`, `build/ui-tablet.png` and `build/ui-desktop.png` and look at them.

Clean up afterwards. Delete only the test session, by id, through the API, before killing camd: `curl -X DELETE http://127.0.0.1:8092/api/sessions/<id>` with the id printed by load_check. Then `rmdir build/rec-load`.

- [ ] **Step 4: Commit**

```bash
git add tools/load_check.py tools/cdp_ui_check.mjs
git commit -m "test(camd): load check (viewers, download, RSS/CPU) and headless UI check"
```

---

### Task 5: Board acceptance, automated part 1 — A9 reboot and A10 rkipc restart

Run on the board after Tasks 1–4 are deployed (`make deploy`). Create `ACCEPTANCE.md` here; Tasks 6 and 7 append to it.

**Files:**
- Create: `ACCEPTANCE.md`

**Interfaces:**
- Consumes:
  - `make deploy`, `make restart-rkipc`;
  - `/api/status` fields `recording`, `armed`, `rtsp_connected` and `fps`;
  - `/api/sessions`.
- Produces: an `ACCEPTANCE.md` with this header and table, which later tasks fill in:

```markdown
# camd acceptance (spec §8.5)

Board: Luckfox Pico Mini A, rkipc H.264 1080p30 GOP 30. camd commit: <git rev-parse --short HEAD>.

| # | Check | Pass rule | Result | Evidence |
|---|---|---|---|---|
| A1 | Live view Chrome PC/Android, Safari iPad/iPhone | ~30 fps, delay ≤ 1 s | | |
| A2 | Record 12 min | 1 session, 3 parts, each plays | | |
| A3 | Download all of A2 | 21,600 ± 30 frames, no decode errors | | |
| A4 | Seek in player, Chrome + Safari | within 1 s of target | | |
| A5 | Pull power while recording | last part plays to ≤ 5 s before the cut | | |
| A6 | Card full (low max_used_mb) | stops, UI shows reason, no files deleted | | |
| A7 | camd while recording + live | RSS ≤ 4 MB, CPU ≤ 15 % | | |
| A8 | Live while downloading | live fps ≥ 28 | | |
| A9 | Reboot | camd up idle, nothing records until Record | | |
| A10 | Restart rkipc | camd reconnects, :554 not stuck | | |
| UI | Theme + Grid toggles, layouts | cdp_ui_check ALL PASS + real browser | | |
```

- [ ] **Step 1: Deploy the current branch**

Run: `make deploy`
Expected: `camd running, pid N`.

- [ ] **Step 2: A9 — reboot.** Record the sessions first, then reboot.

```bash
curl -s -m5 http://172.32.0.93/api/sessions > build/a9-before.json
ssh root@172.32.0.93 reboot
sleep 60
for i in $(seq 30); do curl -s -m3 http://172.32.0.93/api/status && break; sleep 5; done; echo
sleep 60
curl -s -m5 http://172.32.0.93/api/status; echo
curl -s -m5 http://172.32.0.93/api/sessions > build/a9-after.json
cmp build/a9-before.json build/a9-after.json && echo "sessions unchanged"
```

Pass:
- both status lines show `"recording":false,"armed":false`;
- the second status line also shows `"rtsp_connected":true` and `fps` 29–31;
- the output ends with `sessions unchanged`.

Fill in A9 with the status excerpts.

- [ ] **Step 3: A10 — restart rkipc**

```bash
make restart-rkipc
for i in $(seq 30); do s=$(curl -s -m3 http://172.32.0.93/api/status); echo "$s" | grep -q '"rtsp_connected":true' && break; sleep 2; done
echo "reconnected after about $((i * 2)) s: $s" | head -c 300; echo
sleep 10; curl -s -m5 http://172.32.0.93/api/status | grep -o '"fps":[0-9.]*'
ssh root@172.32.0.93 'netstat -ltn | grep ":554 "; pidof rkipc udhcpc'
```

Pass:
- camd reports `rtsp_connected:true` within 60 s;
- after 10 s, fps is 29–31;
- `netstat` shows one `:554` listener;
- `pidof` shows rkipc running. udhcpc is not needed for the USB link.

Fill in A10.

If rkipc fails to come back, stop and report BLOCKED with `/tmp/rkipc.log` from the board. Do not retry more than once.

- [ ] **Step 4: Commit**

```bash
git add ACCEPTANCE.md
git commit -m "test(camd): acceptance A9 reboot, A10 rkipc restart on the board"
```

---

### Task 6: Board acceptance, automated part 2 — A2, A3, A7, A8, A6, UI tool run

**Files:**
- Modify: `ACCEPTANCE.md` (rows A2, A3, A6, A7, A8 and the UI tool part)
- Possibly modify: `src/recorder.h` (`REC_QUEUE_MAX`; see Step 3)

**Interfaces:**
- Consumes: `tools/load_check.py` and `tools/cdp_ui_check.mjs` (Task 4); `make deploy`.
- Produces: the filled-in rows. Task 7 uses the session id from A2 (`<A2>`).

- [ ] **Step 1: A2 + A7 — record 12 min with 1 live viewer, sampling camd**

```bash
python3 tools/load_check.py --host 172.32.0.93 --viewers 1 --seconds 720 --record --sample ssh:root@172.32.0.93 | tee build/a2-a7.txt
curl -s -m5 http://172.32.0.93/api/sessions | python3 -m json.tool | head -40
```

Write down the session id from `recording gaps: ... session <id>`. It is `<A2>` below.

Pass:
- **A7:** `RSS max` ≤ 4096 kB and `CPU avg` ≤ 15 %. Report the CPU max too.
- **A2:** the session `<A2>` has 3 parts: `001` and `002` of about 300000 ms each, and `003` of about 120000 ms.

Then decode each part on the PC:

```bash
for n in 001 002 003; do
  curl -s -m120 -o build/a2-$n.mp4 http://172.32.0.93/files/<A2>/$n.mp4
  ffprobe -v error -count_frames -select_streams v -show_entries stream=nb_read_frames -of csv=p=0 build/a2-$n.mp4
  ffmpeg -v error -i build/a2-$n.mp4 -f null - && echo "$n decode clean"
done
```

Pass: each part prints a frame count (about 9000, 9000 and 3600) and `decode clean`.

- [ ] **Step 2: A3 — download all**

```bash
curl -s -m300 -o build/a3.mp4 -w "%{http_code} %{size_download} %{speed_download}\n" "http://172.32.0.93/files/<A2>.mp4?dl=1"
ffprobe -v error -count_frames -select_streams v -show_entries stream=nb_read_frames,duration -of csv=p=0 build/a3.mp4
ffmpeg -v error -i build/a3.mp4 -f null - && echo "decode clean"
```

Pass: HTTP 200, `nb_read_frames` from 21,570 to 21,630, and `decode clean`. Also report the download speed.

Delete the `build/a2-*.mp4` and `build/a3.mp4` files after recording the numbers.

- [ ] **Step 3: A8 + worst case — 3 viewers + recording + download of `<A2>`**

```bash
python3 tools/load_check.py --host 172.32.0.93 --viewers 3 --seconds 120 --record --download "/files/<A2>.mp4" --sample ssh:root@172.32.0.93 | tee build/a8.txt
```

Pass:
- **A8:** every viewer's `fps min` ≥ 28. Report the `max gap` too.
- **Worst-case budget:** `RSS max` ≤ 4096 kB, and no new gaps.

Ruling, decided in advance:
- **RSS above 4096 kB here:** lower `REC_QUEUE_MAX` in `src/recorder.h` from `(2u * 1024u * 1024u)` to `(3u * 512u * 1024u)` (1.5 MiB; it must stay above `REC_GOP_MAX`, 1 MiB). Then run the TSan loop, `make test` and `make deploy`, and repeat Step 3 once. Record both runs.
- **Viewer fps below 28 while RSS passes:** do not change code. Record FAIL with the numbers and the `max gap`, and report it.

Delete the session this step recorded, by its id from `build/a8.txt`:
`curl -s -X DELETE http://172.32.0.93/api/sessions/<id>`.

- [ ] **Step 4: A6 — card full through a low quota**

```bash
used=$(curl -s -m5 http://172.32.0.93/api/status | python3 -c 'import json,sys; print(json.load(sys.stdin)["used_bytes"] // 1048576)')
ssh root@172.32.0.93 "sed -i 's/^max_used_mb=.*/max_used_mb=$((used + 5))/' /userdata/camd.conf && killall camd"
sleep 6
curl -s -m5 http://172.32.0.93/api/sessions > build/a6-before.json
curl -s -m5 -X POST http://172.32.0.93/api/record/start | head -c 200; echo
for i in $(seq 120); do s=$(curl -s -m3 http://172.32.0.93/api/status); echo "$s" | grep -q '"stop_reason":"quota"' && break; sleep 5; done
echo "$s" | head -c 400; echo
google-chrome --headless=new --virtual-time-budget=6000 --dump-dom http://172.32.0.93/ 2>/dev/null | grep -o 'id="recSub"[^<]*'
curl -s -m5 http://172.32.0.93/api/sessions > build/a6-after.json
python3 -c 'import json; b={s["id"] for s in json.load(open("build/a6-before.json"))}; a={s["id"] for s in json.load(open("build/a6-after.json"))}; print("kept all:", b <= a, "new:", a - b)'
```

Pass:
- status shows `"recording":false` and `"stop_reason":"quota"`;
- the page shows `id="recSub">Stopped: recording space used up`;
- the last line prints `kept all: True`.

Then restore the config and delete only the new session, by id:

```bash
make deploy
curl -s -X DELETE http://172.32.0.93/api/sessions/<new id>
```

Keep `<A2>`, because Task 7 uses it.

- [ ] **Step 5: UI tool against the board**

```bash
google-chrome --headless=new --remote-debugging-port=9341 --user-data-dir="$PWD/build/chrome-ui" about:blank & GC=$!
node --experimental-websocket tools/cdp_ui_check.mjs 9341 http://172.32.0.93/ build/ui-board
kill $GC
```

Pass: `ALL PASS`. Mention the screenshot paths in the report.

- [ ] **Step 6: Fill in ACCEPTANCE.md and commit**

Fill the rows A2, A3, A6, A7 and A8, and the UI row's "cdp_ui_check" part, with numbers from the steps above. Use `PASS` or `FAIL` in the Result column.

```bash
git add ACCEPTANCE.md
# plus src/recorder.h only if Step 3's ruling changed REC_QUEUE_MAX
git commit -m "test(camd): acceptance A2 A3 A6 A7 A8 and UI checks on the board"
```

---

### Task 7: Acceptance with the user — A1, A4, A5, real-browser toggles

The controller does this with the user, not a subagent. It needs the user's phone, tablet, and hands on the power cable.

**Files:**
- Modify: `ACCEPTANCE.md` (rows A1, A4 and A5, and the "real browser" part of UI)

- [ ] **Step 1: Make the board reachable from phones and tablets** — the board is only on the PC's USB link. On the PC, run:

```bash
socat TCP-LISTEN:8080,fork,reuseaddr TCP:172.32.0.93:80
```

Then, on each device on the same WiFi as the PC, open `http://<PC WiFi IP>:8080/` (the IP is `ip -4 -br addr show wlo1`; on 2026-11-10 it was `10.195.107.15`). If it does not load, check the PC firewall (`sudo ufw status`). Opening port 8080 there is the user's decision.

- [ ] **Step 2: A1 — live view.** On Chrome on the PC, Chrome on Android, Safari on iPad and Safari on iPhone (iOS 17.1+), the user reads the live readouts.
  - Pass: about 30 fps, and `Delay` ≤ 1.0 s after 10 s of watching.
  - If a device shows "unsupported browser", record its OS version.

- [ ] **Step 3: A4 — seek.**
  - The user opens Play for session `<A2>` and for one part, on Chrome and on Safari.
  - They drag the timeline to about 2:00 in a part, and to about 7:00 in the session.
  - Pass: playback starts within 1 s of the target time on both browsers.

- [ ] **Step 4: Real-browser toggles.**
  - On at least the PC and one iOS device, the user:
    1. taps the theme button;
    2. reloads the page, and the theme must stay;
    3. taps it again, and the page must follow the system again;
    4. taps Grid on and off.
  - The user also confirms that the layout fits the screen with no sideways scrolling, in both portrait and landscape on the iPad.

- [ ] **Step 5: A5 — pull power while recording.**
  1. The user presses Record, waits until `REC` shows at least 0:40, and reads out the time shown.
  2. They pull the USB cable, wait 5 s, and plug it back in.
  3. After the board is back up (about 60 s), they open the page. The session must be listed, and its last part must play.

  Then on the PC:

```bash
curl -s -m5 http://172.32.0.93/api/sessions | python3 -m json.tool | head -30
ssh root@172.32.0.93 'grep camd /var/log/messages | tail -5'   # expect "indexed 1 part(s) closed by a power cut"
```

  Pass: the session's `duration_ms` ≥ (the time read out − 5 s) × 1000. Delete this session by its id afterwards.

- [ ] **Step 6: Fill in ACCEPTANCE.md and commit**

```bash
git add ACCEPTANCE.md
git commit -m "test(camd): acceptance A1 A4 A5 and real-browser UI checks with the user"
```

After this task, delete `<A2>` by id only if the user agrees. It is their footage of the room.
