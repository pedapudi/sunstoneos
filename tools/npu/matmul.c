#include "matmul.h"
#include "nbg_matmul.h"

static int attention(uint32_t inner, uint32_t cols)
{
    return (inner == 44 && (cols == 128 || cols == 191)) || (inner == 128 && cols == 45);
}

/* Left rows are kernels in SRAM. Each extra kernel group reads the
 * entire external right operand again. Cover all rows in one group,
 * then use as many positions as its accumulators can hold. */
static void resident_rows(uint32_t d[48], uint32_t rows)
{
    const uint32_t kernels = (rows + 7) / 8;
    const uint32_t width = d[1] >> 6 & 8191, height = d[1] >> 19;
    if (kernels <= (d[0] >> 20 & 127)) return;
    const uint32_t lines = 32 / kernels;
    const uint32_t x = width < 16 * lines ? width : 16 * lines;
    const uint32_t capacity = lines / ((x + 15) / 16);
    const uint32_t y = height < capacity ? height : capacity;
    d[0] = (d[0] & ~(127u << 20)) | kernels << 20;
    d[4] = (d[4] & 0x3ffff) | x << 18 | y << 25;
}

int npu_matmul_head(uint32_t d[48], uint32_t inner, uint32_t cols, unsigned shift, int native)
{
    const uint32_t rows = 64, heads = 4;
    if (!attention(inner, cols) || !nbg_matmul_descriptor(d, rows, inner, cols, shift, 0)) return 0;
    if (native) resident_rows(d, rows);
    d[18] |= 2 * heads * rows * cols / 64;
    d[19] = 0;
    d[31] = ((d[1] >> 19) == 2 ? 15u : 8u) << 11;
    d[33] = 2 * heads * rows * inner / 32;
    d[35] = 17u << 26;
    return 1;
}

int npu_matmul_run(const uint32_t d[48], const void *left, const void *right, void *output)
{
    return npu_matmul_window(d, left, right, output, 0);
}

/* Accumulate neighbouring columns together, loading each left code once
 * per block. A 14-bit reduction of signed products fits in 45 bits. */
static inline void dot(int64_t *sums, const unsigned char *a, const unsigned char *b,
                       uint32_t inner, uint32_t cols, uint32_t count)
{
    for (uint32_t k = 0; k < inner; k++) {
        int16_t x;
        memcpy(&x, a + 2 * k, 2);
        for (uint32_t i = 0; i < count; i++) {
            int16_t z;
            memcpy(&z, b + 2 * (k * cols + i), 2);
            sums[i] += x * z;
        }
    }
}

/* Round the power-of-two scaling directly. Multiplying by a binary32
 * significand first would overflow for large K. */
static int16_t scale(int64_t sum, uint32_t shift, int relu)
{
    if (relu && sum < 0) return 0;
    uint64_t magnitude = sum < 0 ? -sum : sum;
    uint64_t rounded = magnitude >> shift;
    uint64_t remainder = magnitude - (rounded << shift);
    uint64_t unit = UINT64_C(1) << shift;
    if (2 * remainder > unit || (2 * remainder == unit && (rounded & 1))) ++rounded;
    int64_t value = sum < 0 ? -(int64_t)rounded : (int64_t)rounded;
    return value < INT16_MIN ? INT16_MIN : value > INT16_MAX ? INT16_MAX : (int16_t)value;
}

int npu_matmul_window(const uint32_t d[48], const void *left, const void *right, void *output, uint32_t width)
{
    if (!d || !left || !right || !output) return 0;
    uint32_t rows = d[4] & 0x3fff, inner = (d[0] >> 6) & 0x3fff, cols = (d[1] >> 6) & 0x1fff;
    uint32_t exponent = ((d[15] >> 28) & 3) << 5 | d[2] >> 27;
    uint32_t height = d[1] >> 19;
    cols *= height;
    if (!rows || !inner || !cols || cols >= 32768 || !exponent) return 0;

    if (width && (width > cols || cols - width != rows - 1)) return 0;
    const unsigned char *a = left, *b = right;
    unsigned char *y = output;
    /* |sum| < 2^44. Every shift above 44 rounds to zero. */
    uint32_t shift = 127 - exponent;
    if (shift > 44) shift = 45;
    enum { BLOCK = 16 };
    for (uint32_t r = 0; r < rows; r++) {
        uint32_t start = width ? rows - 1 - r : 0, end = width ? start + width : cols;
        for (uint32_t c = start; c < end; c += BLOCK) {
            int64_t sums[BLOCK] = {0};
            const unsigned char *row = a + 2 * r * inner, *col = b + 2 * c;
            uint32_t n = end - c;
            if (n >= BLOCK) {
                n = BLOCK;
                dot(sums, row, col, inner, cols, BLOCK);
            } else dot(sums, row, col, inner, cols, n);
            for (uint32_t i = 0; i < n; i++) {
                int16_t code = scale(sums[i], shift, d[2] & NBG_MATMUL_RELU_BIT);
                memcpy(y + 2 * (r * cols + c + i), &code, 2);
            }
        }
    }
    return 1;
}
