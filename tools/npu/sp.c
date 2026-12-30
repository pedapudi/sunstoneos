/* Matrix arithmetic for the A733. Add/sub run on the stream processor.
 * Fixed-point multiplication uses the neural engine's pointwise mode. */
#include "sp.h"
#include "npucc.h"
#include "nbg_pointwise.h"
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

static void packed_plane(uint32_t *d, uint32_t rows, uint32_t cols, uint32_t y, uint32_t x,
                         int fixed, uint32_t first)
{
    uint32_t extent = rows << 19 | cols << 6;
    uint32_t row = cols * 2, plane = row * rows;
    uint32_t high = plane & 0xffff0000u;
    uint32_t no_ring = 0x03ffffffu;
    /* With external tensors, both alignment fields follow the plane size.
     * A 32x17 plane sets them despite its 34-byte rows. A 3x16 plane clears them. */
    uint32_t aligned = plane % 64 == 0;
    memset(d, 0, 48 * sizeof(*d));
    d[0] = 0x80100046; /* 1x1x1 kernel, one kernel per core, flush. */
    d[1] = extent | (fixed ? 0u : 5u);
    d[3] = extent | (fixed ? 0u : 4u);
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
    d[15] = ((first >> 5) & 3) << 28 | (fixed ? 0x380000u : 0x200000u);
    d[20] = fixed ? 1u << 29 : 0;
    d[27] = 0x15000u | (first >> 7) << 30;
    d[29] = fixed ? bits((float)INT16_MAX * power_of_two((int)first - 127)) : 0x7f800000u;
    d[30] = fixed ? bits((float)INT16_MIN * power_of_two((int)first - 127)) : 0xff800000u;
}

static void tiled_plane(uint32_t *d, uint32_t rows, uint32_t cols, int fixed, uint32_t first)
{
    /* Packed single-plane tensors. Each tile dimension has seven bits.
     * The 16-bit engine holds at most 320 elements per tile and reserves
     * image cache in 256-byte units immediately above its 96 KiB workspace. */
    uint32_t x = cols < 127 ? cols : 127;
    uint32_t y = rows < 320 / x ? rows : 320 / x;
    if (y > 127) y = 127;
    packed_plane(d, rows, cols, y, x, fixed, first);
}

void sp_scale_program(uint32_t p[18], uint32_t slot)
{
    enum { IO, PRODUCT, SCALE = 3, OFFSET, ADD = 1, CLAMP = 2, DELAY = 3 };
    p[0] = 0x08010e5b;
    p[1] = slot;
    sp_pair(p + 2, 1u << 16, 0); /* One loop cycle. */
    sp_pair(p + 6, DELAY | DELAY << 8, 0);
    sp_pair(p + 10, 1u << 10, 0);
    sp_pair(p + 14, sp_unit(CLAMP, PRODUCT, SCALE, IO) << 16 | sp_unit(ADD, IO, OFFSET, PRODUCT), 0);
}

/* Scale between fixed codes and a half or affine byte port. The byte
 * load subtracts the raw zero, the store adds a biased zero after rounding. */
