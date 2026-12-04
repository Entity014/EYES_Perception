#include "spilink.h"

#include <string.h>

#define MAGIC 0xA5
#define FL_MORE 0x10
#define FL_RSACK 0x20

/* CRC-16/CCITT-FALSE, one table lookup per byte (the bit by bit loop cost most of the C3's spare CPU). */
static const uint16_t crc_table[256] = {
    0x0000, 0x1021, 0x2042, 0x3063, 0x4084, 0x50A5, 0x60C6, 0x70E7,
    0x8108, 0x9129, 0xA14A, 0xB16B, 0xC18C, 0xD1AD, 0xE1CE, 0xF1EF,
    0x1231, 0x0210, 0x3273, 0x2252, 0x52B5, 0x4294, 0x72F7, 0x62D6,
    0x9339, 0x8318, 0xB37B, 0xA35A, 0xD3BD, 0xC39C, 0xF3FF, 0xE3DE,
    0x2462, 0x3443, 0x0420, 0x1401, 0x64E6, 0x74C7, 0x44A4, 0x5485,
    0xA56A, 0xB54B, 0x8528, 0x9509, 0xE5EE, 0xF5CF, 0xC5AC, 0xD58D,
    0x3653, 0x2672, 0x1611, 0x0630, 0x76D7, 0x66F6, 0x5695, 0x46B4,
    0xB75B, 0xA77A, 0x9719, 0x8738, 0xF7DF, 0xE7FE, 0xD79D, 0xC7BC,
    0x48C4, 0x58E5, 0x6886, 0x78A7, 0x0840, 0x1861, 0x2802, 0x3823,
    0xC9CC, 0xD9ED, 0xE98E, 0xF9AF, 0x8948, 0x9969, 0xA90A, 0xB92B,
    0x5AF5, 0x4AD4, 0x7AB7, 0x6A96, 0x1A71, 0x0A50, 0x3A33, 0x2A12,
    0xDBFD, 0xCBDC, 0xFBBF, 0xEB9E, 0x9B79, 0x8B58, 0xBB3B, 0xAB1A,
    0x6CA6, 0x7C87, 0x4CE4, 0x5CC5, 0x2C22, 0x3C03, 0x0C60, 0x1C41,
    0xEDAE, 0xFD8F, 0xCDEC, 0xDDCD, 0xAD2A, 0xBD0B, 0x8D68, 0x9D49,
    0x7E97, 0x6EB6, 0x5ED5, 0x4EF4, 0x3E13, 0x2E32, 0x1E51, 0x0E70,
    0xFF9F, 0xEFBE, 0xDFDD, 0xCFFC, 0xBF1B, 0xAF3A, 0x9F59, 0x8F78,
    0x9188, 0x81A9, 0xB1CA, 0xA1EB, 0xD10C, 0xC12D, 0xF14E, 0xE16F,
    0x1080, 0x00A1, 0x30C2, 0x20E3, 0x5004, 0x4025, 0x7046, 0x6067,
    0x83B9, 0x9398, 0xA3FB, 0xB3DA, 0xC33D, 0xD31C, 0xE37F, 0xF35E,
    0x02B1, 0x1290, 0x22F3, 0x32D2, 0x4235, 0x5214, 0x6277, 0x7256,
    0xB5EA, 0xA5CB, 0x95A8, 0x8589, 0xF56E, 0xE54F, 0xD52C, 0xC50D,
    0x34E2, 0x24C3, 0x14A0, 0x0481, 0x7466, 0x6447, 0x5424, 0x4405,
    0xA7DB, 0xB7FA, 0x8799, 0x97B8, 0xE75F, 0xF77E, 0xC71D, 0xD73C,
    0x26D3, 0x36F2, 0x0691, 0x16B0, 0x6657, 0x7676, 0x4615, 0x5634,
    0xD94C, 0xC96D, 0xF90E, 0xE92F, 0x99C8, 0x89E9, 0xB98A, 0xA9AB,
    0x5844, 0x4865, 0x7806, 0x6827, 0x18C0, 0x08E1, 0x3882, 0x28A3,
    0xCB7D, 0xDB5C, 0xEB3F, 0xFB1E, 0x8BF9, 0x9BD8, 0xABBB, 0xBB9A,
    0x4A75, 0x5A54, 0x6A37, 0x7A16, 0x0AF1, 0x1AD0, 0x2AB3, 0x3A92,
    0xFD2E, 0xED0F, 0xDD6C, 0xCD4D, 0xBDAA, 0xAD8B, 0x9DE8, 0x8DC9,
    0x7C26, 0x6C07, 0x5C64, 0x4C45, 0x3CA2, 0x2C83, 0x1CE0, 0x0CC1,
    0xEF1F, 0xFF3E, 0xCF5D, 0xDF7C, 0xAF9B, 0xBFBA, 0x8FD9, 0x9FF8,
    0x6E17, 0x7E36, 0x4E55, 0x5E74, 0x2E93, 0x3EB2, 0x0ED1, 0x1EF0,
};

uint16_t sl_crc16(const uint8_t *p, size_t n) {
    uint16_t crc = 0xFFFF;
    while (n--) crc = (uint16_t)((crc << 8) ^ crc_table[(crc >> 8) ^ *p++]);
    return crc;
}

static uint8_t next_gen(uint8_t g) { return (uint8_t)(g % 255 + 1); }   /* 1..255, never 0 */

static void clear_counters(sl_t *l) {
    l->tx_acked = l->tx_next = l->tx_hi = l->tx_count = l->rx_expect = 0;
    l->stall = l->rx_more = l->reset_hits = 0;
}

