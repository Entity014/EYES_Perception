// Copy to config.h and fill in. config.h is git-ignored (it holds WiFi passwords).
#pragma once

// The home network to join first. Leave STA_SSID empty to use only the camera's own network.
#define STA_SSID ""
#define STA_PASS ""

// The camera's own network (used when the home network is missing). WPA2, at least 8 characters.
#define AP_SSID "EYES-CAM"
#define AP_PASS "change-me-please"

// On the home network the camera is reachable as http://eyes-cam.local/
#define MDNS_NAME "eyes-cam"

// SPI slave pins (C3 GPIO numbers) and the TCP port served to phones.
#define PIN_SCK 4
#define PIN_MISO 5
#define PIN_MOSI 6
#define PIN_CS 7
#define HTTP_PORT 80

// WiFi transmit power (WIFI_POWER_19_5dBm ... WIFI_POWER_2dBm). Lower runs cooler and covers less distance.
#define WIFI_TX_POWER WIFI_POWER_11dBm