int sp_convert(uint32_t rows, uint32_t cols, uint32_t channels, int fraction, int from_fixed,
               const struct npu_affine *q, int sign, uint32_t d[48])
{
    if (fraction < -126 || fraction > 126) return 0;
    float step = power_of_two(-fraction), other = q ? q->scale : 1;
    float gain = from_fixed ? step / other : other / step;
    if (!__builtin_isnormal(gain) || !__builtin_isfinite(gain * (from_fixed ? 32768 : q ? 255 : 65504)))
        return 0;
    uint32_t s = bits(gain);
    tiled_plane(d, rows, cols, from_fixed, s >> 23);
    if (from_fixed) {
        if (!q) d[1] |= 1u << 4;
        d[15] &= ~(1u << 21);
    }
    d[4] += channels - 1;
    d[8] &= ~1u;
    d[13] = d[14] = 0;
    d[20] = 0x38000000;
    d[28] = 1u << 26;
    d[32] = d[33] = d[36] = 0;
    d[35] = 0x07ffffff;
    if (q) {
        uint32_t area = rows * cols;
        uint32_t src = from_fixed ? 2*area : area, dst = from_fixed ? area : 2*area;
        uint32_t x = from_fixed ? 0 : (uint8_t)q->zero, y = from_fixed ? q->zero + 128*sign : 0;
        d[3] = rows << 19 | cols << 6;
        d[1] = d[3] | sign << (from_fixed ? 5 : 3);
        /* The tile already has the exponent. Add the 23 significand bits. */
        d[2] |= (s & 1) << 26;
        d[8] = dst << 16 | 0x1000;
        d[15] |= (s >> 1 & 63) << 22 | x << 2;
        d[16] = src << 16 | (from_fixed ? 2*cols : cols);
        d[17] = (s >> 7) << 24 | (from_fixed ? cols : 2*cols);
        d[19] = 0x03ffffff | (src%64==0) << 26 | (dst%64==0) << 27;
        d[22] |= (s >> 15 & 255) << 18 | y << 8 | x;
        d[26] = (dst & 0xffff0000u) | src >> 16;
        d[29] = bits((from_fixed ? INT16_MAX : 255-128*sign-q->zero) * gain);
        d[30] = bits((from_fixed ? INT16_MIN : -128*sign-q->zero) * gain);
    }
    return 1;
}

static int descriptor(enum sp_op op, uint32_t rows, uint32_t cols, int fixed, uint32_t first,
                      uint32_t second, uint32_t d[48], uint32_t prefix[26])
{
    int mul = op == SP_MUL;
    if (!d || !rows || !cols || rows > 8191 || cols > 8191) return 0;
    if (!mul && (!prefix || (op != SP_ADD && op != SP_SUB))) return 0;

    tiled_plane(d, rows, cols, fixed, first);
    d[23] = (second & 127) << 25;
    d[27] |= (second >> 7) << 31 | (op == SP_SUB ? 1u << 29 : 0);
    d[28] = (mul ? 1u : 3u) << 26;
    d[35] = 0x03ffffffu | (mul ? 17u : 5u) << 26;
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
    return exponent && descriptor(op, rows, cols, op == SP_MUL, exponent, op == SP_MUL ? 0 : exponent, d, prefix);
}

/* Load the repeated operand into V11 once, then stream the other operand.
 * Program size in pairs includes the three control words. One or two
 * 16-lane groups can live in R1 and R2. Longer rows cycle through V11. */
static unsigned row_program(uint32_t *p, enum sp_op op, unsigned width, int load)
{
    enum { IO, A, B, SCALE, OFFSET, V = 11, ADD = 1, MUL = 1, CLAMP = 2, MOVE = 1, SCALAR = 1 << 10 };
    if (load) {
        sp_pair(p, 1 << 16, 0);
        sp_pair(p + 4, 0, 0);
        sp_pair(p + 8, SCALAR | 1 << 4, 0);
        sp_pair(p + 12, sp_unit(CLAMP, V, SCALE, IO) << 16, 0);
        return 4;
    }
    const uint32_t copy = sp_unit(MOVE, B, V, 0);
    const uint32_t sum = sp_unit(ADD, IO, B, A);
    const uint32_t scale = sp_unit(CLAMP, A, SCALE, IO) << 16;
    sp_pair(p + 8, SCALAR, 0);
    if (op == SP_MUL) {
        sp_pair(p + 4, 0, 0);
        if (width > 32) {
            sp_pair(p, 2 << 16, 0);
            sp_pair(p + 12, sp_unit(MUL, IO, V, IO) << 16, sp_unit(MOVE, V, V, 0));
            sp_pair(p + 16, 0, 0);
            return 5;
        }
        int two = width > 16;
        sp_pair(p, (1 + two) << 16 | 3, 0);
        sp_pair(p + 12, 0, two ? sp_unit(MOVE, A, V, 0) : copy);
        sp_pair(p + 16, 0, two ? copy : 0);
        sp_pair(p + 20, 0, 0);
        if (two) sp_pair(p + 24, sp_unit(MUL, IO, A, IO) << 16, 0);
        sp_pair(p + 24 + two * 4, sp_unit(MUL, IO, B, IO) << 16, 0);
        return 7 + two;
    }
    if (width <= 16) {
        sp_pair(p, 1 << 16 | 1, 0);
        sp_pair(p + 4, 3 | 3 << 8, 0);
        sp_pair(p + 12, 0, copy);
        sp_pair(p + 16, scale | sum, 0);
        return 5;
    }
    unsigned cycles = width <= 32 ? 3 : 2;
    sp_pair(p, cycles << 16, 0);
    sp_pair(p + 4, 1 | (cycles + 1) << 8, 0);
    sp_pair(p + 12, scale | sp_unit(ADD, V, OFFSET, V), copy);
    sp_pair(p + 16, sum, 0);
    if (cycles == 3) sp_pair(p + 20, 0, 0);
    return 3 + cycles;
}

