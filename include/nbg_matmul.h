#ifndef SUNSTONE_NBG_MATMUL_H
#define SUNSTONE_NBG_MATMUL_H

#include <stdint.h>
#include <string.h>

enum { NBG_MATMUL_RELU_ID = 4, NBG_MATMUL_RELU_BIT = 1u << 24 };

/* Build the entire unpatched external-memory descriptor from tensor
 * metadata. Return the SRAM reservation in bytes, or zero on failure. */
static inline uint32_t nbg_matmul_descriptor(uint32_t d[48], uint32_t rows, uint32_t inner,
                                             uint32_t cols, unsigned shift, int relu)
{
    /* Channels have 14 bits. The packed column stride has 16 bits.
     * Fold even widths toward the 64-position row of a 1x1 tile
     * (etnaviv_ml_nn_v8). Unfoldable rows use the 112-wide NN tile.
     * The image extent has 13 bits and tile height is at most four. */
    if (!d || !rows || rows >= 16384 || !inner || inner >= 16384 ||
        !cols || cols >= 32768 || shift > 30) return 0;
    uint32_t height = 1, width = cols;
    while (width > 64 && !(width & 1) && height < 4) {
        width /= 2;
        height *= 2;
    }
    if (width >= 8192) return 0;
    uint32_t tile = width < 112 ? width : 112;
    if (tile * height > 320) tile = 320 / height; /* 16-bit image tile capacity. */
    /* Distribute kernels over eight cores. Each tile row takes one
     * accumulator entry per 16 positions. Limit to six ninths of the
     * 32 entries for small tiles, as in the projection encoder. */
    uint32_t capacity = 32 / (height * ((tile + 15) / 16));
    if (capacity > 32 * 6 / 9) capacity = 32 * 6 / 9;
    uint32_t per_core = (rows + 7) / 8;
    uint32_t groups = (per_core + capacity - 1) / capacity;
    uint32_t kernels = (per_core + groups - 1) / groups;
    /* The right matrix is a packed image with one channel per
     * reduction term. Each left row supplies a 1x1 kernel at run time.
     * The result has one output plane per left row. */
    uint32_t stride = 2 * cols, kernel = 2 * inner;
    uint32_t extent = height << 19 | width << 6;
    memset(d, 0, 48 * sizeof *d);
    d[0] = 5u << 29 | kernels << 20 | inner << 6 | 1u << 2 | 2;
    d[1] = extent;
    d[3] = extent | 4;
    d[4] = height << 25 | tile << 18 | 1u << 14 | rows;
    d[8] = stride << 16 | 1u << 12;
    d[16] = stride << 16 | 2 * width;
    d[17] = 2 * width;
    d[32] = kernel << 16 | kernel;

    /* INT16 operands and result. The multiplier is a power of two, so
     * only the split binary32 exponent needs to be encoded. */
    uint32_t exponent = 127 - shift;
    d[2] = (exponent & 31) << 27 | (relu ? NBG_MATMUL_RELU_BIT : 0);
    d[15] = (exponent >> 5) << 28 | 7u << 19;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;

    /* The right operand always comes from external memory. */
    uint32_t no_ring = (1u << 26) - 1;
    d[18] = 1u << 28;
    d[19] = d[21] = no_ring;
    d[27] = 0x15000 | 1u << 19;
    d[28] = 1u << 26;
    d[35] = no_ring | 17u << 26;
    return 96 * 1024 + 0xa00 + ((2 * height * tile + 255) & ~255u);
}

#endif
