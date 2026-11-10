# camd acceptance (spec §8.5)

Board: Luckfox Pico Mini A, rkipc H.264 1080p30 GOP 30. camd commit: e5f24e35.

| # | Check | Pass rule | Result | Evidence |
|---|---|---|---|---|
| A1 | Live view Chrome PC/Android, Safari iPad/iPhone | ~30 fps, delay ≤ 1 s | PASS on PC Chrome (measured); mobile works per user report (not measured) | 2026-11-10, user's Chrome on the PC at http://172.32.0.93: 1920×1080, 30 fps, 0.4 Mbps, Delay 0.7 s (screenshot). The Delay readout is the browser buffer ahead of the playhead; it climbs between 0.15 s and 1.0 s, then snaps back to the live edge. The user chose not to change this. Mobile: the user reported on 2026-11-10 that it works ("mobile เทสแล้วใช้ได้"); device models and fps/delay readings were not recorded. The iPhone ManagedMediaSource path, Safari fps and delay, and Android fps and delay were not measured. |
| A2 | Record 12 min | 1 session, 3 parts, each plays | PASS | Session `00001_notime`, 720 s, 35.3 MB, not recording afterwards. Parts 001/002/003 = 300999/300000/119399 ms; 9030/9000/3582 frames; each decodes clean. Gaps 0 -> 0. |
| A3 | Download all of A2 | 21,600 ± 30 frames, no decode errors | PASS | HTTP 200, 35,332,725 bytes at 14.9 MB/s, 21,612 frames (duration 720.4 s), decode clean. |
| A4 | Seek in player, Chrome + Safari | within 1 s of target | Not run | User closed the plan. Chrome seeking was verified by the 2026-11-09 spike (14–17 ms) and the headless e2e; Safari is still unverified. |
| A5 | Pull power while recording | last part plays to ≤ 5 s before the cut | Not run | User closed the plan. Crash-cut handling is covered by unit tests (torn parts are skipped or trimmed, and the index is repaired at startup). |
| A6 | Card full (low max_used_mb) | stops, UI shows reason, no files deleted | PASS | max_used_mb = used+5 (33+5 = 38 MiB, about 39.85 MB); max_used_mb restored to 4500 afterwards. Status `recording:false`, `stop_reason:"quota"` (used 39.8 MB of cap 39.85 MB) about 80 s after start. Page: `id="recSub">Stopped: recording space used up`. Sessions: `kept all: True`. Page checked through an ssh tunnel (127.0.0.1:18080), as headless Chrome on this PC returns ERR_BLOCKED_BY_CLIENT for 172.32.0.93. |
| A7 | camd while recording + live | RSS ≤ 4 MB, CPU ≤ 15 % | PASS | 12 min, 1 viewer + recording: RSS max 1192 kB, CPU avg 3.8 % max 6.9 % (704 samples), viewer fps min 29, max gap 83 ms. |
| A8 | Live while downloading | live fps ≥ 28 | PASS | 2 load_check viewers + 1 other live client already on the board (3 slots total) + recording + download of A2 for 120 s: both viewers fps min 29, max gap 74/71 ms; RSS max 1084 kB; gaps 0 -> 0; download 1755 MB at 14.6 MB/s (49 full rounds of the 35 MB file). CPU avg 19.5 % max 23.7 % during the download (load_check prints RESULT FAIL for CPU > 15 %; the CPU budget is open under this load, see Known limits). First run with 3 load_check viewers: third got 503 (slots full, live_clients was already 1 before the run); run 2 used 2 viewers. |
| A9 | Reboot | camd up idle, nothing records until Record | PASS | After `reboot`, both status polls (60 s and 120 s) show `"recording":false,"armed":false`; second: `"rtsp_connected":true,"fps":30.0`. Session list identical before/after (empty, `[]`). |
| A10 | Restart rkipc | camd reconnects, :554 not stuck | PASS | `timeout 90 make restart-rkipc` -> `rkipc running, pid 884`. `rtsp_connected:true` seen at first poll (about 2 s; fps 6.8 while ramping), fps 30.0 after 10 s. One `:554` LISTEN; `pidof rkipc` = 884. |
| UI | Theme + Grid toggles, layouts | cdp_ui_check ALL PASS + real browser | cdp_ui_check ALL PASS; real-browser toggles not run | cdp_ui_check ALL PASS against the board (via ssh tunnel), screenshots `build/ui-board-{phone,tablet,desktop}.png`. |

## Known limits

- camd CPU goes above the 15 % budget under worst load: 19.5 % average and 23.7 % peak, with 3 live clients, recording, and a 14.6 MB/s download (A8 run).
- 3 viewers plus recording without a download was not measured.
- In A8 the third live client's fps was not measured (it was the user's own browser on the PC).

Summary: Plan 3 acceptance is partial. A1 is measured on PC Chrome only. A4, A5 and the real-browser toggles were not run. Safari/iOS seeking and the power-cut path are unverified on hardware.
