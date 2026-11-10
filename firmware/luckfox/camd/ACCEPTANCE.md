# camd acceptance (spec §8.5)

Board: Luckfox Pico Mini A, rkipc H.264 1080p30 GOP 30. camd commit: e5f24e35.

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
| A9 | Reboot | camd up idle, nothing records until Record | PASS | After `reboot`, both status polls (60 s and 120 s) show `"recording":false,"armed":false`; second: `"rtsp_connected":true,"fps":30.0`. Session list identical before/after (empty, `[]`). |
| A10 | Restart rkipc | camd reconnects, :554 not stuck | PASS | `timeout 90 make restart-rkipc` -> `rkipc running, pid 884`. `rtsp_connected:true` seen at first poll (about 2 s; fps 6.8 while ramping), fps 30.0 after 10 s. One `:554` LISTEN; `pidof rkipc` = 884. |
| UI | Theme + Grid toggles, layouts | cdp_ui_check ALL PASS + real browser | | |
