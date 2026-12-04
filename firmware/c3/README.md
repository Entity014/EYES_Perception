# ESP32-C3: WiFi for the Luckfox camera

The C3 is the SPI slave of the Luckfox Pico Mini A. It joins the home WiFi (or opens its own network), accepts TCP
connections on port 80 and relays them through the link to camd. Design:
`docs/superpowers/specs/2026-12-04-luckfox-c3-wifi-link-design.md`.

## Wiring (3.3 V, common GND, C3 powered separately)

| Luckfox Pico Mini pin | Function | C3 GPIO | XIAO ESP32-C3 pin |
|---|---|---|---|
| 6 | `SPI0_CS0_M0` | 7 | D5 |
| 7 | `SPI0_CLK_M0` | 4 | D2 |
| 8 | `SPI0_MOSI_M0` | 6 | D4 |
| 9 | `SPI0_MISO_M0` | 5 | D3 |

Keep the wires short (under 10 cm). The master clock defaults to 8 MHz; the C3 routes these pins through the GPIO
matrix, which limits the slave to roughly 20 MHz at most.

## Build and flash

```bash
cd firmware/c3
cp config/config.example.h config/config.h      # then edit: home WiFi, own network name and password
pio run -e xiao-c3 -t upload                     # XIAO ESP32-C3; use -e c3 for a generic ESP32-C3 dev board
pio device monitor
```

Hold BOOT while plugging in USB if the upload cannot find the board. The monitor shows the WiFi state and the
address to open, and every 30 s the link state, open connections and free heap.

## Behaviour

- Home network first (10 s). If it is missing or not set, the camera's own network `AP_SSID` at `http://192.168.4.1/`.
- If the home network drops for 5 s, the own network opens. While nobody is connected to it, the home network is
  tried again every 120 s.
- `make -C firmware/shared test` covers the link protocol, the relay and the WiFi policy on the PC.
