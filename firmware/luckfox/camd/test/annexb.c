#include "annexb.h"

#include <stdio.h>
#include <stdlib.h>

int annexb_load(const char *path, annexb_t *out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    out->data = malloc((size_t)sz);
    out->size = (size_t)sz;
    if (fread(out->data, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);

    size_t cap = 64;
    out->nals = malloc(cap * sizeof *out->nals);
    out->count = 0;
    const uint8_t *d = out->data;
    size_t i = 0, start = (size_t)-1;
    while (i + 3 <= out->size) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            if (start != (size_t)-1) {
                size_t end = i;
                while (end > start && d[end - 1] == 0) end--;   /* trailing zero of 4-byte start code */
                if (out->count == cap) out->nals = realloc(out->nals, (cap *= 2) * sizeof *out->nals);
                out->nals[out->count++] = (nal_ref_t){ d + start, end - start };
            }
            i += 3;
            start = i;
        } else {
            i++;
        }
    }
    if (start != (size_t)-1 && start < out->size) {
        if (out->count == cap) out->nals = realloc(out->nals, (cap + 1) * sizeof *out->nals);
        out->nals[out->count++] = (nal_ref_t){ d + start, out->size - start };
    }
    return 0;
}

void annexb_free(annexb_t *a) {
    free(a->data);
    free(a->nals);
}
