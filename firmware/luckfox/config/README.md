# Luckfox Pico Mini A: known-good board config

These were pulled from the board on 2026-11-09 and are the baseline for camd (see
`docs/superpowers/specs/2026-11-09-luckfox-camd-design.md` §2, §8.4).

| File | Lives on board at | Notes |
|---|---|---|
| `userdata/rkipc.ini` | `/userdata/rkipc.ini` | Main stream H.264 1920x1080 30 fps, GOP 30, CBR 2048 kbps; `enable_venc_1 = 0` (a second stream halves main fps; retested 2026-12-04 with a 640x360 H.264 sub stream at 15 and at 30 fps, and with `enable_ivs = 0`: the main stream still fell to about 15 fps, so a low-resolution live stream is not possible on this board); `enable_ivs = 0` (motion and occlusion detection are not used and cost CPU); `enable_jpeg = 0` (the unused JPEG channel is set to 2304x1296 and rejected every 1920x1080 frame, which flooded the kernel log with 3600 lines a minute and kept the CPU busy: sys time 27 % -> 0 % after switching it off); `storage.*:enable = 0` (rkipc's recorder cannot be stopped, camd records instead); `[osd.1] enabled = 0` (no timestamp burnt into the video). |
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

## camd on the board

`make deploy` (in `firmware/luckfox/camd/`) installs:

| Board path | From | Notes |
|---|---|---|
| `/usr/bin/camd` | `build/camd-arm` | static ARMv7 binary |
| `/usr/bin/camd-run` | `camd/deploy/camd-run` | wrapper (copied as `camd-run.new`, then renamed); logs to syslog with tag `camd` (`/var/log/messages`) |
| `/userdata/camd.conf` | `camd/deploy/camd.conf` | settings, spec §8.3 |
| `/etc/inittab` line `::respawn:/usr/bin/camd-run` | `camd/deploy/install.sh` | added once; backup at `/etc/inittab.before-camd` |

camd starts at boot after the rc scripts, retries RTSP until rkipc is up, and is restarted by init if it exits.

- **Restart camd:** `killall camd`.
- **Stop it for good:** remove the inittab line, then `kill -HUP 1; killall camd`.
- **Logs:** `grep camd /var/log/messages`.

`make deploy-rkipc` pushes `userdata/rkipc.ini` and `oem/RkLunch.sh` and restarts rkipc in the safe order. `make restart-rkipc` restarts rkipc only.

## Rebuilding a card from scratch

The SD card holds the whole system (the Pico Mini A has no onboard flash). To set up a new card:

1. Check that the card is genuine: `sudo f3probe --destructive --time-ops /dev/sdX`. A fake-capacity card failed on 2026-11-10 by losing all its data.
2. Write the stock image: `sudo sh flash-sd.sh /dev/sdX <path>/Luckfox_Pico_Mini_MicroSD_250607`. It refuses non-removable or non-USB disks, asks for `YES`, writes each partition image at the offset from the image's `sd_update.txt`, and reads everything back to verify it. It also grows the rootfs partition to fill the card (the stock table fixes it at 6 GB): `make-env.py` rewrites the size in the U-Boot env, and the board's `resize2fs` at boot grows the filesystem. For an already flashed card, `sudo sh flash-sd.sh --env-only /dev/sdX <path>` rewrites only that 32 KiB environment, so a deployed camd and its config survive.
   After the first boot, `make deploy` (step 4) sets `max_used_mb=50000` in `/userdata/camd.conf` to match the bigger partition.
3. Boot the board. Then fix the home directory (the image ships `/root` owned by uid 1005, so sshd ignores keys) and add your key, using the default password `luckfox`: `ssh root@172.32.0.93 'chown root:root /root && chmod 700 /root'`, then `ssh-copy-id root@172.32.0.93`.
4. Run `make deploy-rkipc` and then `make deploy` in `firmware/luckfox/camd/`.

## SPI for the C3 WiFi link

`enable-spi.sh` (run on the board: `ssh root@172.32.0.93 'sh -s' < enable-spi.sh`) turns on SPI0 on pins 6-9
through the image's `luckfox-config`; the setting lives in `/etc/luckfox.cfg` and is reapplied at every boot. After
flashing a new card, run it again. Wiring and the link itself: `firmware/c3/README.md`.
