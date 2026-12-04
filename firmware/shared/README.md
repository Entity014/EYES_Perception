# Shared link code (Luckfox <-> ESP32-C3 over SPI)

Plain C, no platform dependencies beyond BSD sockets. Used by `firmware/luckfox/linkd/` and the C3 firmware.
Design: `docs/superpowers/specs/2026-12-04-luckfox-c3-wifi-link-design.md`.

| Dir | What |
|---|---|
| `spilink/` | Reliable messages over fixed 1024-byte full-duplex frames: CRC, go-back-N, restart detection. Pure state machine, no I/O. |
| `relay/` | TCP connections over the link. `RELAY_SERVER` (C3) accepts, `RELAY_CLIENT` (linkd) connects to camd. Per-channel credit flow control. |
| `test/` | `make test` runs both suites under ASan/UBSan against a simulated bus that drops, corrupts and duplicates frames. |

The SPI master calls `sl_prepare` + `sl_receive` once per transaction; the slave does the same for each completed transaction.
Call `relay_service` after every transaction and `sl_tick` about every 100 ms.
