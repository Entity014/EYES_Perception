// ESP32-C3 end of the Luckfox WiFi link (spec 2026-12-04).
// The C3 is the SPI slave: it exchanges one 1024-byte frame with the Luckfox per transaction, accepts TCP
// connections from phones on HTTP_PORT and relays them to camd through the link (shared/relay).
// One task owns the link and the relay, so none of that code needs a lock.
#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <WiFi.h>
#include "esp_netif.h"

extern "C" {
#include "driver/gpio.h"
#include "driver/spi_slave.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "relay.h"
#include "wifipolicy.h"
}
#include "config.h"

#ifdef PINTEST
// Wiring test build (pio run -e pintest): drives GPIO4, 5, 6 and 7 high one at a time, for 1, 2, 3 and 4 s,
// and repeats. The Luckfox reads its four SPI pins as plain inputs (firmware/luckfox/config/pintest_read.sh) and
// the length of each pulse tells which wire goes where. Nothing else runs.
void setup() {
    const int pins[4] = { PIN_SCK, PIN_MISO, PIN_MOSI, PIN_CS };
    for (int i = 0; i < 4; i++) { pinMode(pins[i], OUTPUT); digitalWrite(pins[i], LOW); }
    for (;;) {
        for (int i = 0; i < 4; i++) {
            digitalWrite(pins[i], HIGH); delay(1000 * (i + 1));
            digitalWrite(pins[i], LOW); delay(1000);
        }
    }
}
void loop() {}
#else

// WiFi transmit power. The default (about 20 dBm) is what heats the C3 most; 11 dBm still covers a room.
// 1 = open the camera's own network when the home network cannot be joined; 0 = never, keep trying the home network.
#ifndef ALLOW_OWN_NETWORK
#define ALLOW_OWN_NETWORK 1
#endif

#ifndef WIFI_TX_POWER
#define WIFI_TX_POWER WIFI_POWER_11dBm
#endif

static_assert(sizeof(AP_PASS) >= 9, "AP_PASS must be at least 8 characters (WPA2)");

static relay_t relay;                                  // about 60 kB, static
WORD_ALIGNED_ATTR static uint8_t tx_buf[2][SL_FRAME];  // DMA buffers: word aligned, internal RAM
WORD_ALIGNED_ATTR static uint8_t rx_buf[2][SL_FRAME];
static spi_slave_transaction_t trans[2];
static volatile int link_up;
static WebServer diag(8080);                          // plain-text status for debugging over WiFi: http://192.168.4.1:8080/
static volatile uint8_t last_rx_head[12];             // first bytes of the last frame received, to diagnose wiring and alignment
static volatile uint32_t spi_done;                     // completed SPI transactions: 0 means CS/CLK never reach the C3

// Sample the four SPI pins 1000 times each: shows which of the master's lines really arrive at this board.
static void sample_pins(int *sck, int *miso, int *mosi, int *cs) {
    int a = 0, b = 0, c = 0, d = 0;
    for (int i = 0; i < 1000; i++) {
        a += gpio_get_level((gpio_num_t)PIN_SCK);
        b += gpio_get_level((gpio_num_t)PIN_MISO);
        c += gpio_get_level((gpio_num_t)PIN_MOSI);
        d += gpio_get_level((gpio_num_t)PIN_CS);
        esp_rom_delay_us(2);
    }
    *sck = a; *miso = b; *mosi = c; *cs = d;
}

static void queue_trans(int i) {
    sl_prepare(&relay.link, tx_buf[i]);
    memset(&trans[i], 0, sizeof trans[i]);
    trans[i].length = SL_FRAME * 8;
    trans[i].tx_buffer = tx_buf[i];
    trans[i].rx_buffer = rx_buf[i];
    spi_slave_queue_trans(SPI2_HOST, &trans[i], portMAX_DELAY);
}

