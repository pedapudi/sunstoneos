#include "matmul.h"
#include "coeff.h"
#include <string.h>

enum { CORES = 8 };

static int supported(uint32_t rows, uint32_t inner, uint32_t cols, unsigned shift)
{
    /* The loader requires equally sized graph inputs. Keep each batch
     * member on whole 64-byte lines and assign one or two rows per core. */
    return rows == cols && (rows == CORES || rows == 2 * CORES) &&
           inner && inner <= 64 && (2 * rows * inner) % 64 == 0 && shift <= 30;
}

static void product(uint32_t *d, uint32_t rows, uint32_t inner, uint32_t cols,
                    unsigned shift, uint32_t height, uint32_t kernels)
{
    /* The right matrix is a packed image with one channel per
     * reduction term. Each left row supplies a 1x1 kernel at run time.
     * The result has one output plane per left row. */
    uint32_t stride = 2 * cols, kernel = 2 * inner;
    uint32_t width = cols / height, tile = width > 112 ? 112 : width;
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
    d[2] = (exponent & 31) << 27;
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
}

int npu_matmul_lower(uint32_t d[48], uint32_t rows, uint32_t inner,
                     uint32_t cols, unsigned shift)
{
    if (!d || !supported(rows, inner, cols, shift)) return 0;
    product(d, rows, inner, cols, shift, 1, rows / CORES);
    return 1;
}

static int attention(uint32_t inner, uint32_t cols)
{
    return (inner == 44 && (cols == 128 || cols == 191)) || (inner == 128 && cols == 45);
}

int npu_matmul_head(uint32_t d[48], uint32_t inner, uint32_t cols, unsigned shift)
{
    if (!d || !attention(inner, cols) || shift > 30) return 0;
    /* Fold 128 positions into two 64-wide rows. The odd widths keep
     * one row. Run the two score products in groups of four kernels
     * per core and all eight together for the narrow value product. */
    const uint32_t rows = 64, heads = 4;
    uint32_t height = cols == 128 ? 2 : 1;
    product(d, rows, inner, cols, shift, height, inner == 44 ? 4 : 8);
    d[18] |= 2 * heads * rows * cols / 64;
    d[19] = 0;
    d[31] = (height == 2 ? 15u : 8u) << 11;
    d[33] = 2 * heads * rows * inner / 32;
    d[35] = 17u << 26;
    return 1;
}

int npu_matmul_run(const uint32_t d[48], const void *left, const void *right, void *output)
{
    if (!d || !left || !right || !output) return 0;
    uint32_t rows = d[4] & 0x3fff, inner = (d[0] >> 6) & 0x3fff, cols = (d[1] >> 6) & 0x1fff;
    uint32_t exponent = ((d[15] >> 28) & 3) << 5 | d[2] >> 27;
    uint32_t height = d[1] >> 19;
    if (rows == 64) {
        cols *= height;
        if (!attention(inner, cols) || height != (cols == 128 ? 2u : 1u) ||
            127 - exponent > 30) return 0;
    } else if (height != 1 || !supported(rows, inner, cols, 127 - exponent)) return 0;

    const unsigned char *a = left, *b = right;
    unsigned char *y = output;
    for (uint32_t r = 0; r < rows; r++) {
        for (uint32_t c = 0; c < cols; c++) {
            /* Each product has magnitude at most 2^30. Even after
             * multiplying the sum by the 24-bit significand it fits. */
            int64_t sum = 0;
            for (uint32_t k = 0; k < inner; k++) {
                int16_t x, z;
                memcpy(&x, a + 2 * (r * inner + k), 2);
                memcpy(&z, b + 2 * (k * cols + c), 2);
                sum += x * z;
            }
            int64_t value = npu_rescale(sum, exponent << 23);
            int16_t code = value < INT16_MIN ? INT16_MIN : value > INT16_MAX ? INT16_MAX : (int16_t)value;
            memcpy(y + 2 * (r * cols + c), &code, 2);
        }
    }
    return 1;
}
