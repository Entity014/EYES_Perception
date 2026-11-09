/* A byte range of a file. A response body or a joined recording is a list of these. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define EXTENT_PATH_MAX 192

typedef struct {
    char path[EXTENT_PATH_MAX];
    uint64_t off;    /* start offset in the file */
    uint64_t len;    /* bytes */
} extent_t;

/* Copy the part of extents [in, in+n) that covers body bytes [start, end] (inclusive) into out
 * (which must hold n entries). Returns the number of extents written. */
static inline size_t extent_slice(const extent_t *in, size_t n, uint64_t start, uint64_t end, extent_t *out) {
    size_t k = 0;
    uint64_t pos = 0;
    for (size_t i = 0; i < n && pos <= end; i++) {
        uint64_t a = pos, b = pos + in[i].len;      /* this extent covers body [a, b) */
        pos = b;
        if (b <= start || in[i].len == 0) continue;
        uint64_t from = start > a ? start - a : 0;
        uint64_t to = (end + 1 < b ? end + 1 : b) - a;
        out[k] = in[i];
        out[k].off += from;
        out[k].len = to - from;
        k++;
    }
    return k;
}