unsigned sp_row(enum sp_op op, struct sp_fractions f, unsigned vector, uint32_t width,
                uint32_t rows, uint32_t planes, uint32_t *d, uint32_t *commands)
{
    int exponent = scale_exponent(op, f);
    if (!exponent) return 0;
    unsigned slot = 0;
    for (unsigned pass = 0; pass < 2; ++pass, d += 48) {
        int load = !pass;
        int source = vector ^ pass;
        /* Mul incorporates the entire shift when loading V11. The
         * streaming loop uses the other operand directly, without SCALE. */
        int fl = source ? f.right : f.left;
        int e = !load && op == SP_MUL && fl >= -112 && fl <= 126 ? 127 - fl : exponent;
        uint32_t height = load ? 1 : rows;
        packed_plane(d, height, width, 1, width, op == SP_MUL, e);
        if (!load) d[4] += planes - 1;
        if (load) {
            uint32_t stride = 4 * width;
            d[8] = stride << 16 | 0x1001;
            d[17] = stride;
            d[19] = (d[19] & ~(1u << 27)) | (stride % 64 == 0) << 27;
            d[15] &= ~(1u << 21);
        }
        d[20] = load ? 0x3c000000 : 0x38000000;
        d[27] |= slot << 4 | (load ? 8 : 0) | (op == SP_SUB && source ? 1u << 28 : 0);
        d[28] = 5u << 26;
        d[31] = load ? 0x8000 : 0xf800;
        d[32] = d[33] = d[36] = 0;
        d[35] = 0x07ffffff;
        commands[0] = 0x08010e5b;
        commands[1] = slot;
        unsigned pairs = row_program(commands + 2, op, width, load);
        slot += pairs;
        commands += 2 + 4 * pairs;
        const uint32_t run[] = {0x08010e4c,0x0493e040,0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
        memcpy(commands, run, sizeof run);
        commands += 8;
    }
    return 80 + 16 * slot;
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

int sp_mixed_add(uint32_t rows, uint32_t cols, int point, int output, int rhs,
                 uint32_t d[48], uint32_t prefix[26])
{
    if (!residual_scales(point, output)) return 0;
    int half = 127 + output, fixed = half - point;
    return descriptor(SP_ADD, rows, cols, !rhs, rhs ? half : fixed, rhs ? fixed : half, d, prefix);
}

int sp_residual_descriptor(uint32_t rows, uint32_t cols, int point_fraction,
                           int output_fraction, uint32_t point_sram,
                           uint32_t d[48], uint32_t prefix[26])
{
    if (!sp_mixed_add(rows, cols, point_fraction, output_fraction, 1, d, prefix)) return 0;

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

int sp_first_shift(const uint32_t d[48])
{
    int exponent = d[2] >> 27 | ((d[15] >> 28) & 3) << 5 | ((d[27] >> 30) & 1) << 7;
    return exponent - 127;
}

int sp_residual_fractions(const uint32_t d[48], int *point_fraction, int *output_fraction)
{
    if (!d || !point_fraction || !output_fraction) return 0;
    int second = d[23] >> 25 | (d[27] >> 31) << 7;
    *output_fraction = sp_first_shift(d);
    *point_fraction = *output_fraction + 127 - second;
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

/* The NN residual path accumulates in SE6M15. Carry the discarded
 * fraction as a sticky bit through both adds and the integer write. */
struct fp22 { float value; int sticky; };

static struct fp22 narrow22(double x, int sticky)
{
    /* A byte times a binary32 scale fits exactly in binary64. Truncate
     * directly to 15 fraction bits, avoiding a rounded binary32 step. */
    if (x > NPU_SE6M15_MAX) return (struct fp22){NPU_SE6M15_MAX, 1};
    if (x < -NPU_SE6M15_MAX) return (struct fp22){-NPU_SE6M15_MAX, 1};
    if (x > -0x1p-30 && x < 0x1p-30) return (struct fp22){0, sticky || x != 0};
    uint64_t bits;
    memcpy(&bits, &x, sizeof bits);
    const uint64_t discarded = (UINT64_C(1) << (52-15)) - 1;
    sticky |= (bits & discarded) != 0;
    bits &= ~discarded;
    memcpy(&x, &bits, sizeof bits);
    return (struct fp22){(float)x, sticky};
}

static struct fp22 sum22(struct fp22 a, struct fp22 b)
{
    /* Subtraction borrows the last retained bit of an inexact
     * subtrahend. One SE6M15 step is 256 binary32 encodings. */
    if (__builtin_fabsf(a.value) < __builtin_fabsf(b.value)) {
        struct fp22 t = a;
        a = b;
        b = t;
    }
    if (a.value == -b.value && a.sticky == b.sticky) return (struct fp22){0};
    if (a.value * b.value < 0 && a.value != -b.value && b.sticky) {
        uint32_t bits;
        memcpy(&bits, &b.value, 4);
        bits += 256;
        memcpy(&b.value, &bits, 4);
    }
    return narrow22((double)a.value + b.value, a.sticky || b.sticky);
}

int npu_residual_code(double left, double right, float correction)
{
    struct fp22 total = sum22(narrow22(left, 0), narrow22(right, 0));
    total = sum22(total, (struct fp22){-correction, 0});
    int n = npu_output_code(total.value);
    /* A sticky half-way value lies beyond the tie in magnitude. */
    if (total.sticky && total.value - n == .5f && n >= 0) ++n;
    if (total.sticky && total.value - n == -.5f && n <= 0) --n;
    return n;
}

void npu_add_image(const uint32_t d[48], const uint8_t *x, const uint8_t *skip,
                   uint8_t *y, unsigned count)
{
    uint32_t a = nbg_add_left(d), b = nbg_add_right(d);
    float left, right, high, low;
    memcpy(&left, &a, 4);
    memcpy(&right, &b, 4);
    memcpy(&high, d + 29, 4);
    memcpy(&low, d + 30, 4);
    float correction = (d[40] ? 1 : -1) * sp_half((d[36] & 65535) << 1);
    int mask = d[1] & 8 ? 128 : 0;
    int iz = (d[22] & 255) ^ mask, oz = d[22] >> 8 & 255;
    for (unsigned i = 0; i < count; ++i) {
        double term = ((x[i] ^ mask) - iz) * (double)left;
        if (term < low) term = low;
        if (term > high) term = high;
        int value = npu_residual_code(term, ((skip[i] ^ mask) - mask) * (double)right, correction) + oz;
        y[i] = (value < 0 ? 0 : value > 255 ? 255 : value) ^ mask;
    }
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

int sp_half_sum(enum sp_op op, uint16_t a, uint16_t b, int16_t *out)
{
    if (!out || (op != SP_ADD && op != SP_SUB) || !finite_half(a) || !finite_half(b)) return 0;
    float sum = sp_half(a) + (op == SP_SUB ? -sp_half(b) : sp_half(b));
    /* sp_half drops the sign of flushed inputs. Only Add's -0 offset
     * preserves -0 when both operands are negative zeros. */
    if (op == SP_ADD && (a & b & 0x8000) && sum == 0) sum = -0.0f;
    *out = (int16_t)sp_narrow(sum);
    return 1;
}

uint16_t sp_narrow(float sum)
{
    /* Round to nearest even. Preserve the sign on flush and overflow. */
    uint32_t word = bits(sum), mag = word & 0x7fffffffu;
    mag = (mag + 4095 + ((mag >> 13) & 1)) >> 13;
    mag = mag < (113u << 10) ? 0 : mag >= (143u << 10) ? 0x7c00 : mag - (112u << 10);
    return (uint16_t)(mag | (word >> 31) << 15);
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
