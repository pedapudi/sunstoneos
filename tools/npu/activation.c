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

/* A table value has one sign bit, five exponent bits and fifteen fraction
 * bits. Round the binary32 magnitude up on ties and flush denormals. */
u32 activation_pack(float x)
{
    u32 word = bits(x);
    u32 sign = (word >> 31) << 20;
    u32 mag = (word & 0x7fffffffu) + 128;
    if (mag < (113u << 23)) return sign;
    if (mag >= (143u << 23)) return sign | 0xf7fff;
    return sign | ((mag >> 8) - (112u << 15));
}

float activation_unpack(u32 value)
{
    if (!(value & 0xfffff)) return 0;
    u32 word = ((value & 0xfffff) << 8) + (112u << 23);
    float x;
    memcpy(&x, &word, sizeof x);
    return value & 0x100000 ? -x : x;
}

/* exp(-x) for x >= 0, without a platform math library. Reduce to [0,1/2]
 * where the degree-14 Taylor remainder is at most 2^-15 / 15!. Beyond
 * 32 even the Q15-scaled exponential is below the table's normal range. */
double activation_decay(double x)
{
    if (x >= 32) return 0;
    unsigned shifts = 0;
    while (x > 0.5) {
        x *= 0.5;
        ++shifts;
    }
    double y = 1;
    for (int i = 14; i; --i) y = 1 - x * y / i;
    while (shifts--) y *= y;
    return y;
}

/* The index starts at 2 and wraps at the exponent sign bit. Tanh uses
 * odd symmetry so both halves store positive arguments. Sigmoid trades
 * one exponent bit for an extra fraction bit. Swish indexes raw codes. */
static void build_table(enum npu_op op, unsigned input_fl, unsigned output_fl, u32 table[ACT_WORDS])
{
    /* Trailing parameters of the signed, sigmoid and odd profiles. */
    table[1024] = bits(op == NPU_TANH ? 0x1p-53f : op == NPU_SIGMOID ? 0x1p-23f : 0x1p-21f);
    table[1025] = op == NPU_TANH ? bits(-1) >> 8 : 0;
    table[1026] = op == NPU_SIGMOID ? bits(8192) >> 8 : table[1025];
    if (op == NPU_RELU) {
        /* Positive arguments already have the result's exponent and
         * fraction. Clamp the reserved exponent and flush denormals. */
        for (u32 i = 0; i < 512; ++i) {
            u32 grid = i ^ 256;
            table[i] = grid < 16 ? 0 : grid >= 31 * 16 ? 0xf7fff : grid << 11;
            table[i + 512] = 1u << 20;
        }
        return;
    }
    unsigned frac = op == NPU_SWISH ? 4 : 5;
    unsigned half = op == NPU_TANH ? 512 : 256;
    for (unsigned i = 0; i < 1024; ++i) {
        unsigned j = (i ^ half) & (2 * half - 1);
        unsigned exponent = j >> frac;
        unsigned step = 1u << frac;
        double x = (double)(1u << exponent) * (step + j % step) /
                   (step * (op == NPU_SIGMOID ? 128 : 32768));
        int neg = i >= 512;
        if (op == NPU_TANH) {
            double e = activation_decay(2 * x);
            table[i] = activation_pack((1 - e) / (1 + e));
        } else if (op == NPU_SIGMOID) {
            double e = activation_decay(x);
            table[i] = activation_pack(32768 * (neg ? e : 1) / (1 + e));
        } else {
            /* Like fused SiLU, round the exponential to binary32 and
             * flush tiny results before packing the fraction. */
            x /= 1u << input_fl;
            double e = (float)activation_decay(x);
            float y = (1u << output_fl) * x * (neg ? e : 1) / (1 + e);
            table[i] = (u32)neg << 20 | (y < 0x1p-14f ? 0 : activation_pack(y));
        }
    }
    if (op == NPU_SWISH) {
        /* The central segment joins the two knots at +/- 2^-15. */
        float span = activation_unpack(table[256]) - activation_unpack(table[768]);
        table[1026] = bits(span * 0x1p14f) >> 8;
    }
}

void activation_table(enum npu_op op, u32 table[ACT_WORDS])
{
    build_table(op, 13, 13, table);
}

