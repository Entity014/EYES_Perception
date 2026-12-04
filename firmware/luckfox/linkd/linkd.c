/* linkd: the Luckfox end of the ESP32-C3 WiFi link (spec 2026-12-04).
 * It is the SPI master: it clocks one 1024-byte frame to the C3 and reads one back, over and over, and
 * relays the TCP connections the C3 accepts to camd on 127.0.0.1.
 *
 * usage: linkd [-d /dev/spidev0.0] [-s 4000000] [-p 80] [--selftest SECONDS]
 * --selftest: send test data to the C3, which echoes it back unchanged; print errors and throughput. */
#include <errno.h>
#include <fcntl.h>
#include <linux/spi/spidev.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "relay.h"

static volatile sig_atomic_t stop_requested;
static void on_signal(int sig) { (void)sig; stop_requested = 1; }

static uint32_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000u + t.tv_nsec / 1000000u);
}

static int spi_open(const char *dev, uint32_t hz) {
    int fd = open(dev, O_RDWR);
    if (fd < 0) { fprintf(stderr, "linkd: cannot open %s: %s\n", dev, strerror(errno)); return -1; }
    uint8_t mode = SPI_MODE_0, bits = 8;
    if (ioctl(fd, SPI_IOC_WR_MODE, &mode) < 0 || ioctl(fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
        ioctl(fd, SPI_IOC_WR_MAX_SPEED_HZ, &hz) < 0) {
        fprintf(stderr, "linkd: cannot configure %s: %s\n", dev, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int spi_xfer(int fd, uint32_t hz, const uint8_t *tx, uint8_t *rx) {
    struct spi_ioc_transfer tr;
    memset(&tr, 0, sizeof tr);
    tr.tx_buf = (unsigned long)tx;
    tr.rx_buf = (unsigned long)rx;
    tr.len = SL_FRAME;
    tr.speed_hz = hz;
    tr.bits_per_word = 8;
    return ioctl(fd, SPI_IOC_MESSAGE(1), &tr) == SL_FRAME ? 0 : -1;
}

/* ---- self test ---- */
static uint32_t st_sent, st_got, st_bad;
static uint8_t st_byte(uint32_t i) { return (uint8_t)(i * 29u + (i >> 10) * 3u + 5u); }
static void on_echo(void *ctx, const uint8_t *d, size_t n) {
    (void)ctx;
    for (size_t j = 0; j < n; j++)
        if (d[j] != st_byte(st_got + (uint32_t)j)) { st_bad++; break; }
    st_got += (uint32_t)n;
}
static void selftest_feed(relay_t *r) {
    while (sl_space(&r->link) > 2) {
        uint8_t b[1000];
        for (int j = 0; j < 1000; j++) b[j] = st_byte(st_sent + (uint32_t)j);
        if (sl_send(&r->link, SL_DATA, RELAY_ECHO_CH, b, sizeof b) != 0) break;
        st_sent += sizeof b;
    }
}

int main(int argc, char **argv) {
    const char *dev = "/dev/spidev0.0";
    uint32_t hz = 4000000;
    int port = 80, selftest_s = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-d") && i + 1 < argc) dev = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) hz = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-p") && i + 1 < argc) port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--selftest") && i + 1 < argc) selftest_s = atoi(argv[++i]);
        else { fprintf(stderr, "usage: linkd [-d /dev/spidev0.0] [-s 4000000] [-p 80] [--selftest SECONDS]\n"); return 2; }
    }
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int fd = spi_open(dev, hz);
    if (fd < 0) return 1;
    static relay_t r;
    uint32_t t0 = now_ms();
    if (relay_init(&r, RELAY_CLIENT, (uint16_t)port, (uint8_t)(t0 ^ (uint32_t)getpid()), t0) != 0) return 1;
    r.on_echo = on_echo;
    fprintf(stderr, "linkd: %s at %u Hz, camd on 127.0.0.1:%d%s\n", dev, (unsigned)hz, port, selftest_s ? ", self test" : "");

    uint32_t last_tick = t0, last_log = t0, xfers = 0, xfer_errors = 0, resets_seen = 0;
    uint8_t first_rx[16] = { 0 };
    int have_first = 0;
    int was_running = 0;
    uint32_t test_start = 0;
    while (!stop_requested) {
        uint8_t tx[SL_FRAME], rx[SL_FRAME];
        uint32_t now = now_ms();
        if (selftest_s && !test_start && (uint32_t)(now - t0) > 10000) {
            printf("selftest: the link did not come up in 10 s. %u frames valid, %u invalid out of %u. First bytes read from the C3: ",
                   (unsigned)r.link.rx_ok, (unsigned)r.link.rx_bad, (unsigned)xfers);
            for (int i = 0; i < 16; i++) printf("%02x ", first_rx[i]);
            printf("\n(all 00 = MISO not connected or low; all ff = C3 not answering; a5 ... = frames arrive but fail the CRC)\n");
            relay_close(&r);
            close(fd);
            return 1;
        }
        if (selftest_s && sl_running(&r.link)) {
            if (!test_start) test_start = now;
            if (now - test_start >= (uint32_t)selftest_s * 1000u) break;
            selftest_feed(&r);
        }
        sl_prepare(&r.link, tx);
        if (spi_xfer(fd, hz, tx, rx) != 0) {
            if (!(xfer_errors++ % 100)) fprintf(stderr, "linkd: SPI transfer failed: %s\n", strerror(errno));
            usleep(100000);
            continue;
        }
        xfers++;
        if (!have_first) { memcpy(first_rx, rx, sizeof first_rx); have_first = 1; }
        sl_receive(&r.link, rx, now_ms());
        relay_service(&r, now_ms());
        now = now_ms();
        if (now - last_tick >= 100) { sl_tick(&r.link, now); last_tick = now; }
        int running = sl_running(&r.link);
        if (running != was_running) {
            fprintf(stderr, "linkd: link %s\n", running ? "up" : "down");
            if (!running) resets_seen++;
            was_running = running;
        }
        if (now - last_log >= (running ? 60000u : 10000u)) { fprintf(stderr, "linkd: %u transfers, frames ok %u bad %u, link %s, %d channels open\n", (unsigned)xfers, (unsigned)r.link.rx_ok, (unsigned)r.link.rx_bad, running ? "up" : "down", relay_open_count(&r)); last_log = now; }
        if (!sl_busy(&r.link)) usleep(2000);
    }
    if (selftest_s) {
        uint32_t ms = now_ms() - test_start;
        printf("selftest: %u ms, sent %u bytes, echoed %u bytes, mismatches %u, link restarts %u, %u transfers (%.0f/s), %.1f kB/s each way\n",
               (unsigned)ms, (unsigned)st_sent, (unsigned)st_got, (unsigned)st_bad, (unsigned)resets_seen, (unsigned)xfers,
               ms ? xfers * 1000.0 / ms : 0.0, ms ? st_got / 1.024 / ms : 0.0);
        printf("selftest: frames from the C3: %u valid, %u invalid; frames sent again after a stall: %u\n",
               (unsigned)r.link.rx_ok, (unsigned)r.link.rx_bad, (unsigned)r.link.resends);
        relay_close(&r);
        close(fd);
        return st_bad == 0 && st_got > 0 ? 0 : 1;
    }
    relay_close(&r);
    close(fd);
    return 0;
}
