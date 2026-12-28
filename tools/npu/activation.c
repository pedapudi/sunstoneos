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
 * one exponent bit for an extra fraction bit. Swish uses Q13 code units. */
void activation_table(enum npu_op op, u32 table[ACT_WORDS])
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
        } else {
            double e = activation_decay(op == NPU_SWISH ? x / 8192 : x);
            double sigmoid = (neg ? e : 1) / (1 + e);
            table[i] = activation_pack(sigmoid * (op == NPU_SIGMOID ? 32768 : neg ? -x : x));
        }
    }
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
