# Luckfox Pico Mini A: known-good board config

These were pulled from the board on 2026-11-09 and are the baseline for camd (see
`docs/superpowers/specs/2026-11-09-luckfox-camd-design.md` §2, §8.4).

| File | Lives on board at | Notes |
|---|---|---|
| `userdata/rkipc.ini` | `/userdata/rkipc.ini` | Main stream H.264 1920x1080 30 fps, GOP 30, CBR 2048 kbps; `enable_venc_1 = 0` (a second stream halves main fps); `storage.*:enable = 0` (rkipc's recorder cannot be stopped, camd records instead); `[osd.1] enabled = 0` (no timestamp burnt into the video). |
| `oem/RkLunch.sh` | `/oem/usr/bin/RkLunch.sh` | One-line change vs `RkLunch.sh.orig`: copy the factory ini only if `/userdata/rkipc.ini` is missing, so the config above survives reboots. |
| `oem/RkLunch.sh.orig` | (backup was at `/userdata/RkLunch.sh.backup`) | Stock script from `Luckfox_Pico_Mini_MicroSD_250607`. |
| `oem/RkLunch-stop.sh` | `/oem/usr/bin/RkLunch-stop.sh` | Stock. Kills `udhcpc` along with rkipc, which is required (see below). |

## Editing rkipc.ini on the board

rkipc writes its in-memory config back to `/userdata/rkipc.ini` when it exits, so
edits made while it runs are lost. Safe order:

```sh
. /etc/profile
killall rkipc; killall udhcpc        # udhcpc inherits rkipc's sockets and keeps :554 bound
while pidof rkipc >/dev/null; do sleep 1; done
vi /userdata/rkipc.ini
cd / && setsid /oem/usr/bin/rkipc -a /oem/usr/share/iqfiles >/tmp/rkipc.log 2>&1 </dev/null &
```

`[user.0] password` is the stock default (`admin`, base64-encoded), not a secret.
