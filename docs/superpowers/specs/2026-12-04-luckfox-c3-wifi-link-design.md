# Luckfox Pico Mini A + ESP32-C3: WiFi link over SPI

**Date:** 2026-12-04
**Status:** approved; shared code, linkd and C3 firmware built and tested on the PC; hardware bring-up pending
**Builds on:** `2026-11-09-luckfox-camd-design.md` (camd, live view, recording, downloads). camd does not change.

## 1. Goal

The camera system is two boards and nothing else. The Luckfox does video, the web page and the files. The ESP32-C3 gives it WiFi. A phone, tablet or PC opens the camera page over WiFi, with no PC in between.

## 2. Decisions already made

- **Link:** SPI, wired by the user. The C3 is the SPI slave and the Luckfox is the master.
- **Wiring** (3.3 V logic, common GND):

| Luckfox Pico Mini pin | Function | C3 GPIO |
|---|---|---|
| 6 | `SPI0_CS0_M0` (GPIO1_C0) | 7 (CS) |
| 7 | `SPI0_CLK_M0` (GPIO1_C1) | 4 (SCK) |
| 8 | `SPI0_MOSI_M0` (GPIO1_C2) | 6 (MOSI) |
| 9 | `SPI0_MISO_M0` (GPIO1_C3) | 5 (MISO) |

- **Approach:** a TCP forwarder over SPI, not ESP-Hosted-NG. ESP-Hosted-NG needs a WiFi stack and a driver in the Luckfox kernel, and so needs the SDK and a new boot image. The forwarder needs only `spidev` and a userspace program.
- **WiFi behaviour:** join the home network first; if that fails, open the camera's own network.
- **No handshake wire** in version 1. The master polls. A handshake line can be added later without changing the protocol.

## 3. Architecture

```
phone ──WiFi── ESP32-C3 ──SPI── linkd ──TCP 127.0.0.1:80── camd
                 (slave)      (master)
```

| Part | Where | Job |
|---|---|---|
| `spilink` | `firmware/shared/spilink/` | The frame protocol as a pure state machine with no I/O. Both sides use the same C files. |
| C3 firmware | `firmware/c3/` (PlatformIO, Arduino framework, `esp32-c3-devkitm-1`) | WiFi, TCP listener on port 80, SPI slave. |
| `linkd` | `firmware/luckfox/linkd/` (C, static ARMv7, own binary) | SPI master over `/dev/spidev0.0`. Connects to camd locally for each channel. Started by inittab respawn like camd. |

`linkd` is a separate process so that SPI stalls cannot delay camd's live view loop.

## 4. Protocol

Each SPI transaction exchanges one 1024-byte frame in each direction at the same time (full duplex).

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | magic `0xA5` |
| 1 | 1 | type: 0 IDLE, 1 OPEN, 2 DATA, 3 CLOSE, 4 RESET, 5 WINDOW |
| 2 | 1 | channel (0–5) |
| 3 | 1 | seq of this frame (mod 256) |
| 4 | 1 | ack: seq of the last in-order frame received from the peer |
| 5 | 1 | flags: bit 0 `MORE` = "I have more frames queued" |
| 6 | 2 | payload length, little-endian, at most 1014 |
| 8 | 1014 | payload (unused bytes are zero) |
| 1022 | 2 | CRC-16/CCITT-FALSE over bytes 0–1021 |

- **Reliability:** go-back-N with a window of 4 frames. A receiver accepts only the next expected seq and drops frames with a bad CRC or wrong magic. A sender that sees the ack stand still for 3 transactions sends again from `ack+1`. IDLE, RESET and WINDOW frames do not use a sequence number (their seq field is ignored) and are not retransmitted; WINDOW is resent whenever the credit changes.
- **Why retransmission is needed:** without a handshake, the C3 may not have its next transaction ready when the master starts clocking. That frame is garbage and is dropped by the CRC check.
- **Channels:** the C3 accepts a TCP connection, picks a free channel and sends OPEN. `linkd` connects to `127.0.0.1:80` and relays bytes as DATA. Either side sends CLOSE when its socket closes or fails; both then close. Half-close is not supported.
- **Flow control:** only Luckfox to C3 needs it (downloads and live view go out through a small TCP send buffer on the C3). The C3 sends `WINDOW(channel, bytes)` when its send buffer has room. `linkd` sends DATA for a channel only while it has credit. The C3 to Luckfox direction (HTTP requests, WebSocket pings) is small and has no credit.
- **Restart:** each side sends RESET at boot and when the peer is silent for 3 s. RESET clears all channels and sequence numbers; open TCP connections on that side are closed.
- **Polling:** the master transacts back to back while it has frames to send or the last received frame had `MORE` set. Otherwise it sleeps 2 ms. Idle latency is at most 2 ms.
- **Limits:** 6 channels (camd accepts 8 connections and 3 live viewers). SPI mode 0. The clock defaults to 4 MHz (`-s` option of `linkd`; 4 MHz had no bad frames, 5 MHz one in 3000). Measured on 2026-12-04 with jumper wires and `linkd --selftest`: 1 MHz 106 kB/s, 2 MHz 182, 4 MHz 323, 5 MHz 377 kB/s each way with 1 bad frame in 3100, 6 MHz 384 kB/s but 2 % bad, 7 MHz 25 % bad, 8 MHz 44 % bad (153 kB/s after retransmission). So a 35 MB recording takes about 95 s to download. Each transaction costs about 0.9 ms of Linux overhead on top of the 1.6 ms on the wire at 5 MHz; fewer, larger transfers or shorter wires are the upgrade path.

