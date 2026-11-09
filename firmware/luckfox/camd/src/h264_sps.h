/* H.264 sequence parameter set: just what fMP4 and the browser need. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int width, height;            /* display size, cropping applied */
    uint8_t profile_idc;
    uint8_t constraint_flags;     /* the byte after profile_idc */
    uint8_t level_idc;
} sps_info_t;

/* nal: one SPS NAL unit including its 1-byte header (0x67), no start code.
 * Returns 0 on success, -1 if it is not a parseable SPS. */
int sps_parse(const uint8_t *nal, size_t len, sps_info_t *out);

/* MSE/RFC 6381 codec string, e.g. "avc1.641028". out must hold 16 bytes. */
void sps_codec_string(const sps_info_t *s, char out[16]);
