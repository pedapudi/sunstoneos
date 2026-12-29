#include "matmul.h"
#include "nbg_matmul.h"

static int attention(uint32_t inner, uint32_t cols)
{
    return (inner == 44 && (cols == 128 || cols == 191)) || (inner == 128 && cols == 45);
}

int npu_matmul_head(uint32_t d[48], uint32_t inner, uint32_t cols, unsigned shift)
{
    const uint32_t rows = 64, heads = 4;
    if (!attention(inner, cols) || !nbg_matmul_descriptor(d, rows, inner, cols, shift, 0)) return 0;
    d[18] |= 2 * heads * rows * cols / 64;
    d[19] = 0;
    d[31] = ((d[1] >> 19) == 2 ? 15u : 8u) << 11;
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
    cols *= height;
    if (!rows || !inner || !cols || cols >= 32768 || !exponent) return 0;

    const unsigned char *a = left, *b = right;
    unsigned char *y = output;
    for (uint32_t r = 0; r < rows; r++) {
        for (uint32_t c = 0; c < cols; c++) {
            /* A 14-bit reduction of signed products fits in 45 bits. */
            int64_t sum = 0;
            for (uint32_t k = 0; k < inner; k++) {
                int16_t x, z;
                memcpy(&x, a + 2 * (r * inner + k), 2);
                memcpy(&z, b + 2 * (k * cols + c), 2);
                sum += x * z;
            }
            if ((d[2] & NBG_MATMUL_RELU_BIT) && sum < 0) sum = 0;
            /* Round the power-of-two scaling directly. Multiplying by
             * a binary32 significand first would overflow for large K. */
            uint64_t magnitude = sum < 0 ? -sum : sum;
            /* |sum| < 2^44. Every shift above 44 rounds to zero. */
            uint32_t shift = 127 - exponent;
            if (shift > 44) shift = 45;
            uint64_t rounded = magnitude >> shift;
            uint64_t remainder = magnitude - (rounded << shift);
            uint64_t unit = UINT64_C(1) << shift;
            if (2 * remainder > unit || (2 * remainder == unit && (rounded & 1))) ++rounded;
            int64_t value = sum < 0 ? -(int64_t)rounded : (int64_t)rounded;
            int16_t code = value < INT16_MIN ? INT16_MIN : value > INT16_MAX ? INT16_MAX : (int16_t)value;
            memcpy(y + 2 * (r * cols + c), &code, 2);
        }
    }
    return 1;
}
