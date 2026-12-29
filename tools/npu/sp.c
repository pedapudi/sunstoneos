/* Matrix arithmetic for the A733. Add/sub run on the stream processor.
 * Fixed-point multiplication uses the neural engine's pointwise mode. */
#include "sp.h"
#include <float.h>
#include <string.h>

_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 &&
               FLT_MAX_EXP == 128, "the NPU arithmetic model requires IEEE binary32");

enum { OUT_FL = 12, MUL_A_FL = 13, MUL_B_FL = 12 };

static uint32_t bits(float f)
{
    uint32_t word;
    memcpy(&word, &f, sizeof(word));
    return word;
}

/* The SP reads three control pairs, then one 64-bit word per cycle.
 * Each load-state packet writes one half of the pair, low word first. */
void sp_pair(uint32_t *p, uint32_t lo, uint32_t hi)
{
    p[0] = 0x08010e5c;
    p[1] = lo;
    p[2] = 0x08010e5d;
    p[3] = hi;
}

/* Each arithmetic unit selects an operation, destination and two sources.
 * The SP register numbers and unit operations follow VX/vx_spinst.h. */
uint32_t sp_unit(uint32_t op, uint32_t dst, uint32_t a, uint32_t b)
{
    return op << 12 | dst << 8 | a << 4 | b;
}

static void add_program(uint32_t *p, int subtract)
{
    enum { IO, A, B, SCALE_A, SCALE_B, OFFSET };
    enum { ADD = 1, MULTIPLY = 1, MULTIPLY_CLAMP = 2, MOVE_IMMEDIATE = 4 };
    enum { INIT = 1, LOOP = 2, DELAY = 3, FLUSH = DELAY * LOOP };
    p[0] = 0x08010e5b;
    p[1] = 0; /* First program slot. */
    sp_pair(p + 2, INIT | LOOP << 16, 1u << 17); /* Interleave A and B. */
    sp_pair(p + 6, DELAY | FLUSH << 8, 0);
    sp_pair(p + 10, 1u << 10, 0); /* Scalar loop control. */

    /* The immediate's high byte occupies the move unit's source fields.
     * Combining the negated input zero points gives -0 + (-0) or -0 - (-0). */
    float bias = subtract ? 0.0f : -0.0f;
    sp_pair(p + 14, 0, sp_unit(MOVE_IMMEDIATE, OFFSET, 0, 0) | (bits(bias) >> 24));

    /* The multiplier consumes alternating inputs. In parallel the adder
     * combines the preceding products, then adds the offset and writes IO. */
    sp_pair(p + 18, sp_unit(MULTIPLY_CLAMP, A, SCALE_A, IO) << 16 | sp_unit(ADD, B, B, A), 0);
    sp_pair(p + 22, sp_unit(MULTIPLY, B, IO, SCALE_B) << 16 | sp_unit(ADD, IO, B, OFFSET), 0);
}

static float power_of_two(int exponent)
{
    uint32_t word = (uint32_t)(127 + exponent) << 23;
    float value;
    memcpy(&value, &word, sizeof value);
    return value;
}

