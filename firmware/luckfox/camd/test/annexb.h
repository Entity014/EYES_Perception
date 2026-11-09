/* Test helper: load an Annex-B H.264 file and split it into NAL units. */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *p;  /* NAL unit incl. header byte, no start code */
    size_t len;
} nal_ref_t;

typedef struct {
    uint8_t *data;     /* whole file */
    size_t size;
    nal_ref_t *nals;
    size_t count;
} annexb_t;

/* Returns 0 on success. Fixture paths are relative to the camd/ directory. */
int annexb_load(const char *path, annexb_t *out);
void annexb_free(annexb_t *a);
