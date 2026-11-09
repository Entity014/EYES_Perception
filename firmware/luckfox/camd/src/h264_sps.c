#include "h264_sps.h"

#include <stdio.h>

typedef struct {
    const uint8_t *p;
    size_t n;     /* bytes */
    size_t bit;   /* read position */
    int err;
} br_t;

static uint32_t br_u(br_t *b, int k) {
    uint32_t v = 0;
    while (k-- > 0) {
        if (b->bit >= b->n * 8) { b->err = 1; return 0; }
        v = (v << 1) | ((b->p[b->bit >> 3] >> (7 - (b->bit & 7))) & 1u);
        b->bit++;
    }
    return v;
}

static uint32_t br_ue(br_t *b) {
    int zeros = 0;
    while (!br_u(b, 1)) {
        if (b->err || ++zeros > 31) { b->err = 1; return 0; }
    }
    return ((1u << zeros) - 1) + br_u(b, zeros);
}

static int32_t br_se(br_t *b) {
    uint32_t k = br_ue(b);
    return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
}

static void skip_scaling_list(br_t *b, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; j++) {
        if (next != 0) next = (last + br_se(b) + 256) % 256;
        last = (next == 0) ? last : next;
    }
}

int sps_parse(const uint8_t *nal, size_t len, sps_info_t *out) {
    uint8_t rbsp[512];
    size_t n = 0;
    if (len < 4 || (nal[0] & 0x1f) != 7) return -1;
    /* strip emulation-prevention bytes (00 00 03 -> 00 00) */
    for (size_t i = 1; i < len && n < sizeof rbsp; i++) {
        if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0 && i - 2 >= 1) continue;
        rbsp[n++] = nal[i];
    }
    br_t b = { rbsp, n, 0, 0 };

    out->profile_idc = (uint8_t)br_u(&b, 8);
    out->constraint_flags = (uint8_t)br_u(&b, 8);
    out->level_idc = (uint8_t)br_u(&b, 8);
    br_ue(&b); /* seq_parameter_set_id */

    uint32_t chroma = 1;
    switch (out->profile_idc) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86:
    case 118: case 128: case 138: case 139: case 134: case 135:
        chroma = br_ue(&b);
        if (chroma == 3) br_u(&b, 1);   /* separate_colour_plane_flag */
        br_ue(&b);                      /* bit_depth_luma_minus8 */
        br_ue(&b);                      /* bit_depth_chroma_minus8 */
        br_u(&b, 1);                    /* qpprime_y_zero_transform_bypass_flag */
        if (br_u(&b, 1)) {              /* seq_scaling_matrix_present_flag */
            int lists = (chroma != 3) ? 8 : 12;
            for (int i = 0; i < lists; i++)
                if (br_u(&b, 1)) skip_scaling_list(&b, i < 6 ? 16 : 64);
        }
        break;
    default:
        break;
    }

    br_ue(&b); /* log2_max_frame_num_minus4 */
    uint32_t poc_type = br_ue(&b);
    if (poc_type == 0) {
        br_ue(&b); /* log2_max_pic_order_cnt_lsb_minus4 */
    } else if (poc_type == 1) {
        br_u(&b, 1);
        br_se(&b);
        br_se(&b);
        uint32_t cycle = br_ue(&b);
        for (uint32_t i = 0; i < cycle && !b.err; i++) br_se(&b);
    }
    br_ue(&b);   /* max_num_ref_frames */
    br_u(&b, 1); /* gaps_in_frame_num_value_allowed_flag */
    uint32_t w_mbs = br_ue(&b) + 1;
    uint32_t h_map = br_ue(&b) + 1;
    uint32_t frame_mbs_only = br_u(&b, 1);
    if (!frame_mbs_only) br_u(&b, 1); /* mb_adaptive_frame_field_flag */
    br_u(&b, 1);                      /* direct_8x8_inference_flag */

    int width = (int)(w_mbs * 16);
    int height = (int)((2 - frame_mbs_only) * h_map * 16);
    if (br_u(&b, 1)) { /* frame_cropping_flag */
        uint32_t l = br_ue(&b), r = br_ue(&b), t = br_ue(&b), bo = br_ue(&b);
        int cux = (chroma == 1 || chroma == 2) ? 2 : 1;
        int cuy = ((chroma == 1) ? 2 : 1) * (int)(2 - frame_mbs_only);
        width -= (int)(l + r) * cux;
        height -= (int)(t + bo) * cuy;
    }
    if (b.err || width <= 0 || height <= 0) return -1;
    out->width = width;
    out->height = height;
    return 0;
}

void sps_codec_string(const sps_info_t *s, char out[16]) {
    snprintf(out, 16, "avc1.%02x%02x%02x", s->profile_idc, s->constraint_flags, s->level_idc);
}