// Two transactions are always queued, so the master finds a buffer ready even while one is being processed.
static void link_task(void *) {
    spi_bus_config_t bus = {};
    bus.mosi_io_num = PIN_MOSI;
    bus.miso_io_num = PIN_MISO;
    bus.sclk_io_num = PIN_SCK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = SL_FRAME;
    spi_slave_interface_config_t slv = {};
    slv.mode = 0;
    slv.spics_io_num = PIN_CS;
    slv.queue_size = 2;
    esp_err_t e = spi_slave_initialize(SPI2_HOST, &bus, &slv, SPI_DMA_CH_AUTO);
    if (e != ESP_OK) {
        Serial.printf("link: spi_slave_initialize failed: %d\n", (int)e);
        vTaskDelete(nullptr);
    }
    gpio_set_pull_mode((gpio_num_t)PIN_CS, GPIO_PULLUP_ONLY);   // idle high if the master is not wired or off
    queue_trans(0);
    queue_trans(1);
    uint32_t last_tick = millis();
    for (;;) {
        spi_slave_transaction_t *done = nullptr;
        esp_err_t r = spi_slave_get_trans_result(SPI2_HOST, &done, pdMS_TO_TICKS(100));
        uint32_t now = millis();
        if (r == ESP_OK && done) {
            spi_done++;
            int i = done == &trans[0] ? 0 : 1;
            for (int k = 0; k < 12; k++) last_rx_head[k] = rx_buf[i][k];
            sl_receive(&relay.link, rx_buf[i], now);
            relay_service(&relay, now);
            queue_trans(i);
        } else {
            relay_service(&relay, now);                // no master clocking: still keep sockets served
        }
        if (now - last_tick >= 100) {
            sl_tick(&relay.link, now);
            last_tick = now;
        }
        link_up = sl_running(&relay.link);
    }
}

static const char *reset_name() {
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "crash (panic)";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "BROWNOUT (supply voltage too low)";
    default: return "other";
    }
}

static void diag_page() {
    char b[640];
    snprintf(b, sizeof b,
             "uptime %lu s\nlast reset: %s\nlink: %s\nspi transactions: %u\nframes ok: %u\nframes bad: %u\nframes resent: %u\n"
             "last frame, first bytes: %02x %02x %02x %02x %02x %02x %02x %02x\nopen connections: %d\nwifi stations: %d\nheap: %u\nchip: %.1f C\n",
             (unsigned long)(millis() / 1000), reset_name(), link_up ? "up" : "down", (unsigned)spi_done, (unsigned)relay.link.rx_ok,
             (unsigned)relay.link.rx_bad, (unsigned)relay.link.resends, last_rx_head[0], last_rx_head[1], last_rx_head[2], last_rx_head[3],
             last_rx_head[4], last_rx_head[5], last_rx_head[6], last_rx_head[7], relay_open_count(&relay), WiFi.softAPgetStationNum(),
             (unsigned)ESP.getFreeHeap(), temperatureRead());
    diag.send(200, "text/plain", b);
}

// ---- WiFi: the policy decides, this applies ----
static wp_t policy;
static volatile bool explain_scan;                   // set by the WiFi event, done in loop() (a scan blocks)

// One scan after the first "network not found": is our home network visible at all, and under what name?
static bool contains_nocase(String hay, String needle) {
    hay.toLowerCase(); needle.toLowerCase();
    hay.replace(" ", ""); needle.replace(" ", "");
    return needle.length() && (hay.indexOf(needle) >= 0 || needle.indexOf(hay) >= 0);
}
static void explain_missing_network() {
    int n = WiFi.scanNetworks(false, true);
    int hidden = 0, near = 0;
    for (int i = 0; i < n; i++) if (WiFi.SSID(i).length() == 0) hidden++;
    Serial.printf("scan: %d networks on 2.4 GHz, %d with a hidden name; the configured name is %u characters long\n", n, hidden, (unsigned)strlen(STA_SSID));
    for (int i = 0; i < n; i++) {
        String name = WiFi.SSID(i);
        if (name.length() && contains_nocase(name, STA_SSID)) {
            near++;
            Serial.printf("scan: similar name '%s', channel %d, signal %d dBm, %s the configured name\n", name.c_str(), WiFi.channel(i), WiFi.RSSI(i),
                          name.equals(STA_SSID) ? "EXACTLY" : "NOT exactly");
        }
    }
    if (!near) Serial.println("scan: no network with a name like the configured one is visible on 2.4 GHz (5 GHz only? hidden? too far? name typed differently?)");
    WiFi.scanDelete();
}
static DNSServer dns;                      // own-network mode: every name resolves to the camera
static bool dns_on;

// Make the access point's DHCP hand out the camera itself as the DNS server, so a phone resolves any name here.
static void offer_own_dns() {
    esp_netif_t *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (!ap) return;
    esp_netif_dns_info_t info = {};
    info.ip.type = ESP_IPADDR_TYPE_V4;
    info.ip.u_addr.ip4.addr = (uint32_t)WiFi.softAPIP();
    uint8_t offer = 1;
    esp_netif_dhcps_stop(ap);
    esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, &info);
    esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof offer);
    esp_netif_dhcps_start(ap);
}

static void start_names() {
    if (!dns_on) {
        offer_own_dns();
        dns.start(53, "*", WiFi.softAPIP());
        dns_on = true;
    }
    MDNS.end();
    MDNS.begin(MDNS_NAME);
}