static int descriptor(enum sp_op op, uint32_t rows, uint32_t cols, uint32_t first,
                      uint32_t second, uint32_t d[48], uint32_t prefix[26])
{
    int mul = op == SP_MUL;
    if (!d || !rows || !cols || rows > 8191 || cols > 8191) return 0;
    if (!mul && (!prefix || (op != SP_ADD && op != SP_SUB))) return 0;

    /* Packed single-plane tensors. Each tile dimension has seven bits.
     * The 16-bit engine holds at most 320 elements per tile and reserves
     * image cache in 256-byte units immediately above its 96 KiB workspace. */
    uint32_t x = cols < 127 ? cols : 127;
    uint32_t y = rows < 320 / x ? rows : 320 / x;
    if (y > 127) y = 127;
    uint32_t extent = rows << 19 | cols << 6;
    uint32_t row = cols * 2, plane = row * rows;
    uint32_t high = plane & 0xffff0000u;
    uint32_t no_ring = 0x03ffffffu;
    /* With external tensors, both alignment fields follow the plane size.
     * A 32x17 plane sets them despite its 34-byte rows. A 3x16 plane clears them. */
    uint32_t aligned = plane % 64 == 0;
    memset(d, 0, 48 * sizeof(*d));
    d[0] = 0x80100046; /* 1x1x1 kernel, one kernel per core, flush. */
    d[1] = extent | (mul ? 0u : 5u);
    d[3] = extent | (mul ? 0u : 4u);
    d[4] = y << 25 | x << 18 | 1u << 14 | 1u;
    d[8] = plane << 16 | 0x1001u;
    d[13] = 96u * 1024;
    d[14] = d[13] + ((2 * x * y + 255) & ~255u);
    d[16] = d[32] = plane << 16 | row;
    d[17] = row;
    d[18] = 1u << 28;
    d[19] = no_ring | (aligned ? 3u << 26 : 0);
    d[21] = no_ring;
    d[22] = 1u << 17; /* Depthwise. */
    d[26] = high | high >> 16;
    d[31] = 1u << 15;
    d[33] = aligned;
    d[36] = high;

    /* Only the exponents of the power-of-two multipliers are stored.
     * Word 27 carries bit 7 of each exponent in operand order. */
    d[2] = (first & 31) << 27;
    d[15] = ((first >> 5) & 3) << 28 | (mul ? 0x380000u : 0x200000u);
    d[20] = mul ? 1u << 29 : 0;
    d[23] = (second & 127) << 25;
    d[27] = 0x15000u | (first >> 7) << 30 | (second >> 7) << 31 | (op == SP_SUB ? 1u << 29 : 0);
    d[28] = (mul ? 1u : 3u) << 26;
    d[29] = mul ? bits((float)INT16_MAX * power_of_two((int)first - 127)) : 0x7f800000u;
    d[30] = mul ? bits((float)INT16_MIN * power_of_two((int)first - 127)) : 0xff800000u;
    d[35] = no_ring | (mul ? 17u : 5u) << 26;
    if (!mul) add_program(prefix, op == SP_SUB);
    return 1;
}

/* The scale must be normal and the scaled clamp bounds finite.
 * Mul clamps the first signed input (magnitude <= 2^15). Two halves
 * sum to less than 2^17. */
static int scale_exponent(enum sp_op op, struct sp_fractions f)
{
    if (op == SP_MUL) {
        int64_t shift = (int64_t)f.output - f.left - f.right;
        return shift >= -126 && shift <= 112 ? 127 + (int)shift : 0;
    }
    return (op == SP_ADD || op == SP_SUB) && f.output >= -126 && f.output <= 111 ?
           127 + f.output : 0;
}

int sp_scaled_descriptor(enum sp_op op, uint32_t rows, uint32_t cols, struct sp_fractions f,
                         uint32_t d[48], uint32_t prefix[26])
{
    int exponent = scale_exponent(op, f);
    return exponent && descriptor(op, rows, cols, exponent, op == SP_MUL ? 0 : exponent, d, prefix);
}

static const struct sp_fractions defaults = {MUL_A_FL, MUL_B_FL, OUT_FL};

int sp_descriptor(enum sp_op op, uint32_t rows, uint32_t cols,
                  uint32_t d[48], uint32_t prefix[26])
{
    return sp_scaled_descriptor(op, rows, cols, defaults, d, prefix);
}

/* Keep both scales normal and the sum finite in binary32. The largest
 * half magnitude is below 2^16 and the largest INT16 magnitude is 2^15. */
static int residual_scales(int point, int output)
{
    return output >= -126 && output <= 111 && point >= output - 111 && point <= output + 126;
}

