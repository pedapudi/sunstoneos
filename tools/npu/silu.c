#include "silu.h"
#include "activation.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

int silu_table(unsigned input_fl, unsigned weight_fl, unsigned pre_fl, unsigned output_fl,
               u32 table[SILU_WORDS])
{
    if (!table || input_fl > 15 || weight_fl > 15 || pre_fl > 15 || output_fl > 15) return 0;
    unsigned accumulator_fl = input_fl + weight_fl;
    double step = 1.0 / (1u << accumulator_fl);
    for (unsigned i = 0; i < 512; ++i) {
        /* Six exponent bits and three fraction bits. Index zero is 2,
         * index 256 wraps from exponent +32 to -31. */
        double x = step * (UINT64_C(1) << (i / 8)) * (1 + (i % 8) * 0.125);
        x *= i < 256 ? 2 : 0x1p-63;
        for (unsigned neg = 0; neg < 2; ++neg) {
            /* Clip the argument before applying SiLU. This also fixes
             * the negative tail at SiLU(-32768 / 2^pre_fl). */
            double limit = (32767.0 + neg) / (1u << pre_fl);
            double a = x < limit ? x : limit;
            /* Round the exponential to binary32 before the quotient.
             * At a=2^-24 this affects the subnormal cutoff below. */
            double e = (float)activation_decay(a);
            float y = (float)((1u << output_fl) * a * (neg ? e : 1) / (1 + e));
            /* The fused table flushes tiny binary32 results before
             * rounding the mantissa. Keep the sign of negative zero. */
            table[i + neg * 512] = (neg << 20) | (y < 0x1p-14f ? 0 : activation_pack(y));
        }
    }
    table[1024] = bits(0x1p-19f);
    memset(table + 1025, 0, (SILU_WORDS - 1025) * sizeof *table);
    return 1;
}

/* Coefficient sections can arrive unaligned in an external graph. */
static u32 entry(const void *table, unsigned i)
{
    u32 word;
    memcpy(&word, (const unsigned char *)table + 4 * i, sizeof word);
    return word;
}

int silu_decode(const void *table, unsigned *accumulator_fl, unsigned *pre_fl, unsigned *output_fl)
{
    if (!table || !accumulator_fl || !pre_fl || !output_fl) return 0;
    if (entry(table, 1024) != bits(0x1p-19f) || entry(table, 1025) || entry(table, 1026)) return 0;
    /* SiLU(x) / -SiLU(-x) = exp(x). The first power of two at which
     * that ratio exceeds 2 is x=1, or 2^accumulator_fl in raw codes. */
    unsigned lo = 0, hi = 30;
    while (lo < hi) {
        unsigned k = (lo + hi) / 2, i = ((k - 1) & 63) * 8;
        float a = activation_unpack(entry(table, i));
        float b = activation_unpack(entry(table, i + 512));
        if (a > -2 * b) hi = k;
        else lo = k + 1;
    }
    unsigned i = ((lo - 1) & 63) * 8;
    /* SiLU(1) - SiLU(-1) = 1. Round this code difference to the
     * nearest power of two to remove the table's quantization error. */
    float one = activation_unpack(entry(table, i)) - activation_unpack(entry(table, i + 512));
    unsigned output = ((bits(one) + (1u << 22)) >> 23) - 127;
    if (output > 15) return 0;
    /* Find the first power of two at which both signed values
     * reach their plateaus. The negative input clips at exactly
     * 2^(accumulator_fl + 15 - pre_fl). An unreachable clip can be
     * replaced by 2^33, just beyond this 64-exponent grid. */
    unsigned acc = lo;
    hi = 33;
    while (lo < hi) {
        unsigned k = (lo + hi) / 2, j = ((k - 1) & 63) * 8;
        if (entry(table, j) == entry(table, 255) &&
            entry(table, j + 512) == entry(table, 767)) hi = k;
        else lo = k + 1;
    }
    unsigned pre = acc + 15 - lo;
    /* A saturated positive entry of 65535 requires a limit above
     * 32767 * 2. Move the clip one exponent further if needed. */
    if (pre + 1 == output && entry(table, 255) == 0xf7fff) --pre;
    if (pre > 15) return 0;
    *accumulator_fl = acc;
    *output_fl = output;
    *pre_fl = pre;
    return 1;
}

int16_t silu_evaluate(const void *table, int64_t accumulator)
{
    if (!accumulator) return 0;
    unsigned side = accumulator < 0 ? 512 : 0;
    uint64_t x = accumulator < 0 ? 0 - (uint64_t)accumulator : (uint64_t)accumulator;
    /* The last grid point at (1 + 7/8) * 2^32 has no successor. */
    if (x >= (UINT64_C(15) << 29)) return npu_output_code(activation_unpack(entry(table, side + 255)));
    /* Truncate the accumulator directly to 16 significant bits.
     * Rounding through binary32 first can carry into the next interval.
     * Three fraction bits select the entry, twelve interpolate. */
    unsigned exponent = 63u - (unsigned)__builtin_clzll(x);
    u32 fraction = ((x << 15) >> exponent) & 0x7fff;
    unsigned i = ((exponent - 1) & 63) * 8 + (fraction >> 12);
    float a = activation_unpack(entry(table, side + i));
    float b = activation_unpack(entry(table, side + ((i + 1) & 511)));
    return npu_output_code(a + (b - a) * ((fraction & 0xfff) * 0x1p-12f));
}