static void apply(wp_action_t a) {
    switch (a) {
    case WP_NONE: return;
    case WP_STA_ONLY:
        Serial.println("wifi: joining the home network");
        if (dns_on) { dns.stop(); dns_on = false; }
        WiFi.softAPdisconnect(true);
        WiFi.mode(WIFI_STA);
        WiFi.setHostname(MDNS_NAME);
        WiFi.setTxPower(WIFI_TX_POWER);
        WiFi.begin(STA_SSID, STA_PASS);
        break;
    case WP_AP_ONLY:
        Serial.println("wifi: own network " AP_SSID);
        WiFi.disconnect(true);
        WiFi.mode(WIFI_AP);
        WiFi.softAP(AP_SSID, AP_PASS);
        WiFi.setTxPower(WIFI_TX_POWER);
        start_names();
        Serial.printf("wifi: open http://%s/ or http://%s.local/ (any name works on this network)\n", WiFi.softAPIP().toString().c_str(), MDNS_NAME);
        break;
    case WP_AP_AND_STA:
        Serial.println("wifi: trying the home network again, own network stays up");
        WiFi.mode(WIFI_AP_STA);
        WiFi.setTxPower(WIFI_TX_POWER);
        WiFi.begin(STA_SSID, STA_PASS);
        break;
    }
}

void setup() {
    Serial.begin(115200);
    delay(300);
    Serial.printf("eyes-cam c3: starting (last reset: %s)\n", reset_name());
    // Say why the home network was refused (wrong password, network not found, 5 GHz only ...), without printing its name.
    WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
        Serial.printf("wifi: home network not joined, reason %d (%s)\n", (int)info.wifi_sta_disconnected.reason,
                      WiFi.disconnectReasonName((wifi_err_reason_t)info.wifi_sta_disconnected.reason));
        static bool scanned;
        if (!scanned && info.wifi_sta_disconnected.reason == WIFI_REASON_NO_AP_FOUND) { scanned = true; explain_scan = true; }
    }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    wp_action_t first = wp_start(&policy, STA_SSID[0] != 0, ALLOW_OWN_NETWORK, millis());
    apply(first);
    if (relay_init(&relay, RELAY_SERVER, HTTP_PORT, (uint8_t)esp_random(), millis()) != 0) {
        Serial.println("relay: cannot listen, restarting");
        delay(1000);
        ESP.restart();
    }
    diag.on("/", diag_page);
    diag.begin();
    xTaskCreate(link_task, "link", 8192, nullptr, 10, nullptr);
}

void loop() {
    static uint32_t last_log;
    static int was_sta;
    uint32_t now = millis();
    if (dns_on) dns.processNextRequest();
    diag.handleClient();
    if (explain_scan) { explain_scan = false; explain_missing_network(); }
    static uint32_t last_policy;
    if (now - last_policy < 200) { delay(5); return; }              // DNS above runs every 5 ms, the rest every 200 ms
    last_policy = now;
    int sta = WiFi.status() == WL_CONNECTED;
    apply(wp_step(&policy, now, sta, WiFi.softAPgetStationNum()));
    if (sta && !was_sta) {
        MDNS.end();
        MDNS.begin(MDNS_NAME);
        Serial.printf("wifi: home network, open http://%s/ or http://%s.local/\n", WiFi.localIP().toString().c_str(), MDNS_NAME);
    }
    was_sta = sta;
    static uint32_t last_pins;
    if (!link_up && now - last_pins >= 1000) {
        int sck, miso, mosi, cs;
        sample_pins(&sck, &miso, &mosi, &cs);
        Serial.printf("pins high of 1000: SCK(%d) %d, MISO(%d) %d, MOSI(%d) %d, CS(%d) %d\n", PIN_SCK, sck, PIN_MISO, miso, PIN_MOSI, mosi, PIN_CS, cs);
        last_pins = now;
    }
    if (now - last_log >= (link_up ? 30000u : 5000u)) {
        Serial.printf("status: link %s, spi transactions %u, frames ok %u bad %u, %d connection(s), heap %u, chip %.1f C, rx %02x %02x %02x %02x %02x %02x %02x %02x\n", link_up ? "up" : "down",
                      (unsigned)spi_done, (unsigned)relay.link.rx_ok, (unsigned)relay.link.rx_bad, relay_open_count(&relay), (unsigned)ESP.getFreeHeap(),
                      temperatureRead(), last_rx_head[0], last_rx_head[1], last_rx_head[2], last_rx_head[3], last_rx_head[4], last_rx_head[5], last_rx_head[6], last_rx_head[7]);
        last_log = now;
    }
}
#endif  // PINTEST
