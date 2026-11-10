/* Fragmented MP4 (ISO BMFF) writer for one H.264 video track, timescale 90 kHz.
 *
 * Pure functions: callers own the buffers, sequence numbers and decode times.
 * Keeping seq and base_dts continuous across files is what lets parts of one
 * recording session be joined by simple concatenation (spec §5.3). */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "rtp_h264.h"

#define FMP4_TIMESCALE 90000u
#define FMP4_DEFAULT_DURATION 3000u   /* 30 fps, used when a duration is unknown */

typedef struct {
    const uint8_t *data;   /* AVCC sample (length-prefixed NALs) */
    size_t len;
    uint32_t duration;     /* 90 kHz ticks */
    int key;
} fmp4_sample_t;

/* ftyp + moov. Returns bytes written, 0 if SPS/PPS missing or unparseable or cap too small. */
size_t fmp4_init_segment(uint8_t *out, size_t cap, const h264_params_t *p);

/* Exact size fmp4_fragment() will need. */
size_t fmp4_fragment_size(const fmp4_sample_t *s, size_t n);

/* moof + mdat for n samples starting at base_dts. Returns bytes written, 0 if cap too small. */
size_t fmp4_fragment(uint8_t *out, size_t cap, uint32_t seq, uint64_t base_dts,
                     const fmp4_sample_t *s, size_t n);

/* Inspect a file written by this module (or any fMP4): *init_len = bytes of ftyp + moov.
 * Each of the optional outputs (NULL to skip) makes the probe walk every top-level box header:
 * - duration: summed sample durations (90 kHz) of every fragment whose mdat is complete, so a part
 *   cut short by power loss reports what is actually playable (this also reads each moof);
 * - playable_end: the offset just after the last complete mdat, or *init_len if there is none.
 *   Bytes past it are a torn fragment and must not be served.
 * With both NULL only ftyp + moov are read. Returns 0, or -1 if the file cannot be read or does not
 * start with ftyp + moov. */
int fmp4_probe_file(const char *path, uint64_t *init_len, uint64_t *duration, uint64_t *playable_end);

/* Duration between two 32-bit RTP timestamps. Falls back to FMP4_DEFAULT_DURATION when
 * the step is zero, backwards, or longer than 10 s (stream restart). */
uint32_t fmp4_ts_delta(uint32_t prev_ts, uint32_t ts);
