# Luckfox Pico Mini A — camd: live view, session recording and downloads over the web

**Date:** 2026-11-09
**Status:** Approved design, pre-implementation
**Target board:** Luckfox Pico Mini A (Rockchip RV1103, SC3336 sensor, Buildroot image `Luckfox_Pico_Mini_MicroSD_250607`)
**Replaces:** the XIAO ESP32-S3 Sense camera node (VGA, ~15–25 fps). Same EYES project, higher resolution and frame rate.

## 1. Goal

A camera in a sealed enclosure that someone operates from a browser on a phone, iPad or computer:

1. **Live view** of the 1080p30 camera in the browser, about 1 s or less behind real time.
2. **Recording** to the microSD card inside the camera. It starts and stops only from a button on the web page and never starts by itself.
3. **Recordings grouped by session.** Each press of Record makes one session. A session is a folder of 5-minute parts.
4. **Getting footage out over the network.** You can play, download or delete a session or a single part from the web page. The card is hard to remove once the enclosure is closed, so the network is the only practical way out.

**Network, now:** USB RNDIS (`usb0`, `172.32.0.93`). **Network, later:** an ESP32-C3 running ESP-Hosted-NG over SPI will appear as `wlan0`. camd listens on every interface, so the C3 needs no change to camd. The C3 work is out of scope here (§10).

## 2. Verified platform facts

These were measured on the board on 2026-11-09. They are constraints on the design, not assumptions.

| Fact | Value / consequence |
|---|---|
| RAM visible to Linux | 33 MB total, about 12 MB available while rkipc runs. **camd budget: ≤ 4 MB RSS.** |
| Python 3.11 | Present, but `import http.server` alone uses 9.5 MB RSS and 2.5 s. **Not usable for a resident daemon.** |
| ffmpeg / curl / httpd | Not present. Busybox and wget are. |
| Main stream | `rkipc` encodes H.264 High at 1920×1080. Measured 29.65 fps and 0.56–0.73 Mbps (CBR, max_rate 2048). GOP 30. |
| Second encoder stream | Turning on `venc_1` drops the main stream to about 15 fps. **Only one stream can be used.** |
| rkipc built-in recording | Writes MP4 segments fine, but `rk_storage_record_stop` **does not stop**: the 60 s rotation thread reopens a file at the next boundary. No socket call can stop it. **Not used.** `storage.*:enable = 0`. |
| rkipc config writes | rkipc writes its in-memory config back to `/userdata/rkipc.ini` when it exits. To edit the file: stop rkipc, then edit, then start it. |
| Port 554 stuck after restart | rkipc spawns `udhcpc`, which inherits rkipc's sockets because they are not CLOEXEC. Always `killall udhcpc` together with rkipc. |
| Clock | No RTC and no NTP reachable, so the clock boots at 1970. |
| microSD | Reports 64 GB (CID name `asdfg`): **fake capacity**. Reads hang the card at 10 GiB. Partitions p1–p7 fill the first ~6.8 GB, with rootfs p7 at 6 GB (5.6 GB free) and `/userdata` p6 at 238 MB. The user keeps this card. See §7.2. |

## 3. Architecture

```
SC3336 → ISP → rkipc (H.264 1080p30, RTSP server :554, unchanged vendor binary)
                    │ RTSP over TCP, 127.0.0.1:554/live/0
                    ▼
┌──────────────────────────────── camd (single static C binary) ────────────────────────────────┐
│ main thread: poll() event loop                                                                │
│   rtsp_client → rtp_h264 → access units (NALs + 90 kHz pts + keyframe flag)                   │
│        │                                                                                      │
│        ├──► fmp4 (live, one fragment per frame) → live_hub → WebSocket /live → browsers       │
│        └──► recorder → fmp4 (file, one fragment per GOP) → bounded queue (2 MB) ──┐           │
│   http: static UI, /api/*, /files/* (sendfile + Range), WebSocket upgrade         │           │
│                                                                                   ▼           │
│ writer thread: write() + fdatasync every 5 s ────────────────────────────► SD: rec/<session>/ │
└───────────────────────────────────────────────────────────────────────────────────────────────┘
```

**Why this shape:**

