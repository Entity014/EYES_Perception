/* A simulated SPI bus for the tests: each frame can be replaced by zeros (the slave was not ready),
 * have one bit flipped, or be replaced by the previous frame (a stale duplicate). */
#pragma once
#include <stdint.h>
#include <string.h>

#include "../spilink/spilink.h"

typedef struct { uint32_t rng; int drop, corrupt, dup; uint8_t last[SL_FRAME]; } fault_t;

static inline uint32_t rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

static inline void fault(fault_t *f, uint8_t *frame) {
    uint8_t orig[SL_FRAME];
    memcpy(orig, frame, SL_FRAME);
    int r = (int)(rnd(&f->rng) % 100);
    if (r < f->drop) memset(frame, 0, SL_FRAME);
    else if (r < f->drop + f->corrupt) frame[rnd(&f->rng) % SL_FRAME] ^= (uint8_t)(1u << (rnd(&f->rng) % 8));
    else if (r < f->drop + f->corrupt + f->dup) memcpy(frame, f->last, SL_FRAME);
    memcpy(f->last, orig, SL_FRAME);
}