## 5. C3 WiFi

- Settings live in `firmware/c3/config/config.h`, which is git-ignored. `config.example.h` is committed: home SSID and passphrase, the camera network's SSID and WPA2 passphrase (at least 8 characters), and `spi_hz`.
- Boot: try the home network for 10 s. On success: station mode, hostname `eyes-cam.local` (mDNS). On failure: start the camera's own network at `192.168.4.1`.
- If the home connection drops, start the camera's network. While no phone is connected to it, retry the home network for 10 s every 120 s.
- Both address ranges are private, so Chrome does not upgrade them to HTTPS (the problem seen on 2026-11-13 with `172.32.0.93`).
- Access control is the WPA2 passphrase, as in the camd spec.

## 6. Luckfox side bring-up (spike S1, needs the board)

Pins 6-9 default to PWM functions. The image ships `luckfox-config` (read from the rootfs image on 2026-12-04, not yet run on the board): at every boot `S99luckfoxconfigload` runs `luckfox-config load`, which reads `/etc/luckfox.cfg` and, for `SPI0_M0_STATUS=1`, applies a device-tree overlay that enables `spi@ff500000` and its `spidev@0` and switches the four pins from PWM to SPI. No kernel or boot image build is needed. `firmware/luckfox/config/enable-spi.sh` sets the keys and runs `luckfox-config load`.

- **Pass:** `/dev/spidev0.0` exists and `linkd --selftest` completes a 10 s run.
- **Fallback if the overlay does not work:** a bit-banged SPI master on the same pins from userspace GPIO, at roughly 100-200 kB/s. That would change the throughput numbers only, not the protocol.

## 7. Testing

- **PC, no hardware:** `spilink` unit tests with two endpoints joined by a simulated bus that drops, corrupts and duplicates frames. Pass: 10 MB of random data across 4 channels arrives intact in both directions at 10 % loss and 5 % corruption, with no deadlock after RESET.
- **PC, forwarder logic:** `linkd` against a fake C3 over a pty pair or socketpair, with a real camd on loopback. Pass: the camd page, a WebSocket live stream and a Range download all work through the fake link.
- **C3 build:** `pio run -e c3` builds with no warnings. The shared `spilink` tests also run natively.
- **On hardware:** a `linkd --selftest` mode sends a known pattern for 10 s and the C3 echoes it. Pass: zero uncorrected errors and a reported throughput.
- **End to end (acceptance):**

| # | Check | Pass |
|---|---|---|
| W1 | Open the camera page from a phone, on the home network and on the camera's own network | page loads, live view at about 30 fps |
| W2 | Two live viewers and a 35 MB download at the same time | live fps stays at 28 or more |
| W3 | Reset the C3 while a viewer is open | the page recovers by itself within 10 s |
| W4 | Stop `linkd` and start it again | same as W3, camd keeps recording |
| W5 | camd CPU and RSS with `linkd` running | RSS at most 4 MB for camd, `linkd` at most 1 MB |

## 8. Out of scope

- HTTPS, user accounts, any protocol other than HTTP and WebSocket on port 80.
- A handshake wire, SPI above 8 MHz, or an Ethernet-frame bridge (a real network interface on the Luckfox).
- Reaching the Luckfox's own services (SSH and so on) over WiFi. SSH stays on USB.
- OTA update of the C3 firmware (flash over USB with PlatformIO).
- Powering the C3 from the Luckfox. Assumed: the C3 is powered separately (USB) and the grounds are joined.
