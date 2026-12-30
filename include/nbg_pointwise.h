#ifndef SUNSTONE_NBG_POINTWISE_H
#define SUNSTONE_NBG_POINTWISE_H

#include <stdint.h>
#include <string.h>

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

/* Only dispatch geometry is three-dimensional. Tensor links retain every
 * logical axis. Equal contiguous inputs can fold outer axes into planes. */
static inline int nbg_byte_grid(uint32_t grid[3], unsigned rank, const uint32_t *sizes)
{
    if (!rank || rank > 6) return 0;
    grid[0] = grid[1] = grid[2] = 1;
    uint32_t count = 1;
    for (unsigned i = 0; i < rank; ++i) {
        if (!sizes[i] || sizes[i] > UINT32_MAX / count) return 0;
        count *= sizes[i];
        grid[i < 2 ? i : 2] *= sizes[i];
    }
    if (grid[0] > UINT16_MAX || grid[1] > UINT16_MAX) {
        grid[0] = grid[1] = 1;
        grid[2] = count;
    }
    return 1;
}

/* Rebuild a standalone byte residual descriptor from its declared
 * geometry and arithmetic fields. Return the required SRAM in bytes. */
static inline uint32_t nbg_add_descriptor(uint32_t d[48], const uint32_t size[3],
                                          uint32_t input_zero, uint32_t output_zero,
                                          uint32_t a, uint32_t b, uint32_t offset,
                                          uint32_t high, uint32_t low, int sign, int right_zero)
{
    const uint32_t base = 96*1024, w = size[0], h = size[1], c = size[2];
    if (!w || !h || !c || w >= 8192 || h >= 8192 || c >= 16384 || w*h > UINT32_MAX / c ||
        input_zero > 255 || output_zero > 255 || offset >= 31u << 9 ||
        a < 0x00800000 || a >= 0x7f800000 || b < 0x00800000 || b >= 0x7f800000 ||
        high >= 0x7f800000 || low < 0x80000000 || low >= 0xff800000) return 0;
    /* The byte engine can process 640 elements per tile per plane.
     * Reserve a full depth of input tiles within the image cache. */
    uint32_t tile = (512*1024 - base) / c;
    if (tile > 640) tile = 640;
    uint32_t x = w < 127 ? w : 127;
    if (x > tile) x = tile;
    uint32_t y = h < tile / x ? h : tile / x;
    if (y > 127) y = 127;
    uint32_t sram = base + ((x*y*c + 255) & ~255u);
    uint32_t plane = w*h, aligned = plane % 64 == 0;
    memset(d, 0, 48 * sizeof *d);
    d[0] = 0x80100046;
    /* Both input codes retain their signedness. Only the output
     * zero is encoded in the biased [0,255] domain. */
    d[3] = h << 19 | w << 6;
    d[1] = d[3] | (sign ? 0x28 : 0);
    d[2] = (a >> 23) << 27 | (a & 1) << 26;
    d[4] = y << 25 | x << 18 | 1u << 14 | c;
    d[8] = plane << 16 | 0x1001;
    d[13] = base;
    d[14] = sram;
    d[15] = (a & (3u << 28)) | ((a >> 1) & 63) << 22 | input_zero << 2;
    d[16] = d[32] = plane << 16 | w;
    d[17] = (a >> 7) << 24 | w;
    d[18] = 1u << 28;
    d[19] = 0x03ffffff | (aligned ? 3u << 26 : 0);
    d[20] = 1u << 27;
    d[21] = 0x03ffffff | offset << 26;
    d[22] = ((a >> 15) & 255) << 18 | 1u << 17 | output_zero << 8 | input_zero;
    d[23] = b << 2;
    d[26] = (plane & 0xffff0000) | (plane >> 16);
    d[27] = 0x15000 | ((offset >> 6) & 3) << 26 | ((a >> 30) & 1) << 30 | (b >> 30) << 31;
    d[28] = 1u << 26;
    d[29] = high;
    d[30] = low;
    d[31] = 1u << 15;
    d[33] = aligned;
    d[35] = 0x07ffffff | (sign ? 2u << 28 : 0);
    d[36] = (plane & 0xffff0000) | offset;
    d[40] = right_zero < 0 ? 0 : 1u << 31; /* Sign of the added correction. */
    return sram;
}

static inline uint32_t nbg_add_left(const uint32_t d[48])
{
    return (d[2] >> 26 & 1) | (d[15] >> 22 & 63) << 1 | (d[17] >> 24) << 7 |
           (d[22] >> 18 & 255) << 15 | (d[2] >> 27) << 23 |
           (d[15] & (3u << 28)) | (d[27] & (1u << 30));
}

static inline uint32_t nbg_add_right(const uint32_t d[48])
{
    return (d[23] >> 2) | (d[27] >> 31) << 30;
}

/* Recover arithmetic only. A private input occupies the complete preceding
 * image, even when a standalone Add would refill one tile at a time. */
static inline uint32_t nbg_restore_add(uint32_t d[48], const uint32_t p[48],
                                      const uint32_t size[3], uint32_t input_zero, uint32_t output_zero,
                                      int sign, uint8_t right)
{
    int right_zero = sign ? (int8_t)right : right;
    uint32_t zero = p[22] >> 8 & 255;
    if (output_zero > 255 || (right_zero < 0 ? zero < output_zero : zero > output_zero) ||
        ((output_zero - zero) & 1)) return 0;
    return nbg_add_descriptor(d, size, input_zero, zero, nbg_add_left(p), nbg_add_right(p),
                              p[36] & 65535, p[29], p[30], sign, right_zero);
}

/* Only the rounded projection is compact. The skip input and output
 * keep their original channel pitch even when processing fewer rows. */
static inline void nbg_add_pitch(uint32_t d[48], uint32_t pitch)
{
    d[8] = (d[8] & 65535) | pitch << 16;
    d[26] = (d[26] & 65535) | (pitch & 0xffff0000);
    d[32] = (d[32] & 65535) | pitch << 16;
    d[36] = (d[36] & 65535) | (pitch & 0xffff0000);
    d[33] = pitch % 64 == 0;
    d[19] = (d[19] & ~(1u << 27)) | d[33] << 27;
}

/* Add(skip, projection) must retain the original arithmetic order.
 * Refill the external skip opposite the live projection ring. */
static inline int nbg_link_secondary_add(uint32_t d[48], uint32_t pitch, uint32_t start, uint32_t bytes)
{
    const uint32_t base = 96*1024;
    if (start == base) {
        if (bytes > 512*1024 - d[14]) return 0;
        d[13] += bytes;
        d[14] += bytes;
    } else if (d[14] > start) return 0;
    d[8] = (d[8] & 65535) | pitch << 16;
    d[16] = (d[16] & 65535) | pitch << 16;
    d[26] = pitch >> 16 | (pitch & 0xffff0000);
    d[19] = 0x03ffffff | (pitch % 64 ? 0 : 3u << 26);
    d[31] |= 15u << 11;
    d[33] = bytes / 32;
    d[35] &= ~0x03ffffffu;
    return 1;
}

/* The primary SRAM input depends on the previous NN store. Word 21
 * shares its address field with the high bits of the Add correction. */
static inline void nbg_link_primary(uint32_t d[48], uint32_t bytes)
{
    d[8] &= ~1u;
    d[13] = d[14] = 0;
    d[19] &= ~(1u << 26);
    d[20] |= bytes / 64;
    d[21] &= 0xfc000000;
    d[31] |= 15 << 11;
}

#endif
