#include "spilink.h"

#include <string.h>

#define MAGIC 0xA5
#define FL_MORE 0x10
#define FL_RSACK 0x20

uint16_t sl_crc16(const uint8_t *p, size_t n) {
    uint16_t crc = 0xFFFF;
    while (n--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (int i = 0; i < 8; i++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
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