- **rkipc only does capture, encode and RTSP.** We do not patch or rebuild the vendor binary.
- **camd does the recording itself.** rkipc's recorder cannot be stopped (§2). camd already needs the stream for live view, so recording reuses the same frames, with no second encoder and no transcoding.
- **One network thread, no locks on the hot path.** This avoids the class of lock/blocking bugs we hit on the XIAO (live view stalled behind a blocked writer).
- **SD writes run on their own thread.** SD latency spikes cannot stall live view.
- **The same fMP4 muxer serves both paths.** Browsers play fMP4 directly through MSE. A file that is cut off still plays up to its last complete fragment.

## 4. Modules

Every module is plain C11 with no dependencies outside libc. Every module except `main` builds and runs its unit tests on the host.

| Module | Responsibility | Interface (sketch) |
|---|---|---|
| `rtsp_client` | RTSP: OPTIONS / DESCRIBE / SETUP (TCP interleaved) / PLAY. Keepalive, plus reconnect with backoff (1 s → 5 s) if the stream drops. | non-blocking; `rtsp_on_readable()` pushes RTP payloads to a callback |
| `rtp_h264` | Builds access units from RTP: single NAL, FU-A, STAP-A. Tracks sequence-number loss; on loss, drops frames until the next IDR. Takes SPS/PPS from in-band NALs or from the SDP `sprop-parameter-sets`. | `rtp_h264_push(pkt)` → `au_cb(nals[], n, pts90k, is_key)` |
| `h264_sps` | Parses SPS for width, height, profile and level, and builds the `avc1.PPCCLL` codec string. | `sps_parse(buf,len,&info)` |
| `fmp4` | Writes the init segment (`ftyp` + `moov` with `avcC` and `mvex`) and media fragments (`moof` + `mdat`). Timescale is 90000. Caller supplies `baseMediaDecodeTime` and sequence numbers. | `fmp4_init(...)`, `fmp4_fragment(aus[], n, base_dts, seq)` |
| `recorder` | Recording state machine, session folders, 5-minute part rotation at a keyframe, free-space checks, the writer thread and its queue, gap counter. | `rec_start()`, `rec_stop()`, `rec_on_au(au)`, `rec_status()` |
| `live_hub` | Holds the current init segment. A new client gets JSON metadata, then the init segment, then fragments starting at the next keyframe. Frames for a slow client are dropped until its next keyframe. At most 3 clients. | `hub_on_au(au)`, `hub_add(ws)` |
| `http` | HTTP/1.1 parser and router, keep-alive, max 8 connections, `sendfile` with `Range` (single range), `Content-Disposition`, embedded static assets. | event-loop driven |
| `ws` | RFC 6455 handshake (its own SHA-1 and base64), binary and text frames, ping/pong, close. | `ws_send(conn, op, buf, len)` |
| `storage` | Scans `rec_dir` for sessions and parts, validates names, computes sizes and durations, builds the "download all" virtual concatenation map, deletes. | `store_list()`, `store_part_path()`, `store_concat_map()` |
| `config` | Parses `key=value` from `/userdata/camd.conf`, applying defaults. | `cfg_load(path,&cfg)` |
| `main` | Wires the modules together, runs the event loop, handles signals. Restarts are handled by inittab (§9.2). | — |

## 5. Data flow details

### 5.1 Live view

- The browser opens `WS /live` and receives `{"codec":"avc1.640028","width":1920,"height":1080}`, then the init segment, then one `moof+mdat` per frame starting at a keyframe.
- **Player:** uses `MediaSource`, or `ManagedMediaSource` on iOS 17.1+. A browser with neither shows "This browser can't show live video", while recording, playback and downloads keep working.
- **Staying live:**
  - The client trims its `SourceBuffer` to the last ~10 s.
  - If the delay behind the live edge goes above ~1 s, it jumps to the live edge.
  - The client reports this delay in the viewfinder.
- **Reconnect:** if the WebSocket closes, the client retries automatically every 2 s.

### 5.2 Recording

- **Start:** the button calls `POST /api/record/start`. The recorder arms, and recording begins at the next IDR (≤ 1 s, because the GOP is 30).
  - A session folder `rec/NNNNN_YYYYMMDD-HHMMSS/` is created and part `001.mp4` is opened.
  - `NNNNN` is a session counter, found at startup by scanning for the highest existing number.
  - The timestamp is UTC: the board has no time zone configured, and the page shows times in the viewer's local time. If the clock is unset (before 2024-01-01), the name becomes `NNNNN_notime`.
