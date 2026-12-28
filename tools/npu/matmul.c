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

int npu_matmul_lower(uint32_t d[48], uint32_t rows, uint32_t inner,
                     uint32_t cols, unsigned shift)
{
    if (!d || !supported(rows, inner, cols, shift)) return 0;

    /* The right matrix is a one-pixel-high image with one channel per
     * reduction term. Each left row supplies a 1x1 kernel at run time.
     * The result has one output plane per left row. */
    uint32_t stride = 2 * cols, kernel = 2 * inner;
    uint32_t extent = 1u << 19 | cols << 6;
    memset(d, 0, 48 * sizeof *d);
    d[0] = 5u << 29 | (rows / CORES) << 20 | inner << 6 | 1u << 2 | 2;
    d[1] = extent;
    d[3] = extent | 4;
    d[4] = 1u << 25 | cols << 18 | 1u << 14 | rows;
    d[8] = stride << 16 | 1u << 12;
    d[16] = stride << 16 | stride;
    d[17] = stride;
    d[32] = kernel << 16 | kernel;

    /* INT16 operands and result. The multiplier is a power of two, so
     * only the split binary32 exponent needs to be encoded. */
    uint32_t exponent = 127 - shift;
    d[2] = (exponent & 31) << 27;
    d[15] = (exponent >> 5) << 28 | 7u << 19;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;

    /* The A733 matrix mode reads both operands from external memory. */
    uint32_t no_ring = (1u << 26) - 1;
    d[18] = 1u << 28;
    d[19] = d[21] = no_ring;
    d[27] = 0x15000 | 1u << 19;
    d[28] = 1u << 26;
    d[35] = no_ring | 17u << 26;
    return 1;
}

int npu_matmul_run(const uint32_t d[48], const void *left, const void *right, void *output)
{
    if (!d || !left || !right || !output) return 0;
    uint32_t rows = d[4] & 0x3fff, inner = (d[0] >> 6) & 0x3fff, cols = (d[1] >> 6) & 0x1fff;
    uint32_t exponent = ((d[15] >> 28) & 3) << 5 | d[2] >> 27;
    if (!supported(rows, inner, cols, 127 - exponent)) return 0;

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