int sp_residual_descriptor(uint32_t rows, uint32_t cols, int point_fraction,
                           int output_fraction, uint32_t point_sram,
                           uint32_t d[48], uint32_t prefix[26])
{
    if (!residual_scales(point_fraction, output_fraction) ||
        !descriptor(SP_ADD, rows, cols, 127 + output_fraction, 127 + output_fraction - point_fraction,
                    d, prefix)) return 0;

    uint32_t plane = rows * cols * 2;
    if (plane % 64 || point_sram % 256 || point_sram < d[14] ||
        point_sram > 512 * 1024 || plane > 512 * 1024 - point_sram) return 0;
    d[13] += point_sram - d[14];
    d[14] = point_sram;
    d[31] |= 12u << 11; /* Read after the transpose. */
    d[33] = plane / 32; /* Second operand ring size in 32-byte units. */
    d[35] = 17u << 26; /* The loader patches the ring end. */
    return 1;
}

int sp_residual_fractions(const uint32_t d[48], int *point_fraction, int *output_fraction)
{
    if (!d || !point_fraction || !output_fraction) return 0;
    int first = d[2] >> 27 | ((d[15] >> 28) & 3) << 5 | ((d[27] >> 30) & 1) << 7;
    int second = d[23] >> 25 | (d[27] >> 31) << 7;
    *output_fraction = first - 127;
    *point_fraction = first - second;
    return residual_scales(*point_fraction, *output_fraction);
}

static int finite_half(uint16_t h)
{
    return (h & 0x7c00) != 0x7c00;
}

/* Rebase the binary16 exponent and widen the fraction. The SP flushes
 * subnormal inputs to zero before scaling, even beside a rounding tie. */
float sp_half(uint16_t h)
{
    if (!(h & 0x7c00)) return 0;
    uint32_t word = (uint32_t)(h & 0x8000) << 16 |
                    ((uint32_t)(h & 0x7fff) + ((127u - 15) << 10)) << 13;
    float f;
    memcpy(&f, &word, sizeof(f));
    return f;
}

/* Saturation and nearest-even conversion to the signed output code. */
int16_t npu_output_code(float code)
{
    if (code >= INT16_MAX) return INT16_MAX;
    if (code <= INT16_MIN) return INT16_MIN;
    float magnitude = code < 0 ? -code : code;
    int q = (int)magnitude;
    float remainder = magnitude - (float)q;
    if (remainder > 0.5f || (remainder == 0.5f && (q & 1))) ++q;
    return (int16_t)(code < 0 ? -q : q);
}

int sp_residual_evaluate(int point_fraction, int output_fraction, int16_t point,
                         uint16_t residual, int16_t *out)
{
    if (!out || !finite_half(residual) || !residual_scales(point_fraction, output_fraction)) return 0;
    float a = sp_half(residual) * power_of_two(output_fraction);
    float b = point * power_of_two(output_fraction - point_fraction);
    *out = npu_output_code(a + b);
    return 1;
}

int sp_scaled_evaluate(enum sp_op op, struct sp_fractions f, uint16_t a, uint16_t b, int16_t *out)
{
    int exponent = scale_exponent(op, f);
    if (!out || !exponent) return 0;
    float scale = power_of_two(exponent - 127);
    if (op == SP_MUL) {
        /* Round the product through binary32 before converting to codes. */
        *out = npu_output_code((float)(int16_t)a * (float)(int16_t)b * scale);
    } else {
        if (!finite_half(a) || !finite_half(b)) return 0;
        *out = npu_output_code((sp_half(a) + (op == SP_SUB ? -sp_half(b) : sp_half(b))) * scale);
    }
    return 1;
}

int sp_evaluate(enum sp_op op, uint16_t a, uint16_t b, int16_t *out)
{
    return sp_scaled_evaluate(op, defaults, a, b, out);
}

int sp_chain_evaluate(enum sp_op first, uint16_t a, uint16_t b, uint16_t c, int16_t *out)
{
    /* The first operation stores a rounded, saturated Q12 intermediate. */
    int16_t intermediate;
    if (!out || (first != SP_MUL && first != SP_ADD) ||
        !sp_evaluate(first, a, b, &intermediate)) return 0;
    if (first == SP_MUL) {
        return sp_residual_evaluate(OUT_FL, OUT_FL, intermediate, c, out);
    }
    return sp_scaled_evaluate(SP_MUL, (struct sp_fractions){MUL_A_FL, OUT_FL, 11}, c, intermediate, out);
}