- **Rotation:** at the first IDR after `segment_sec` (default 300 s) the current part is closed and `002.mp4` opens.
  - **Every part in a session gets a byte-identical init segment.**
  - `tfdt` (`baseMediaDecodeTime`) and the `mfhd` sequence number **carry on across parts**.
  - This continuity is what makes §5.3 work.
  - If the SPS/PPS change during a session, the current session ends and a new one begins.
- **Stop:** `POST /api/record/stop` flushes the current fragment and closes the file at once.
- **Durability:** the writer thread calls `fdatasync` every 5 s. On power loss you lose at most about the last 5 s, and the file still plays up to its last complete fragment.
- **Never starts by itself:** camd boots idle. If camd crashes and respawns, recording stays stopped.
- **Queue overflow:** if the SD writer falls more than 2 MB behind (about 20 s of video), frames are dropped until the next IDR and `gaps` is incremented. This never blocks the event loop.
- **Low space:** the check runs before each fragment. Recording stops when `free < min_free_mb` (default 200) or `used_by_rec > max_used_mb` (§7.2). The UI shows the reason. **Nothing is deleted automatically.**

### 5.3 "Download all" / "Play" for a session

This uses virtual concatenation:

- Part 1 is served in full.
- Every later part is served from the end of its init segment onward.
- Because the init segments are identical and timestamps continue across parts, the result is one valid fMP4 that plays continuously.

Implementation:

- `storage` builds a list of `(fd, offset, length)` extents.
- `Content-Length` is the sum of the extents.
- A `Range` request is mapped onto those extents and each piece is sent with `sendfile`.
- **No new file is written to the card and no remuxing happens.** Resuming an interrupted download works.

A session that is still recording cannot be downloaded or played as a whole, but its finished parts can be.

### 5.4 Playback in the page

- The Play button opens a modal `<dialog>` that contains `<video controls src="/files/<session>.mp4">` (a session) or `src="/files/<session>/NNN.mp4"` (a single part).
- Live view keeps running behind the dialog.
- The bandwidth cost is the stream bitrate, about 0.7 Mbps per viewer.

**Seek spike result (2026-11-09):**

- Setup: a 300 s / 30 MB fMP4 from this writer (no `sidx`), served with Range at 1 MB/s.
- Chrome reported the full duration and seeked anywhere in 14–17 ms, using 11 Range requests in total. No index is needed for Chrome.
- Safari is unverified; Plan 3's acceptance check A4 covers it.
- If Safari fails, the fallback stays as designed: the writer appends each fragment's `(offset, size, dts)` to a sidecar `NNN.idx` file. The server then serves `init + generated sidx + fragments`, with Range mapped across the inserted box.

## 6. HTTP API

camd listens on `0.0.0.0:<http_port>` (default 80).

