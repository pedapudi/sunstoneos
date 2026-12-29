#ifndef SUNSTONE_NBG_POINTWISE_H
#define SUNSTONE_NBG_POINTWISE_H

#include <stdint.h>

/* NBG axes run from innermost to outermost. Each launch consumes the
 * same contiguous slice of both operands. At the first broadcast axis
 * the operands stop advancing together, so that axis and all outer ones
 * select launches. A singleton or missing axis has zero byte stride. */
struct nbg_pointwise {
    uint32_t rank, sizes[6], cols, rows, channels, count, bytes;
    uint32_t first, left[6], right[6];
};

static inline int nbg_pointwise(struct nbg_pointwise *p, unsigned na, const uint32_t *a,
                                unsigned nb, const uint32_t *b)
{
    if (!na || !nb || na > 6 || nb > 6 || !a || !b) return 0;
    p->rank = na > nb ? na : nb;
    uint32_t total = 2, left = 2, right = 2;
    p->first = 0;
    p->bytes = 2;
    for (unsigned i = 0; i < p->rank; ++i) {
        uint32_t x = i < na ? a[i] : 1, y = i < nb ? b[i] : 1;
        if (!x || !y || (x != y && x != 1 && y != 1)) return 0;
        uint32_t n = x > y ? x : y;
        if (n > UINT32_MAX / total) return 0;
        total *= n;
        p->sizes[i] = n;
        p->left[i] = x == 1 ? 0 : left;
        p->right[i] = y == 1 ? 0 : right;
        left *= x;
        right *= y;
        if (i == p->first && i < 3 && x == y) {
            ++p->first;
            p->bytes = total;
        }
    }
    p->cols = p->first ? p->sizes[0] : 1;
    p->rows = p->first > 1 ? p->sizes[1] : 1;
    p->channels = p->first > 2 ? p->sizes[2] : 1;
    p->count = total / p->bytes;
    return p->cols < 8192 && p->rows < 8192 && p->channels < 16384;
}

static inline void nbg_pointwise_offsets(const struct nbg_pointwise *p, uint32_t i,
                                        uint32_t *left, uint32_t *right)
{
    uint32_t a = 0, b = 0;
    for (unsigned j = p->first; j < p->rank && i; ++j) {
        uint32_t index = i % p->sizes[j];
        a += index * p->left[j];
        b += index * p->right[j];
        i /= p->sizes[j];
    }
    *left = a;
    *right = b;
}

#endif
