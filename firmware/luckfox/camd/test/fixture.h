/* Test helper: the 4 s / 120-frame fixture as AVCC samples, and fMP4 parts written from it. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "fmp4.h"
#include "rtp_h264.h"

#define FX_PATH "test/fixtures/testsrc_640x360_30fps_4s.h264"

extern h264_params_t fx_params;     /* first SPS/PPS of the fixture, version 1 */
extern fmp4_sample_t fx_samples[];  /* one per frame, duration 3000, key on IDR */
extern size_t fx_count;             /* 120 */

void fx_load(void);                 /* exits if the fixture is missing */
void fx_free(void);
/* Write frames [from, to) as a part (init + one fragment per GOP), continuing *seq / *dts.
 * Returns the file size, 0 on error; *init_len receives the init segment length. */
size_t fx_write_part(const char *path, size_t from, size_t to, uint32_t *seq, uint64_t *dts, size_t *init_len);