void sl_init(sl_t *l, void *ctx, int (*on_msg)(void *, int, int, const uint8_t *, size_t),
             void (*on_reset)(void *), uint8_t seed, uint32_t now_ms) {
    memset(l, 0, sizeof *l);
    l->ctx = ctx;
    l->on_msg = on_msg;
    l->on_reset = on_reset;
    l->my_gen = next_gen(seed);
    l->last_rx_ms = now_ms;
}

static void enter_resync(sl_t *l) {
    l->running = 0;
    l->my_gen = next_gen(l->my_gen);
    l->peer_gen = 0;
    clear_counters(l);
    if (l->on_reset) l->on_reset(l->ctx);
}

static void enter_run(sl_t *l) {
    l->running = 1;
    clear_counters(l);
}

void sl_prepare(sl_t *l, uint8_t *out) {
    memset(out, 0, SL_FRAME);
    out[0] = MAGIC;
    out[5] = l->my_gen;
    if (!l->running) {
        out[1] = SL_RESET | (l->peer_gen ? FL_RSACK : 0);
        out[4] = l->peer_gen;
    } else {
        if (l->tx_next > l->tx_acked) {
            if (++l->stall >= SL_STALL) { l->tx_next = l->tx_acked; l->stall = 0; l->resends++; }
        } else {
            l->stall = 0;
        }
        out[4] = (uint8_t)l->rx_expect;
        if (l->tx_next < l->tx_count && l->tx_next - l->tx_acked < SL_WIN) {
            const sl_msg_t *m = &l->q[l->tx_next % SL_QUEUE];
            out[1] = m->type;
            out[2] = m->chan;
            out[3] = (uint8_t)l->tx_next;
            out[6] = (uint8_t)m->len;
            out[7] = (uint8_t)(m->len >> 8);
            memcpy(out + SL_HDR, m->data, m->len);
            l->tx_next++;
            if (l->tx_next > l->tx_hi) l->tx_hi = l->tx_next;
        } else {
            out[1] = SL_IDLE;
        }
        if (l->tx_next < l->tx_count || l->tx_acked < l->tx_next) out[1] |= FL_MORE;
    }
    uint16_t crc = sl_crc16(out, SL_FRAME - 2);
    out[SL_FRAME - 2] = (uint8_t)(crc >> 8);
    out[SL_FRAME - 1] = (uint8_t)crc;
}

void sl_receive(sl_t *l, const uint8_t *in, uint32_t now_ms) {
    if (in[0] != MAGIC ||
        sl_crc16(in, SL_FRAME - 2) != (uint16_t)((in[SL_FRAME - 2] << 8) | in[SL_FRAME - 1])) { l->rx_bad++; return; }
    int type = in[1] & 0x0F, flags = in[1] & 0xF0, chan = in[2];
    uint8_t seq = in[3], ack = in[4], gen = in[5];
    size_t len = (size_t)in[6] | ((size_t)in[7] << 8);
    if (len > SL_MAX_PAYLOAD || type > SL_CREDIT) { l->rx_bad++; return; }
    l->rx_ok++;
    l->last_rx_ms = now_ms;

    if (type == SL_RESET) {
        if (len || gen == 0) return;
        if (l->running) {
            if (gen == l->peer_gen) {
                /* The tail of our own handshake carries RSACK. A RESET without it, three times in a row, is a peer
                 * that restarted and picked the same generation (a lone stale copy never repeats three times). */
                if ((flags & FL_RSACK) || ++l->reset_hits < 3) return;
            }
            enter_resync(l);                     /* the peer restarted */
        }
        l->peer_gen = gen;
        if ((flags & FL_RSACK) && ack == l->my_gen) enter_run(l);
        return;
    }
    if (!l->running) {
        if (!l->peer_gen || gen != l->peer_gen) return;
        enter_run(l);                            /* the peer is already running: it has seen our RESET */
    } else if (gen != l->peer_gen) {
        return;                                  /* a frame from an older incarnation of the peer */
    }

    uint8_t d = (uint8_t)(ack - (uint8_t)l->tx_acked);
    if (d && d <= l->tx_hi - l->tx_acked) {
        l->tx_acked += d;
        if (l->tx_next < l->tx_acked) l->tx_next = l->tx_acked;
        l->stall = 0;
    }
    l->rx_more = (flags & FL_MORE) != 0;
    l->reset_hits = 0;
    if (type == SL_IDLE) return;
    if (seq != (uint8_t)l->rx_expect) return;    /* a duplicate or a gap: the peer sends again from its oldest unacked */
    if (l->on_msg(l->ctx, type, chan, in + SL_HDR, len) == 0) l->rx_expect++;
}

void sl_tick(sl_t *l, uint32_t now_ms) {
    if ((l->running || l->peer_gen) && (uint32_t)(now_ms - l->last_rx_ms) > SL_SILENCE_MS) {
        enter_resync(l);
        l->last_rx_ms = now_ms;
    }
}

int sl_send(sl_t *l, int type, int chan, const void *data, size_t len) {
    if (!l->running || len > SL_MAX_PAYLOAD || type < SL_OPEN || type == SL_RESET || type > SL_CREDIT) return -1;
    if (l->tx_count - l->tx_acked >= SL_QUEUE) return -1;
    sl_msg_t *m = &l->q[l->tx_count % SL_QUEUE];
    m->type = (uint8_t)type;
    m->chan = (uint8_t)chan;
    m->len = (uint16_t)len;
    if (len) memcpy(m->data, data, len);
    l->tx_count++;
    return 0;
}

int sl_space(const sl_t *l) { return l->running ? (int)(SL_QUEUE - (l->tx_count - l->tx_acked)) : 0; }
int sl_running(const sl_t *l) { return l->running; }
int sl_busy(const sl_t *l) { return l->running && (l->tx_next < l->tx_count || l->tx_acked < l->tx_next || l->rx_more); }
