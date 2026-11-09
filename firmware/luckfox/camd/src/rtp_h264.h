/* RTP (RFC 6184) -> H.264 access units.
 *
 * An access unit (one frame) is emitted as AVCC: every NAL prefixed by a 4-byte
 * big-endian length. SPS/PPS/AUD are not put in the AU; SPS/PPS are kept in
 * `params` for the fMP4 init segment. Packet loss drops frames until the next IDR.
 * The source (rkipc) produces no B-frames, so the RTP timestamp is both pts and dts. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *data;   /* AVCC-formatted NAL units */
    size_t len;
    uint32_t ts90k;        /* RTP timestamp, 90 kHz, wraps */
    int key;               /* contains an IDR slice */
} au_t;

typedef struct {
    uint8_t sps[256];
    size_t sps_len;
    uint8_t pps[64];
    size_t pps_len;
    uint32_t version;      /* incremented whenever SPS or PPS bytes change */
} h264_params_t;

typedef void (*au_cb_t)(void *ctx, const au_t *au);

#define RTP_H264_AU_MAX (1024 * 1024)

typedef struct {
    au_cb_t cb;
    void *ctx;
    uint8_t *buf;          /* RTP_H264_AU_MAX bytes */
    size_t len;
    size_t fu_start;       /* offset of the FU-A NAL being assembled (its length prefix) */
    int in_fu;
    int key;
    uint32_t ts;
    int have_ts;
    uint16_t next_seq;
    int have_seq;
    int drop_until_idr;    /* set after loss; cleared by the next IDR */
    int au_broken;         /* current AU lost a packet or overflowed */
    h264_params_t params;
    uint64_t lost_packets;
    uint64_t dropped_aus;
} rtp_h264_t;

int rtp_h264_init(rtp_h264_t *r, au_cb_t cb, void *ctx);   /* 0 ok, -1 out of memory */
void rtp_h264_free(rtp_h264_t *r);

/* pkt: a whole RTP packet (12-byte header onwards). Returns 0, or -1 if malformed. */
int rtp_h264_push(rtp_h264_t *r, const uint8_t *pkt, size_t len);

/* The RTP session restarted (new sequence/timestamp base): forget the partial frame and
 * wait for the next IDR. Parameter sets are kept. */
void rtp_h264_restart(rtp_h264_t *r);

/* Store a parameter set from outside RTP (e.g. SDP sprop-parameter-sets). */
void rtp_h264_set_param(rtp_h264_t *r, const uint8_t *nal, size_t len);
