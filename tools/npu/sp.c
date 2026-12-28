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

int sp_descriptor(enum sp_op op, uint32_t rows, uint32_t cols,
                  uint32_t d[48], uint32_t prefix[26])
{
    int mul = op == SP_MUL;
    if (!d || !rows || !cols || rows > 8191 || cols > 8191) return 0;
    if (!mul && (!prefix || (op != SP_ADD && op != SP_SUB))) return 0;

    /* Packed single-plane tensors. Each tile dimension has seven bits.
     * The 16-bit engine holds at most 320 elements per tile and reserves
     * image cache in 256-byte units immediately above its 96 KiB workspace. */
    uint32_t x = cols < 127 ? cols : 127;
    uint32_t y = rows < 320 / x ? rows : 320 / x;
    if (y > 127) return 0;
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

    /* Both scales are powers of two. Their binary32 exponent is split
     * between the post-shift fields. The SP also scales its second input.
     * Keep the remaining mode bits fixed for this pair of tensor formats. */
    uint32_t exponent = 127 + OUT_FL - (mul ? MUL_A_FL + MUL_B_FL : 0);
    d[2] = (exponent & 31) << 27;
    d[15] = ((exponent >> 5) & 3) << 28 | (mul ? 0x380000u : 0x200000u);
    d[20] = mul ? 1u << 29 : 0;
    d[23] = mul ? 0 : (exponent & 127) << 25;
    d[27] = 0x15000u | (mul ? 0u : 3u << 30) | (op == SP_SUB ? 1u << 29 : 0);
    d[28] = (mul ? 1u : 3u) << 26;
    d[29] = mul ? bits((float)INT16_MAX / (1 << MUL_A_FL)) : 0x7f800000u;
    d[30] = mul ? bits((float)INT16_MIN / (1 << MUL_A_FL)) : 0xff800000u;
    d[35] = no_ring | (mul ? 17u : 5u) << 26;
    if (!mul) add_program(prefix, op == SP_SUB);
    return 1;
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

static int16_t product(int16_t a, int16_t b, unsigned out_fl)
{
    /* Round through binary32. For example, the product of input codes
     * 16385 and 4097 rounds to 8194.5 in Q12 units. */
    return npu_output_code((float)a * (float)b / (1 << (MUL_A_FL + MUL_B_FL - out_fl)));
}

int sp_evaluate(enum sp_op op, uint16_t a, uint16_t b, int16_t *out)
{
    if (!out) return 0;
    if (op == SP_MUL) {
        *out = product((int16_t)a, (int16_t)b, OUT_FL);
    } else {
        if (op != SP_ADD && op != SP_SUB) return 0;
        if (!finite_half(a) || !finite_half(b)) return 0;
        *out = npu_output_code((sp_half(a) + (op == SP_SUB ? -sp_half(b) : sp_half(b))) * (1 << OUT_FL));
    }
    return 1;
}

int sp_chain_evaluate(enum sp_op first, uint16_t a, uint16_t b, uint16_t c, int16_t *out)
{
    /* The first operation stores a rounded, saturated Q12 intermediate. */
    int16_t intermediate;
    if (!out || (first != SP_MUL && first != SP_ADD) ||
        !sp_evaluate(first, a, b, &intermediate)) return 0;
    if (first == SP_MUL) {
        if (!finite_half(c)) return 0;
        *out = npu_output_code(intermediate + sp_half(c) * (1 << OUT_FL));
    } else {
        *out = product((int16_t)c, intermediate, 11);
    }
    return 1;
}