/* The transpose and unary pass exchange whole, disjoint SRAM planes.
 * Bypass the image cache and let the loader patch both ring ends. */
static int unary(u32 rows, u32 cols, u32 d[48])
{
    if (!sp_descriptor(SP_MUL, rows, cols, d, NULL)) return 0;
    u32 plane = 2 * rows * cols;
    if (plane % 256 || plane > (512 - 96) * 1024 / 2) return 0;
    d[2] = 31u << 27; /* Unit input scale, exponent 127. */
    d[8] &= ~1u;
    d[13] = d[14] = 0;
    d[18] |= plane / 64;
    d[19] = d[21] = 0;
    d[20] = 3u << 27 | plane / 64;
    d[31] |= 15u << 11;
    d[32] = d[33] = d[36] = 0;
    d[35] = 0x07ffffff;
    return 1;
}

int activation_swish_lower(u32 rows, u32 cols, unsigned input_fl, unsigned output_fl,
                           u32 d[48], u32 table[ACT_WORDS])
{
    if (!table || input_fl > 15 || output_fl > 15 || !unary(rows, cols, d)) return 0;
    d[23] = 2; /* Signed lookup. */
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    build_table(NPU_SWISH, input_fl, output_fl, table);
    return 1;
}

static u32 entry(const void *table, unsigned index)
{
    u32 word;
    memcpy(&word, (const unsigned char *)table + 4 * index, sizeof word);
    return word;
}

int activation_swish_fractions(const void *table, unsigned *input_fl, unsigned *output_fl)
{
    if (!table || !input_fl || !output_fl) return 0;
    u32 profile = entry(table, 1024);
    if ((profile != bits(0x1p-21f) && profile != bits(0x1p-19f)) || entry(table, 1025)) return 0;
    /* The fused grid uses one extra exponent bit for the accumulator,
     * whose fractional bits combine input and weight fractions. */
    int fused = profile == bits(0x1p-19f);
    unsigned step = fused ? 8 : 16;
    /* Swish(x) / -Swish(-x) = exp(x). The first power of two at which
     * the ratio exceeds 2 represents x=1. The exponent grid starts at 2. */
    unsigned lo = 0, hi = fused ? 30 : 15;
    while (lo < hi) {
        unsigned k = (lo + hi) / 2, i = ((k - 1) * step) & 511;
        float a = activation_unpack(entry(table, i));
        float b = activation_unpack(entry(table, i + 512));
        if (a > -2 * b) hi = k;
        else lo = k + 1;
    }
    /* Swish(1) - Swish(-1) = 1. Recover its exponent after removing
     * the table's quantization error by rounding the significand. */
    unsigned i = ((lo - 1) * step) & 511;
    float one = activation_unpack(entry(table, i)) - activation_unpack(entry(table, i + 512));
    unsigned output = ((bits(one) + (1u << 22)) >> 23) - 127;
    if (output > 15) return 0;
    *input_fl = lo;
    *output_fl = output;
    return 1;
}

int activation_half_lower(u32 rows, u32 cols, u32 slot, u32 d[48], u32 p[18])
{
    enum { IO, PRODUCT, SCALE = 3, OFFSET, ADD = 1, CLAMP = 2, DELAY = 3 };
    if (!p || slot > 255 || !unary(rows, cols, d)) return 0;
    d[20] |= 1u << 29;
    d[27] |= slot << 4;
    d[29] = bits(INT16_MAX);
    d[30] = bits(INT16_MIN);
    p[0] = 0x08010e5b;
    p[1] = slot;
    sp_pair(p + 2, 1u << 16, 0); /* One loop cycle. */
    sp_pair(p + 6, DELAY | DELAY << 8, 0);
    sp_pair(p + 10, 1u << 10, 0);
    sp_pair(p + 14, sp_unit(CLAMP, PRODUCT, SCALE, IO) << 16 | sp_unit(ADD, IO, OFFSET, PRODUCT), 0);
    return 1;
}

