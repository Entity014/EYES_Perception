# ESP32-C3: WiFi for the Luckfox camera

The C3 is the SPI slave of the Luckfox Pico Mini A. It joins the home WiFi (or opens its own network), accepts TCP
connections on port 80 and relays them through the link to camd. Design:
`docs/superpowers/specs/2026-12-04-luckfox-c3-wifi-link-design.md`.

## Wiring (3.3 V, common GND, C3 powered separately)

| Luckfox Pico Mini pin | Function | C3 GPIO | Super Mini label | XIAO C3 pin |
|---|---|---|---|---|
| 6 | `SPI0_CS0_M0` | 7 | SS | D5 |
| 7 | `SPI0_CLK_M0` | 4 | SCK | D2 |
| 8 | `SPI0_MOSI_M0` | 6 | MOSI | D4 |
| 9 | `SPI0_MISO_M0` | 5 | MISO | D3 |

Also join GND of the two boards. Do not connect 5V or 3V3 between them: the C3 gets power from its own USB cable.

Keep the wires short (under 10 cm). The master clock defaults to 4 MHz (0 bad frames in the test, 323 kB/s each way), measured on 2026-12-04 with jumper wires:
at 5 MHz 1 frame in 3100 is lost, at 6 MHz 2 %, at 7 MHz 25 % and at 8 MHz 44 % (the C3 routes these pins through the
GPIO matrix, whose output delay is the likely limit). Shorter wires or IO_MUX pins might allow more.

## Build and flash

```bash
cd firmware/c3
cp config/config.example.h config/config.h      # then edit: home WiFi, own network name and password
pio run -t upload                                # ESP32-C3 Super Mini (default env). XIAO C3: -e xiao-c3; dev board with a USB-UART chip: -e c3
pio device monitor
```

Hold BOOT while plugging in USB if the upload cannot find the board. The monitor shows the WiFi state and the
address to open, and every 30 s the link state, open connections and free heap.

## Behaviour

- Home network first (10 s). If it is missing or not set, the camera's own network `AP_SSID` at `http://192.168.4.1/`.
- If the home network drops for 5 s, the own network opens. While nobody is connected to it, the home network is
  tried again every 120 s.
- `make -C firmware/shared test` covers the link protocol, the relay and the WiFi policy on the PC.