| Method + path | Behaviour |
|---|---|
| `GET /` | The embedded single-page UI. |
| `GET /api/status` | `{recording, session, part, rec_seconds, free_bytes, used_bytes, cap_bytes, stop_reason, clock_set, rtsp_connected, fps, bitrate_kbps, gaps, live_clients}` |
| `POST /api/record/start` / `stop` | Returns status. `start` returns 409 if the card is full or there is no stream. |
| `POST /api/time` `{"epoch_ms":…}` | Sets the clock with `settimeofday`. The page sends this on load. Ignored if the difference is under 2 s. |
| `GET /api/sessions` | `[{id, start, seconds, bytes, recording, parts:[{n, seconds, bytes, recording}]}]`, newest first. |
| `GET /files/<session>/<NNN>.mp4` | Downloads or plays one part. Supports `Range`. Uses `Content-Disposition: inline` by default and `attachment` with `?dl=1`. |
| `GET /files/<session>.mp4` | Virtual concatenation of the whole session (§5.3). Supports `Range` and the same `?dl=1`. |
| `DELETE /api/sessions/<session>` | Deletes the whole session. Returns 409 if it is recording. |
| `DELETE /api/sessions/<session>/<NNN>` | Deletes one part. Returns 409 while that session is being recorded (deleting rewrites the session's `index`, which the writer is appending to). If the session ends up empty, its folder is removed. |
| `WS /live` | §5.1 |

**Input validation:**

- Session ids must match `^[0-9]{5}_([0-9]{8}-[0-9]{6}|notime)$`.
- Part names must match `^[0-9]{3}$`.
- Nothing else ever reaches a path, so there is no traversal.
- Request header size is capped at 8 KB.

**No authentication.** Access is controlled by the network: USB today, and the C3's WPA2 passphrase later.

## 7. Storage

### 7.1 Layout

```
<rec_dir>/
  00042_20261109-153012/
    001.mp4   002.mp4   003.mp4      # 5-minute parts; the last one may be shorter
  00041_20261109-140210/
    001.mp4
```

### 7.2 Location: the rootfs, on a fake-capacity card

The card is fake. Past its real capacity it may hang (verified: a read at 10 GiB hung it and took userland down) or wrap onto the boot area. So:

- **No new partition, no access past p7.**
- Recordings go to `rec_dir=/rec` on the existing ext4 rootfs (p7). It is journaled, and it sits entirely below ~6.9 GB.
- **Verified 2026-11-09 with a write/verify test through ext4.** It wrote 18 × 256 MiB (4.5 GiB) with unique per-4-MiB headers so aliasing would be caught. The page cache was dropped before reading back.
- Result: 18/18 md5 match, no kernel I/O errors. Write ≈ 5.8 MB/s, read ≈ 19.7 MB/s. That is about 50× the recording rate.
- Guards against filling the OS filesystem:
  - `max_used_mb=4500`, which is about 15 h at about 5 MB/min.
  - `min_free_mb=200`.
  - Together they leave about 1 GB free for the OS.

**Amended 2026-11-10: the fake card died and was replaced by a genuine 64 GB card** (`f3probe`: usable size equals announced size). The same code runs unchanged; two things changed:

- The rootfs partition grows from 6 GB to fill the card (58 GiB on a 64 GB card). `firmware/luckfox/config/make-env.py` writes the new size into the U-Boot environment (`blkdevparts`), `flash-sd.sh` applies it, and the board grows the ext4 filesystem at boot (`/etc/init.d/S20linkmount` runs `resize2fs` on the root partition). Recordings still go to `/rec` on the rootfs; there is no extra partition.
- `deploy/camd.conf` sets `max_used_mb=50000` (about 48.8 GiB, roughly 270 h at 0.4 Mbps or 55 h at 2 Mbps). `min_free_mb=200` is unchanged, and the code defaults in §8.3 stay at the conservative `4500`.

The write/verify test above was done on the old card; the new card was verified with `f3probe` only.

## 8. Build, deploy, test

### 8.1 Spikes (done before feature work)

1. **Toolchain:** a static `arm-linux-gnueabihf-gcc` hello-world plus a socket test must run on the board (ARMv7 hard-float, `-static`).
2. **Seeking:** play a hand-made fMP4 (built with ffmpeg from a recorded clip, with no `sidx`) through `<video src>` served from a Range-capable server. Seek on Chrome desktop, Chrome Android and Safari iOS 17+. If it fails, the §5.4 fallback becomes part of scope. Done 2026-11-09 for Chrome (passes; see §5.4); Safari moves to acceptance check A4.

### 8.2 Build

`firmware/luckfox/camd/Makefile` provides these targets:

- `make` / `make test`: host build with `-Wall -Wextra -Werror` and ASan/UBSan, then runs the unit tests.
- `make arm`: `arm-linux-gnueabihf-gcc -static -O2 -march=armv7-a -mfpu=neon-vfpv4 -mfloat-abi=hard`. Only numeric IPs are used (no `getaddrinfo`/NSS).
- `web/index.html` is embedded into the binary at build time as a generated C array. The JetBrains Mono subset (Latin only, about 12 KB woff2) is inlined in the page. The font's licence is OFL, and `OFL.txt` is kept next to it in `web/`.

### 8.3 Config

`/userdata/camd.conf`, with these defaults:

```
rtsp_url=rtsp://127.0.0.1:554/live/0
http_port=80
rec_dir=/rec
segment_sec=300
min_free_mb=200
max_used_mb=4500
```

### 8.4 Deploy

- `make deploy` copies the binary and config to the board (`scp` to `luckfox`) and restarts camd.
- **Start on boot and restart on crash:** a `::respawn:` line in `/etc/inittab`. camd waits for the RTSP port before connecting.
- **rkipc baseline:** keep the known-good `rkipc.ini` (H.264, venc_1 off, storage off) and the modified `RkLunch.sh` in `firmware/luckfox/config/`. `make deploy-rkipc` pushes them, following the safe order (stop rkipc and udhcpc, edit, start).

### 8.5 Tests

1. **Unit tests on the host:**
   - `rtp_h264`, using RTP packets captured from the board as fixtures.
   - `h264_sps`.
   - `fmp4`: the output is checked with `ffprobe`/`ffmpeg -v error`, which must show the right frame count, durations and no decode errors.
   - Parts concatenated the §5.3 way must play as one continuous stream.
   - `Range` parsing and extent mapping.
   - Name validation.
   - The WebSocket handshake, using the RFC 6455 example key.
   - `config`.
2. **Host integration:** run camd on the PC with `rtsp_url=rtsp://172.32.0.93/live/0` against the real board. The full UI works without deploying.
3. **On-device acceptance:**

| # | Check | Pass |
|---|---|---|
| A1 | Live view in Chrome (PC, Android) and Safari (iPad/iPhone, iOS 17.1+) | Plays at about 30 fps, delay ≤ 1 s |
| A2 | Record 12 min | 1 session, 3 parts, each part plays on its own |
| A3 | Download all of A2 | One file, `ffprobe` shows 21,600 ± 30 frames and no decode errors |
| A4 | Seek in the player (part and session) | Lands within 1 s of the target on Chrome and Safari |
| A5 | Pull power during recording | After reboot, the last part plays up to ≤ 5 s before the cut |
| A6 | Card full (lower `max_used_mb` to force it) | Recording stops, the UI shows the reason, and no files are deleted |
| A7 | camd resources while recording and live | RSS ≤ 4 MB, CPU ≤ 15 % |
| A8 | Live view while a download is running | Live fps does not drop below 28 |
| A9 | Reboot | camd comes up idle, and nothing records until Record is pressed |
| A10 | Restart rkipc | camd reconnects by itself, and port 554 is not left stuck |

## 9. Web UI

The approved mockup is at `firmware/luckfox/camd/web/mockup.html`. The production `index.html` is that mockup with the "Mockup states" panel and the fake data removed, wired to §6.

| Aspect | Design |
|---|---|
| Visual concept | A camera monitor, not a dashboard. The one bold element is a **broadcast-style red tally frame** around the live view while recording, with `REC hh:mm:ss`. Everything else is quiet. |
| Type | JetBrains Mono for everything (subset, inlined). The UI is English only. |
| Colour | Cool aluminium greys with tally red. Light and dark themes follow the system. A two-state theme toggle in the header lets the user override it (§9.1). |
| Layout | Phone: one column. Tablet portrait (≥ 720 px): live view on top, then two columns. Landscape tablet and desktop (≥ 1024 px, 4:3 or wider, height ≥ 600 px): a full-viewport app with live view and status on the left and record/storage/recordings on the right; both columns end on the same line and the recordings list scrolls inside its panel with a thin themed scrollbar. The storage panel shows the meter and "X of Y used"; it says "No recording space left" only when the quota or card is full (no time-left estimate: the bitrate varies with the scene). |
| Recordings | One row per session showing start time, total length, size and part count. Actions: Play, Download all, Delete. A disclosure opens the list of parts, each with Play, Download and Delete icon buttons that have accessible labels. The session being recorded is open by default and shows a "Recording" badge. |
| Dialogs | Native `<dialog>` opened with `showModal()`, because invoker commands need Safari 26.2. The delete confirmation focuses Cancel. The player is a dialog too. |
| Extras | Rule-of-thirds grid toggle on the live view. Live delay readout. |
| Browser support | Chrome/Edge/Firefox (current), Safari/iOS 17.1+. Dark mode uses `prefers-color-scheme` and custom properties, not `light-dark()`, which needs Safari 17.5. |

### 9.1 Theme toggle

- The theme is stored in `localStorage['color-scheme']` and reflected in `<meta name="color-scheme">`, which CSS maps through `:has()`.
- The toggle switches to the opposite of the scheme currently rendered.
- If that matches the system scheme, the stored value is removed (the page follows the system again). Otherwise the value is stored.
- A tiny inline script in `<head>` prevents a flash of the wrong theme. Other tabs are kept in sync through the `storage` event.

## 10. Out of scope (this spec)

- **ESP32-C3 WiFi (ESP-Hosted-NG over SPI, kernel module built with the Luckfox SDK).** It is a separate spec once the hardware arrives. camd needs no change for it.
- **Re-partitioning or replacing the SD card.** Not needed (§7.2).
- **Authentication, HTTPS, multiple users.**
- **A low-resolution preview stream.** It is not possible without a second encoder stream (§2).
- **Audio.** The Mini A has no microphone.
- **Live view on iOS older than 17.1.** It would need an HLS fallback.
- **Automatic deletion of old recordings.**