int activation_residual_lower(u32 rows, u32 cols, int input_fl, int linear2_fl,
                              int sum_fl, u32 cache_base, int store_sram, u32 d[48])
{
    /* A half-scale projection has one extra fractional bit. Both
     * exponent fields stay in the 96..127 bin for these right shifts. */
    int64_t a = (int64_t)input_fl - sum_fl, b = (int64_t)linear2_fl + 1 - sum_fl;
    if (a < 0 || a > 31 || b < 0 || b > 31 ||
        !sp_descriptor(SP_MUL, rows, cols, d, NULL)) return 0;
    u32 plane = 2 * rows * cols, cache = d[14] - d[13];
    if (plane % 256 || cache_base % 256 || cache_base < 96 * 1024 + plane ||
        cache_base > 512 * 1024 - cache ||
        (store_sram && plane > 512 * 1024 - cache_base - cache)) return 0;
    d[2] = (31u - (u32)a) << 27;
    d[13] = cache_base;
    d[14] = cache_base + cache;
    if (store_sram) {
        d[18] |= plane / 64;
        d[19] = 1u << 26;
    }
    d[20] = 1u << 27; /* Pointwise addition. */
    d[23] = (127u - (u32)b) << 25;
    d[29] = bits((float)INT16_MAX / (1u << a));
    d[30] = bits((float)INT16_MIN / (1u << a));
    d[31] |= 8u << 11;
    d[33] = plane / 32;
    d[35] = 17u << 26;
    d[40] = bits(-0.0f);
    return 1;
}

int16_t activation_residual_evaluate(int input_fl, int linear2_fl, int sum_fl,
                                     int16_t input, int16_t linear2)
{
    u32 a = (u32)input_fl - (u32)sum_fl, b = (u32)linear2_fl + 1 - (u32)sum_fl;
    if (a > 31 || b > 31) return 0;
    return npu_output_code((float)input / (1u << a) + (float)linear2 / (1u << b));
}

int activation_evaluate(enum npu_op op, const u32 table[ACT_WORDS], uint16_t input, int16_t *out)
{
    if (op == NPU_RELU) {
        *out = input > INT16_MAX ? 0 : (int16_t)input;
        return 1;
    }
    unsigned neg = input >> 15;
    unsigned mag = input & 0x7fff;
    if (op != NPU_SWISH && mag >= 0x7c00) return 0;
    if (op == NPU_SIGMOID && mag < 0x2000) {
        /* Below 2^-7, interpolate from the midpoint with slope 2^13.
         * Scale the half input by adjusting its binary exponent. */
        unsigned e = mag >> 10;
        float delta = e ? (1024 + mag % 1024) * (1u << e) / 4096.0f : 0;
        *out = npu_output_code(16384 + (neg ? -delta : delta));
        return 1;
    }
    if (op == NPU_SIGMOID && mag >= 0x5c00) {
        *out = neg ? 0 : INT16_MAX;
        return 1;
    }
    if (op == NPU_TANH && mag < 0x400) {
        /* Flush half subnormals as for Add. The simulator reverses zero's sign. */
        *out = neg ? 0 : INT16_MIN;
        return 1;
    }
    unsigned index, rem, step;
    if (op == NPU_SWISH) {
        if (!input) {
            *out = 0;
            return 1;
        }
        u32 word = bits(neg ? 65536 - input : input);
        index = ((word >> 19) & 511) | (neg << 9);
        step = 1u << 19;
        rem = word % step;
    } else {
        index = (mag >> 5) ^ 512;
        if (op == NPU_SIGMOID) index = (index & 511) | (neg << 9);
        step = 32;
        rem = mag % step;
    }
    /* Wrap within each sign's grid. Tanh stores a single unsigned grid. */
    unsigned mask = op == NPU_TANH ? 1023 : 511;
    unsigned next = ((index + 1) & mask) | (index & ~mask);
    float a = activation_unpack(table[index]), b = activation_unpack(table[next]);
    float value = a + (b - a) * ((float)rem / step);
    if (op == NPU_TANH) {
        /* All nonzero results are normal. Round the fraction to ten bits,
         * ties to even, then restore the odd function's sign. */
        u32 word = bits(value);
        u32 half = ((word + 4095 + ((word >> 13) & 1)) >> 13) - (112u << 10);
        *out = (int16_t)(half | (neg << 15));
    } else *out = npu_output_code(value);
    return 1;
}
