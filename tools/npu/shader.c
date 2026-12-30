#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* The 128-bit ALU layout, split opcode and operand fields follow Mesa
 * src/etnaviv/isa/etnaviv.xml. The lane converter and image mode fields
 * are inferred for this target. */
enum { ADD = 1, MAD = 2, MUL = 3, MOV = 9, RCP = 12, RSQ = 13, SELECT = 15, SET = 16,
       EXP2 = 0x11, LOG2 = 0x12, SQRT = 0x21, SIN = 0x22, FLOOR = 0x25, CEIL = 0x26, F2IRND = 0x2f,
       OR = 0x5c, DIV = 0x64,
       LANES = 0x45, CONVERT = 0x72,
       IMAGE_LOAD = 0x79, IMAGE_STORE = 0x7a };
enum { TEMP = 0, UNIFORM = 2, CONTROL = 4, IMMEDIATE = 7 };
enum { XYZW = 0xe4, XYYY = 0x54, XZZZ = 0xa8, ZZZZ = 0xaa, F32 = 0, I32 = 1, F16 = 4, I16 = 5, U8 = 7 };
/* Uniform vector indices. Exp inserts a scale before the lane maps. */
enum { INPUT = 0, OUTPUT = 2, SCALE = 4, UNPACK_LOW = 4, UNPACK_HIGH = 8,
       PACK = 13, UNIFORMS = 17 };
enum { LOG2_E = 0x3fb8aa3b, LN_2 = 0x3f317218, INV_PI = 0x3ea2f983 };

u32 shader_code_bytes(enum shader_op op)
{
    u32 count = op == SHADER_FLOOR ? 13 : op == SHADER_REFERENCE_EXP ? 21 : op == SHADER_REFERENCE_SIN ? 25 :
                op == SHADER_EXP ? 45 : op == SHADER_SIN ? 53 : 0;
    return count * 16;
}

u32 shader_program_words(enum shader_op op)
{
    return ((shader_code_bytes(op) + 255) / 256) * 64;
}

u32 shader_state_bytes(enum shader_op op)
{
    if (!shader_code_bytes(op)) return 0;
    /* A scalar packet adds two words. Each polynomial adds three vec4 packets. */
    return (6 + 6 * UNIFORMS + 8 + 74 + 2 * (op != SHADER_FLOOR) +
            3 * 6 * (op == SHADER_EXP || op == SHADER_SIN)) * 4;
}

u32 shader_patch_program(enum shader_op op)
{
    /* The program pointer follows the first five words of dispatch. */
    u32 bytes = shader_state_bytes(op);
    return bytes ? bytes - (74 - 5) * 4 : 0;
}

void shader_instruction(u32 *p, u32 op, u32 type, u32 dst, u32 mask)
{
    p[0] = (op & 63) | mask << 23;
    if (dst != UINT32_MAX) p[0] |= 1u << 12 | dst << 16;
    p[1] = (op == CONVERT ? 2u : 4u) | (type >> 2) << 21; /* nearest-even conversion */
    p[2] = (op >> 6) << 16 | (type & 3) << 30;
    p[3] = 0;
}

void shader_source(u32 *p, unsigned slot, u32 group, u32 reg, u32 swizzle)
{
    if (slot == 0) {
        p[1] |= 1u << 11 | reg << 12 | swizzle << 22;
        p[2] |= group << 3;
    } else if (slot == 1) {
        p[2] |= 1u << 6 | reg << 7 | swizzle << 17;
        p[3] |= group;
    } else {
        p[3] |= 1u << 3 | reg << 4 | swizzle << 14 | group << 28;
    }
}

static void transfer(u32 *p, int store, u32 port, u32 reg, u32 type, u32 count, u32 coordinates)
{
    shader_instruction(p, store ? IMAGE_STORE : IMAGE_LOAD, type,
                       store ? UINT32_MAX : reg, type == F32 ? 15 : type == I32 ? 1 : 0);
    if (type == F32 || type == I32) p[1] = 1u << 10; /* Scalar 32-bit image transfer. */
    else p[0] |= (count - 1) << 27 | (store ? 1u << 11 : 0);
    shader_source(p, 0, UNIFORM, port, XYZW);
    shader_source(p, 1, TEMP, 0, coordinates); /* dispatch coordinates */
    if (store) shader_source(p, 2, TEMP, reg, XYZW);
    else {
        shader_source(p, 2, IMMEDIATE, 0, 0);
        p[3] |= 2u << 25; /* signed zero */
    }
}

/* A masked integer word store can leave RAM untouched on the A733.
 * Transfer raw words through the same layout as binary32. */
static u32 cast_type(unsigned format)
{
    unsigned bytes = expression_cell(format);
    return bytes == 1 ? U8 : bytes == 2 ? I16 : F32;
}

static void image(u32 *p, int store, u32 port, u32 reg, unsigned format, u32 coordinates)
{
    transfer(p, store, port, reg, cast_type(format), format == EX_F16 ? 8 : 1, coordinates);
}

static void lanes(u32 *p, u32 dst, u32 control, u32 low, u32 high)
{
    int pack = low != high;
    shader_instruction(p, LANES, pack ? F16 : F32, dst, 0);
    p[0] |= (pack ? 23u : 19u) << 27 | (pack ? 3u : 2u) << 13;
    if (pack) p[0] |= 1u << 11;
    p[1] |= 1u << 5;
    shader_source(p, 0, TEMP, low, 0);
    shader_source(p, 1, TEMP, high, XYZW);
    shader_source(p, 2, CONTROL, control, XYZW);
}

static void scalar(u32 *p, unsigned slot, u32 word)
{
    shader_source(p, slot, UNIFORM, word / 4, 0x55 * (word % 4));
}

static void affine(u32 *p, u32 dst, u32 src, u32 scale, u32 offset)
{
    shader_instruction(p, MAD, F32, dst, 15);
    shader_source(p, 0, TEMP, src, XYZW);
    scalar(p, 1, scale);
    scalar(p, 2, offset);
}

/* Bias removal, biased constant term, binary32 1/k! for k=1..8,
 * and ln(2) split after 20 bits so n times its head is exact for
 * every n contributing a normal half result (-14 through 16). */
enum { COEFF = (UNIFORMS + 1) * 4 };
static const u32 exp_coeff[12] = {
    0x45fff800, 0x46000000, 0x3f800000, 0x3f000000,
    0x3e2aaaab, 0x3d2aaaab, 0x3c088889, 0x3ab60b61,
    0x39500d01, 0x37d00d01, 0x3f317210, 0x34fefa3a
};

/* Split pi by rounding each successive remainder to nine significant
 * bits, then the last to binary32. The middle six words are the odd
 * Taylor coefficients -1/3!, ... 1/13! in radians. */
static const u32 sin_coeff[12] = {
    0x40490000, 0x3a7d8000, 0x3f000000, 0xc0000000,
    0xbe2aaaab, 0x3c088889, 0xb9500d01, 0x3638ef1d,
    0xb2d7322b, 0x2f309231, 0x35288000, 0x2f05a309
};

/* Vector arithmetic for both polynomials. Operands are temporaries,
 * broadcast uniform words (16 or higher, above the temporary register
 * range) or zero for an unused slot. */
static u32 *vector(u32 *p, u32 op, u32 dst, int a, int b, int c)
{
    const int arg[] = {a, b, c};
    const unsigned neg[] = {30, 25, 22};
    shader_instruction(p, op & 63, F32, dst, 15);
    p[0] |= op & ~63u; /* Optional condition in the opcode word. */
    for (unsigned i = 0; i < 3; ++i) {
        int x = arg[i];
        if (!x) continue;
        if (x < 0) { x = -x; p[1+i] |= 1u << neg[i]; }
        if (x >= 16) scalar(p, i, x);
        else shader_source(p, i, TEMP, x, XYZW);
    }
    return p + 4;
}

static u32 *horner(u32 *p, int dst, int x, int first, int last)
{
    int acc = last;
    for (int k = last - 1; k >= first; --k) {
        p = vector(p, MAD, dst, x, acc, k);
        acc = dst;
    }
    return p;
}

static u32 *sin_poly(u32 *p, int r)
{
    enum { half = COEFF + 2, minus_two, nz = 11u << 6, n = 4, odd = 5 };
    const int dst = r + 1;
    /* Only use x/pi to choose n. For a finite half |n| <= 20851,
     * so each of the first three products is exact in binary32.
     * Subtract from x itself to retain small distances to n*pi. */
    shader_instruction(p, MUL, F32, n, 15);
    shader_source(p, 0, TEMP, r, XYZW);
    scalar(p, 1, UNIFORMS * 4 + 2);
    p = vector(p + 4, ADD, n, n, 0, half);
    p = vector(p, FLOOR, n, 0, 0, n);
    p = vector(p, MAD, r, -n, COEFF, r);
    p = vector(p, MAD, r, -n, COEFF + 1, r);
    p = vector(p, MAD, r, -n, COEFF + 10, r);
    p = vector(p, MAD, r, -n, COEFF + 11, r);
    p = vector(p, MUL, odd, n, half, 0);
    p = vector(p, FLOOR, odd, 0, 0, odd);
    p = vector(p, MAD, odd, odd, minus_two, n);
    /* sin(r) = r + r^3 P(r^2). Allowing 0.006 radians for
     * quotient rounding, the Taylor error is below 1.58^15/15!. */
    p = vector(p, MUL, n, r, r, 0);
    p = horner(p, dst, n, COEFF + 4, COEFF + 9);
    p = vector(p, MUL, n, n, r, 0);
    p = vector(p, MUL, dst, n, dst, 0);
    /* Round to odd before narrowing. A nonzero binary input cannot
     * have an exact binary sine. Truncate and set the sticky bit to
     * keep the result on its side of a binary16 midpoint. At zero
     * the low bit disappears when the output flushes subnormals. */
    p = vector(p, ADD, dst, r, 0, dst);
    p[-3] |= 1;
    shader_instruction(p, OR, I32, dst, 15);
    shader_source(p, 0, TEMP, dst, XYZW);
    shader_source(p, 2, IMMEDIATE, 1, 0);
    p[3] |= 2u << 25;
    return vector(p + 4, SELECT | nz, dst, odd, -dst, dst);
}

/* Use x log2(e) only to choose n. Reduce the original input by
 * n ln(2) so bits lost in scaling cannot alter the residual. */
static u32 *exp_poly(u32 *p, int src)
{
    int n = src + 1;
    affine(p, n, src, SCALE * 4, SCALE * 4 + 2);
    p = vector(p + 4, FLOOR, n, 0, 0, n);
    p = vector(p, MAD, src, -n, COEFF + 10, src);
    p = vector(p, MAD, src, -n, COEFF + 11, src);
    for (u32 i = 0; i < 4; ++i, p += 4) {
        shader_instruction(p, EXP2, F32, n, 1u << i);
        shader_source(p, 2, TEMP, n, i * 0x55);
    }
    /* Round exp(d) directly to half precision. Around 8192 the two
     * binary32 spacings equal the half spacings around 1. Subtract
     * the bias exactly, then scale by an integer power of two. */
    p = horner(p, 4, src, COEFF + 1, COEFF + 9);
    p = vector(p, ADD, 4, 4, 0, -COEFF);
    return vector(p, MUL, n, n, 4, 0);
}

/* Base-2 exponential takes x log2(e). The two-component SIN takes
 * x/pi and returns two factors per lane (Mesa etnaviv_nir.c).
 * Multiply even and odd components into each pair of output lanes. */
static u32 *transcendental(u32 *p, u32 src, enum shader_op op)
{
    if (op == SHADER_SIN) return sin_poly(p, src);
    int sine = op == SHADER_REFERENCE_SIN;
    shader_instruction(p, MUL, F32, src, 15);
    shader_source(p, 0, TEMP, src, XYZW);
    scalar(p, 1, sine ? UNIFORMS * 4 + 2 : SCALE * 4);
    p += 4;
    for (u32 i = 0; i < 4; ++i) {
        u32 tmp = sine && i >= 2 ? 4 : src + 1;
        shader_instruction(p, sine ? SIN : EXP2, F32, tmp, sine ? 3u << (2 * (i % 2)) : 1u << i);
        if (sine) p[1] |= 1; /* round toward zero */
        shader_source(p, 2, TEMP, src, i * 0x55);
        p += 4;
        if (sine && i % 2) {
            shader_instruction(p, MUL, F32, src + 1, 3u << (i - 1));
            shader_source(p, 0, TEMP, tmp, i == 1 ? 0xa8 : 0x80);
            shader_source(p, 1, TEMP, tmp, i == 1 ? 0xfd : 0xd5);
            p += 4;
        }
    }
    return p;
}

void shader_convert_half(u32 *p, u32 r)
{
    shader_instruction(p, CONVERT, F16, r, 15);
    shader_source(p, 0, TEMP, r, XYZW);
    shader_source(p, 1, IMMEDIATE, 0, 0);
    p[2] |= 4u << 27; /* unsigned zero */
}

static void program(enum shader_op op, u32 *p, u32 scale)
{
    /* Load eight half codes into t1. Extract the low four into t2
     * before reusing t1 for the high four. The in-place Floor keeps
     * that order. The scalar instructions instead write t3 and t2,
     * so we can reclaim t1 for the low result at the output scale. */
    u32 extra = op == SHADER_REFERENCE_EXP || op == SHADER_EXP;
    image(p, 0, INPUT, 1, EX_F16, XYYY);
    lanes(p + 4, 2, UNPACK_LOW + extra, 1, 1);
    lanes(p + 8, 1, UNPACK_HIGH + extra, 1, 1);
    p += 12;
    if (op != SHADER_EXP) {
        affine(p, 2, 2, scale, scale + 1);
        affine(p + 4, 1, 1, scale, scale + 1);
        p += 8;
    }
    for (u32 r = 2; r; --r) {
        if (op == SHADER_FLOOR) {
            shader_instruction(p, FLOOR, F32, r, 15);
            shader_source(p, 2, TEMP, r, XYZW);
            p += 4;
        } else if (op == SHADER_EXP) p = exp_poly(p, r);
        else p = transcendental(p, r, op);
    }
    u32 low = op == SHADER_FLOOR ? 2 : 1, high = 3 - low;
    u32 offset = extra ? PACK * 4 : scale + 3;
    affine(p, low, op == SHADER_FLOOR ? 2 : 3, scale + 2, offset);
    affine(p + 4, high, op == SHADER_FLOOR ? 1 : 2, scale + 2, offset);
    p += 8;
    for (u32 i = 0; i < 2; ++i, p += 4) {
        u32 r = i ? high : low;
        shader_convert_half(p, r);
    }
    lanes(p, 1, PACK + extra, low, high);
    image(p + 4, 1, OUTPUT, 1, EX_F16, XYYY);
}

/* Each lane selects one half and multiplies it by binary16 one.
 * Widening uses alternating slots. Packing picks the low half of each
 * converted word, switching source vectors after four lanes. */
void shader_half_mapping(u32 *m, u32 start, int pack)
{
    m[7] = 1u << 8;
    for (u32 lane = 0; lane < (pack ? 8u : 4u); ++lane) {
        u32 slot = pack ? lane : 2 * lane;
        m[0] |= 1u << (4 * slot);
        if (pack && lane >= 4) m[1] |= 1u << (4 * slot);
        m[2 + slot / 4] |= (pack ? 2 * (lane % 4) : start + lane) << (8 * (slot % 4));
        m[4] |= 2u << (4 * slot);
        m[8 + slot] = 0x3c00;
    }
}

/* One scalar per thread. Treat floating inputs as raw words. The EVIS
 * half lane converter flushes subnormals and saturates overflow. */
enum { I2F = 0x2d, F2I = 0x2e, LSHIFT = 0x59, RSHIFT = 0x5a, AND = 0x5d, U32 = 6 };
enum { GT = 1, LT = 2, GE = 3, EQ = 5, NE = 6 };
enum { ZERO = 16, ONE, SHIFT, SIGN_SHIFT, H_SIGN, H_MAG, H_MIN, H_INF,
       F_SIGN, F_MAG, F_MIN, F_INF, BIAS, NEG_BIAS, ROUND_BIAS,
       HALF, H_NAN, F_NAN, OVERFLOW, BYTE_MASK, H_ONE, F_ONE };
static const u32 cast_constants[24] = {
    0, 1, 13, 16, 0x8000, 0x7fff, 0x400, 0x7c00,
    0x80000000, 0x7fffffff, 0x38800000, 0x7f800000,
    0x38000000, 0xb8000000, 0xc8000fff,
    0x3f000000, 0x7e00, 0x7fc00000, 0x477ff000, 0xff, 0x3c00, 0x3f800000, 0, 0
};

static u32 *cast_op(u32 *p, u32 op, u32 type, u32 dst, u32 a, u32 b, u32 c)
{
    const u32 arg[] = {a,b,c};
    shader_instruction(p, op, type, dst, 1);
    for (u32 i = 0; i < 3; ++i) {
        u32 x = arg[i];
        if (x >= ZERO) scalar(p, i, x);
        else if (x) shader_source(p, i, TEMP, x, 0);
    }
    return p + 4;
}

static u32 *cast_when(u32 *p, u32 cond, u32 dst, u32 a, u32 b, u32 value)
{
    cast_op(p, MOV, U32, dst, a, b, value);
    p[0] |= cond << 6;
    return p + 4;
}

/* Every integer ALU operand occupies one 32-bit lane. Extend narrow
 * loads and wrapped intermediates before their next use. The store
 * itself keeps just the low byte or halfword. */
static unsigned extensions(unsigned format)
{
    return expression_integer(format) && format != EX_BOOL && expression_cell(format) < 4
           ? 1 + expression_signed(format) : 0;
}

static void literal(u32 *p, u32 value)
{
    shader_source(p, 2, IMMEDIATE, value & 511, value >> 9);
    p[3] |= 4u << 25;
}

static u32 *extend(u32 *p, unsigned format, u32 dst)
{
    unsigned bits = 8 * expression_cell(format);
    if (expression_signed(format)) {
        p = cast_op(p, LSHIFT, U32, dst, dst, 0, 0);
        literal(p-4, 32-bits);
        p = cast_op(p, RSHIFT, I32, dst, dst, 0, 0);
        literal(p-4, 32-bits);
    } else {
        p = cast_op(p, AND, U32, dst, dst, 0, 0);
        literal(p-4, (1u << bits)-1);
    }
    return p;
}

static u32 *word_io(u32 *p, u32 port, u32 reg, int store, u32 addr, u32 swizzle)
{
    enum { LOAD = 0x34, STORE = 0x35 };
    shader_instruction(p, store ? STORE : LOAD, F32, store ? UINT32_MAX : reg, 15);
    p[1] = 1u << 10;
    shader_source(p, 0, UNIFORM, port, XYZW);
    shader_source(p, 1, TEMP, addr, swizzle);
    if (store) shader_source(p, 2, TEMP, reg, XYZW);
    else {
        shader_source(p, 2, IMMEDIATE, 0, 0);
        p[3] |= 4u << 25;
    }
    return p + 4;
}

static u32 *advance_word(u32 *p, u32 reg)
{
    shader_instruction(p, ADD, I32, reg, 4);
    shader_source(p, 0, TEMP, reg, ZZZZ);
    shader_source(p, 2, IMMEDIATE, 4, 0);
    p[3] |= 2u << 25;
    return p + 4;
}

/* A flat operation with a wide output can exceed the coordinate range.
 * Keep descriptors at the logical depth. Round the launch pitch to
 * whole groups so padding occurs only at the end of the last row. */
static void wide_grid(u32 *width, u32 *rows)
{
    if (*width <= 65536) return;
    *rows = (*width + 65535) / 65536;
    *width = 4 * ((*width - 1) / *rows / 4 + 1);
}

/* Each 64-bit integer is a plane of two raw words. For a split launch
 * compare t3.x = y*pitch+x to the output depth. For ordinary rows,
 * including broadcast coefficients, guard x against each row's width. */
enum { WIDE_START_WORDS = 12 };
static void wide_start(u32 *p, u32 pitch, u32 output, u32 width, u32 instructions)
{
    int split = width > 65536;
    u32 *guard = split ? p+4 : p, *index = split ? p : p+4;
    shader_instruction(index, 0x4c, I32, 3, 1);
    shader_source(index, 0, TEMP, 0, 0x55);
    scalar(index, 1, pitch);
    shader_source(index, 2, TEMP, 0, 0);
    shader_instruction(guard, 0x16, I32, UINT32_MAX, 0);
    guard[0] |= GE << 6;
    shader_source(guard, 0, TEMP, split ? 3 : 0, 0);
    scalar(guard, 1, split ? 4*output+5 : pitch);
    guard[3] |= instructions << 7;
    shader_instruction(p+8, MOV, I32, 3, 2);
    literal(p+8, 0);
}

static u32 *wide_io(u32 *p, u32 port, u32 lo, u32 hi, int store, u32 period)
{
    shader_instruction(p, 0x4c, I32, 3, 4);
    if (period) shader_source(p, 0, TEMP, 0, period == 1 ? ZZZZ : 0);
    else shader_source(p, 0, TEMP, 3, 0);
    scalar(p, 1, 4*port+4);
    scalar(p, 2, 4*port);
    p = word_io(p+4, port, lo, store, 3, 0xa5); /* yyzz */
    return word_io(advance_word(p, 3), port, hi, store, 3, 0xa5);
}

u32 shader_cast_program(unsigned src, unsigned dst, u32 width, u32 code[CAST_WORDS])
{
    /* All integers in binary16 range fit binary32. */
    u32 *p = code;
    int boolean = src == EX_BOOL || dst == EX_BOOL;
    int wide = expression_wide(src) || expression_wide(dst);
    if (wide) p += WIDE_START_WORDS;
    if (expression_wide(src)) {
        p = wide_io(p, INPUT, 1, 2, 0, 0);
        if (boolean) p = cast_op(p, OR, U32, 1, 1, 0, 2);
    } else if (wide && width > 65536) {
        /* Explicit address load for a split wide-output launch. */
        u32 type = cast_type(src);
        shader_instruction(p, 0x4c, I32, 3, 4);
        shader_source(p, 0, TEMP, 3, 0);
        scalar(p, 1, 4*INPUT+4);
        scalar(p, 2, 4*INPUT);
        if (type == F32) p = word_io(p+4, INPUT, 1, 0, 3, 0xa5);
        else {
            p += 4;
            shader_instruction(p, 0x34, type, 1, 0);
            shader_source(p, 0, UNIFORM, INPUT, XYZW);
            shader_source(p, 1, TEMP, 3, 0xa5);
            literal(p, 0);
            p += 4;
        }
    } else {
        transfer(p, 0, INPUT, 1, cast_type(src), 1, XYYY);
        p += 4;
    }
    if (extensions(src)) p = extend(p, src, 1);
    if (src == EX_BF16) p = cast_op(p, LSHIFT, U32, 1, 1, 0, SIGN_SHIFT);
    if (boolean) {
        /* Packed loads define just the low byte. For floats discard
         * the sign bit so both zeros are false and subnormals are true. */
        u32 mask = src == EX_BOOL ? BYTE_MASK : src == EX_F16 ? H_MAG : F_MAG;
        u32 one = dst == EX_F32 || dst == EX_BF16 ? F_ONE : dst == EX_F16 ? H_ONE : ONE;
        if (src == EX_BOOL || !expression_integer(src)) p = cast_op(p, AND, U32, 1, 1, 0, mask);
        p = cast_op(p, MOV, U32, 2, 0, 0, ZERO);
        p = cast_when(p, NE, 2, 1, ZERO, one);
        if (dst == EX_BF16) p = cast_op(p, RSHIFT, U32, 2, 2, 0, SIGN_SHIFT);
    } else if (!expression_integer(src) || !expression_integer(dst)) {
        if (src == EX_F16) {
            /* Align the fraction, then rebase the exponent. For exponent
             * zero remove the artificial 2^-15 and double since the
             * subnormal exponent is -14. */
            p = cast_op(p, AND, U32, 2, 1, 0, H_MAG);
            p = cast_op(p, AND, U32, 3, 1, 0, H_SIGN);
            p = cast_op(p, LSHIFT, U32, 3, 3, 0, SIGN_SHIFT);
            p = cast_op(p, LSHIFT, U32, 1, 2, 0, SHIFT);
            p = cast_op(p, ADD, U32, 1, 1, 0, BIAS);
            p = cast_op(p, ADD, F32, 4, 1, 0, NEG_BIAS);
            p = cast_op(p, ADD, F32, 4, 4, 0, 4);
            p = cast_when(p, LT, 1, 2, H_MIN, 4);
            p = cast_when(p, GE, 1, 2, H_INF, F_INF);
            p = cast_when(p, GT, 1, 2, H_INF, F_NAN);
            p = cast_op(p, OR, U32, 1, 1, 0, 3);
        } else if (expression_integer(src))
            p = cast_op(p, I2F, src == EX_U32 ? U32 : I32, 1, 1, 0, 0);
        if (dst == EX_F16) {
            /* ROUND_BIAS combines the exponent adjustment -(112<<23)
             * with 4095. Add the retained LSB before dropping 13 bits.
             * For half subnormals 0.5 + |x| rounds at a 2^-24 ULP and
             * leaves the significand in the low half of the result. */
            p = cast_op(p, AND, U32, 2, 1, 0, F_MAG);
            p = cast_op(p, AND, U32, 3, 1, 0, F_SIGN);
            p = cast_op(p, RSHIFT, U32, 3, 3, 0, SIGN_SHIFT);
            p = cast_op(p, RSHIFT, U32, 1, 2, 0, SHIFT);
            p = cast_op(p, AND, U32, 1, 1, 0, ONE);
            p = cast_op(p, ADD, U32, 1, 1, 0, ROUND_BIAS);
            p = cast_op(p, ADD, U32, 1, 1, 0, 2);
            p = cast_op(p, RSHIFT, U32, 1, 1, 0, SHIFT);
            p = cast_op(p, ADD, F32, 4, 2, 0, HALF);
            p = cast_when(p, LT, 1, 2, F_MIN, 4);
            p = cast_when(p, GE, 1, 2, OVERFLOW, H_INF);
            p = cast_when(p, GT, 1, 2, F_INF, H_NAN);
            p = cast_op(p, OR, U32, 1, 1, 0, 3);
        } else if (dst == EX_BF16) {
            /* Add 0x7fff plus the retained LSB so halfway rounds to even.
             * Replace NaNs first so discarding payload bits cannot yield infinity. */
            p = cast_op(p, AND, U32, 2, 1, 0, F_MAG);
            p = cast_op(p, AND, U32, 3, 1, 0, F_SIGN);
            p = cast_op(p, OR, U32, 3, 3, 0, F_NAN);
            p = cast_when(p, GT, 1, 2, F_INF, 3);
            p = cast_op(p, RSHIFT, U32, 2, 1, 0, SIGN_SHIFT);
            p = cast_op(p, AND, U32, 2, 2, 0, ONE);
            p = cast_op(p, ADD, U32, 2, 2, 0, H_MAG);
            p = cast_op(p, ADD, U32, 1, 1, 0, 2);
            p = cast_op(p, RSHIFT, U32, 1, 1, 0, SIGN_SHIFT);
        } else if (expression_integer(dst))
            p = cast_op(p, F2I, dst == EX_U32 ? U32 : I32, 1, 1, 0, 0);
    }
    if (expression_wide(dst)) {
        if (!expression_wide(src)) {
            if (expression_signed(src)) {
                p = cast_op(p, RSHIFT, I32, 2, 1, 0, 0);
                literal(p-4, 31);
            } else p = cast_op(p, MOV, U32, boolean ? 1 : 2, 0, 0, ZERO);
        }
        p = wide_io(p, OUTPUT, boolean ? 2 : 1, boolean ? 1 : 2, 1, 0);
    } else {
        transfer(p, 1, OUTPUT, boolean ? 2 : 1, cast_type(dst), 1, XYYY);
        p += 4;
    }
    if (wide) wide_start(code, F_ONE+1, OUTPUT, width, (p-code)/4);
    return (p - code) * 4;
}

/* An explicitly addressed plane represents one logical element. */
static u32 *plane_state(u32 *p, u32 port, u32 cell, u32 depth)
{
    u32 image = cell == 1 ? 0x444041f0 : cell == 2 ? 0x44404071 : 0x44405032;
    u32 control = cell == 1 ? 0x10da10b0 : cell == 2 ? 0x10dd10b0 : 0;
    p = shader_uniform(p, port*4, (u32[]){0,cell,0x10000 | (cell == 8 ? 2 : 1),image});
    return shader_uniform(p, port*4+4, (u32[]){cell,depth,control,0});
}

static u32 *image_state(u32 *p, unsigned port, unsigned format, u32 width, u32 rows)
{
    if (expression_wide(format)) return plane_state(p, 2*port, 8, width*rows);
    unsigned bytes = expression_cell(format);
    u32 pitch = bytes * width;
    const u32 d[] = {0, pitch, rows << 16 | width,
                     (bytes == 1 ? 0x444041f0 : bytes == 2 ? 0x44404071 : 0x44404032) | (rows > 1 ? 0x1000 : 0),
                     pitch*rows, 1, bytes == 1 ? 0x10da10b0 : bytes == 2 ? 0x10dd10b0 : 0, 0};
    p = shader_uniform(p, 8*port, d);
    return shader_uniform(p, 8*port+4, d+4);
}

void shader_cast_state(unsigned src, unsigned dst, u32 width, u32 rows, u32 bytes, u32 *state)
{
    u32 *p = shader_prologue(state);
    if (expression_wide(dst) && width > 65536)
        p = plane_state(p, INPUT, expression_cell(src), width*rows);
    else p = image_state(p, 0, src, width, rows);
    p = image_state(p, 1, dst, width, rows);
    u32 constants[24];
    memcpy(constants, cast_constants, sizeof constants);
    if (expression_wide(src) || expression_wide(dst)) {
        wide_grid(&width, &rows);
        constants[F_ONE+1-ZERO] = width;
    }
    for (u32 j = 0; j < sizeof constants/sizeof *constants; j += 4)
        p = shader_uniform(p, ZERO+j, constants+j);
    u32 y = shader_group(rows);
    shader_dispatch_group(shader_setup(p), bytes/16, 5, 1, y, 1, (width+3)/4, rows/y, 1);
}

/* t0 holds coordinates, t1..t3 hold the operands. The largest
 * temporary count observed in A733 binaries is 14 (state 0x0403). */
enum { FIRST_VALUE = 4, TEMPS = 14, PAIR = (TEMPS-FIRST_VALUE)/2 };

static unsigned expression_length(int binary)
{
    /* For each half, unpack, compute and convert. Pack both halves once. */
    return 2 * (3 + binary) + 1;
}

static void alu(u32 *p, unsigned op, u32 dst, int a, int b, int c)
{
    if (op == EX_MUL) vector(p, MUL, dst, a, b, 0);
    else if (op == EX_ADD || op == EX_SUB) vector(p, ADD, dst, a, 0, op == EX_ADD ? b : -b);
    else if (op == EX_MIN || op == EX_MAX)
        vector(p, SELECT | (op == EX_MIN ? 1 : 2) << 6, dst, a, b, a);
    else if (op == EX_RELU) {
        vector(p, SELECT | 2 << 6, dst, a, 0, a);
        shader_source(p, 1, IMMEDIATE, 0, 0);
    } else if (op == EX_SIGN) vector(p, ADD, dst, 1, 0, -2);
    else if (op == EX_WHERE) vector(p, SELECT | 11 << 6, dst, a, b, c);
    else if (op >= EX_GT) vector(p, SET | (op - EX_GT + 1) << 6, dst, a, b, 0);
    else {
        unsigned code = op == EX_FLOOR ? FLOOR : op == EX_CEIL ? CEIL : MOV;
        vector(p, code, dst, 0, 0, op == EX_NEG ? -a : a);
        if (op == EX_ABS) p[3] |= 1u << 23;
    }
}

/* [12/12] Padé for erf(x)/x at z=x²=0. With Q(0)=1, equate
 * P/Q to (2/sqrt(pi)) sum (-z)^k/((2k+1)k!) through degree 24.
 * Positive coefficients avoid cancellation. Beyond |x|=4 the
 * tail is below half an ulp at one. */
enum { ERF_N = 13, ERF_VECTORS = 7 };
static const float erf_coeff[4*ERF_VECTORS] = {
    1.128379167e+00f, 1.658992786e-01f, 5.646315692e-02f, 3.928971155e-03f,
    5.846012596e-04f, 2.335272067e-05f, 1.999099148e-06f, 4.658661115e-08f,
    2.452737599e-09f, 2.946626381e-11f, 8.919051979e-13f, 3.244859959e-15f,
    3.019111750e-17f, 1.000000000e+00f, 4.803577409e-01f, 1.101584169e-01f,
    1.597518205e-02f, 1.634767808e-03f, 1.246169854e-04f, 7.272448921e-06f,
    3.281922148e-07f, 1.139827294e-08f, 2.980289522e-10f, 5.587894865e-12f,
    6.771851645e-14f, 4.029198044e-16f, 4.000000000e+00f, 1.000000000e+00f
};

float shader_expression_erf(float x)
{
    if (x > 4) x = 4;
    if (x < -4) x = -4;
    float z = x*x, p = erf_coeff[ERF_N-1], q = erf_coeff[2*ERF_N-1];
    for (int i = ERF_N-2; i >= 0; --i) {
        p = z*p + erf_coeff[i];
        q = z*q + erf_coeff[ERF_N+i];
    }
    float y = x*p/q;
    return y > 1 ? 1 : y < -1 ? -1 : y;
}

/* Payne-Hanek reduction. P = m * floor(2^192/pi) for the 24-bit
 * significand m. With biased exponent e, |x|/pi = P * 2^(e-342)
 * to within 2^-64. Keep the parity bit and 63 fractional bits,
 * so a large input never has to round its quotient to binary32. */
enum { TRIG_VECTORS = 7 };
static const u32 trig_coeff[4*TRIG_VECTORS] = {
    0x9e21c820, 0x6db14acc, 0xfa9a6ee0, 0xfe13abe8, 0x27220a94, 0x517cc1b7,
    0x7fffffff, 0x7fffff, 0x800000, 279, 31, 0x40000000,
    32, 64, 96, 128, 160, 0x80000000,
    0x30490fdb, 0x20c90fdb, /* pi * 2^-32 and pi * 2^-63 */
    0x39800000, 0x3f800000  /* 2^-12 and 1, followed by sin_coeff[4..9] */
};

static int trig(unsigned op)
{
    return op >= EX_SIN && op <= EX_TAN;
}

static unsigned f32_length(unsigned op)
{
    /* Normalize, align exponents, refine reciprocal, form the
     * odd significand, then round and pack. */
    if (op == EX_DIV_RN) return 18 + 9 + 19 + 11 + 17;
    /* Magnitude extraction, three exception guards, two 7-instruction
     * significand extractions, 6-instruction loop, packing and NaN/inf exits. */
    if (expression_remainder_op(op))
        return 8 + 2*7 + 6 + 2 + 17 + (5+4+6+3)*(op == EX_MOD) + (5+4+5+2)*(op == EX_FLOOR_MOD);
    /* Product, window extraction, phase and polynomial, tiny inputs. */
    if (trig(op)) return 24 + 29 + 21 + 3 + 2*(op == EX_TAN);
    if (op == EX_ERF) return 8 + 2*(ERF_N-1);
    if (op == EX_SIGN || op == EX_LOG) return 3;
    if (op == EX_EXP || op == EX_DIV || expression_classifies(op)) return 2;
    return 1;
}

/* Binary32 uses one pixel per thread. LOG2 and DIV produce two
 * factors in .xy, as in Mesa etnaviv_nir.c. Exp and Log share one
 * uniform with full binary32 log2(e) and ln(2) for base conversion. */
static u32 *math_alu(u32 *p, unsigned op, u32 dst, u32 a, u32 b, u32 scale)
{
    if (op == EX_ERF) {
        int first = scale+4, four = first+2*ERF_N, one = four+1;
        p = vector(p, SELECT | 1 << 6, 1, a, four, a);
        p = vector(p, SELECT | 2 << 6, 1, 1, -four, 1);
        p = vector(p, MUL, 2, 1, 1, 0);
        p = horner(p, 3, 2, first, first+ERF_N-1);
        p = horner(p, dst, 2, first+ERF_N, first+2*ERF_N-1);
        p = vector(p, MUL, 3, 1, 3, 0);
        p = math_alu(p, EX_DIV, dst, 3, dst, scale);
        p = vector(p, SELECT | 1 << 6, dst, dst, one, dst);
        return vector(p, SELECT | 2 << 6, dst, dst, -one, dst);
    }
    if (op == EX_EXP) {
        shader_instruction(p, MUL, F32, dst, 1);
        shader_source(p, 0, TEMP, a, 0);
        scalar(p, 1, scale);
        p += 4;
        a = dst;
    }
    int pair = op == EX_DIV || op == EX_LOG;
    static const uint8_t code[] = {
        [EX_DIV]=DIV, [EX_LOG]=LOG2, [EX_EXP]=EXP2, [EX_SQRT]=SQRT, [EX_RSQRT]=RSQ, [EX_RECIPROCAL]=RCP
    };
    shader_instruction(p, code[op], F32, dst, pair ? 3 : 1);
    if (op == EX_DIV) shader_source(p, 1, TEMP, a, 0);
    shader_source(p, 2, TEMP, op == EX_DIV ? b : a, 0);
    if (pair) {
        p[1] |= 1; /* Round factors toward zero. */
        p += 4;
        shader_instruction(p, MUL, F32, dst, 1);
        shader_source(p, 0, TEMP, dst, 0);
        shader_source(p, 1, TEMP, dst, 0x55);
        if (op == EX_LOG) {
            p += 4;
            shader_instruction(p, MUL, F32, dst, 1);
            shader_source(p, 0, TEMP, dst, 0);
            scalar(p, 1, scale + 1);
        }
    }
    return p + 4;
}

static int expression_scales(unsigned count, const struct shader_node *nodes)
{
    int scales = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (nodes[i].op == EX_ERF) return 1 + ERF_VECTORS;
        if (nodes[i].op == EX_EXP || nodes[i].op == EX_LOG) scales = 1;
    }
    return scales;
}

static unsigned trig_vectors(unsigned count, const struct shader_node *nodes)
{
    for (unsigned i = 0; i < count; ++i)
        if (trig(nodes[i].op)) return TRIG_VECTORS;
    return 0;
}

static unsigned class_vectors(unsigned count, const struct shader_node *nodes)
{
    for (unsigned i = 0; i < count; ++i)
        if (expression_classifies(nodes[i].op)) return 1;
    return 0;
}

static unsigned division_vectors(unsigned format, unsigned count, const struct shader_node *nodes)
{
    if (expression_integer(format)) return 0;
    for (unsigned i = 0; i < count; ++i)
        if (nodes[i].op == EX_DIV_RN || expression_remainder_op(nodes[i].op)) return 3;
    return 0;
}

u32 shader_expression_state_bytes(unsigned format, unsigned inputs, unsigned count, const struct shader_node *nodes)
{
    /* Two uniform vectors per port, plus lane maps or math constants. */
    unsigned extra = format == EX_F16 ? 12 : format == EX_I32_SCALE ? 3 :
                     expression_wide(format) ? 1 : expression_scales(count, nodes);
    extra += division_vectors(format, count, nodes) + trig_vectors(count, nodes) + class_vectors(count, nodes);
    return (6 + 6 * (2*(inputs+1) + extra) + 8 + 74) * 4;
}

enum { CMP = 0x31, MULLO = 0x3c, IABS = 0x57, SIGN = 0x27, XOR = 0x5e, NOT = 0x5f };
static const uint8_t integer_code[EX_COUNT] = {
    [EX_ADD]=ADD, [EX_SUB]=ADD, [EX_MUL]=MULLO, [EX_MIN]=SELECT, [EX_MAX]=SELECT,
    [EX_NEG]=ADD, [EX_ABS]=IABS, [EX_RELU]=SELECT, [EX_SIGN]=SIGN, [EX_WHERE]=SELECT,
    [EX_AND]=AND, [EX_OR]=OR, [EX_XOR]=XOR, [EX_SHL]=LSHIFT, [EX_SHR]=RSHIFT, [EX_NOT]=NOT
};

/* Scalar addresses use lane numbers in t0..t13. Uniforms follow them. */
enum { SP_BASE = 4*TEMPS, SP_PARAM = SP_BASE + 24, SP_MAD = 0x4c, SP_HIGH = 0x40, SP_BRANCH = 0x16 };

static u32 *scalar_op(u32 *p, u32 op, u32 type, u32 dst, int a, int b, int c)
{
    const int src[] = {a,b,c};
    shader_instruction(p, op, type, dst / 4, 1u << (dst % 4));
    for (unsigned i = 0; i < 3; ++i) {
        if (src[i] >= SP_BASE) scalar(p, i, src[i] - SP_BASE);
        else if (src[i] >= 0) shader_source(p, i, TEMP, src[i]/4, (src[i]%4)*0x55);
    }
    return p + 4;
}

static u32 *coordinate(u32 *p, u32 op, u32 dst, int a, int b, int c)
{
    return scalar_op(p, op, U32, dst, a, b, c);
}

static u32 *spatial_branch(u32 *p, u32 cond, u32 a, u32 b, u32 target)
{
    coordinate(p, SP_BRANCH, 0, a, b, -1);
    p[0] = SP_BRANCH | cond << 6;
    p[3] |= target << 7;
    return p + 4;
}

/* Restoring division uses t0.w, t1, t2 and t3.zw. Keep t0.xy and
 * t3.xy for the store. t0.z is zero in a two-dimensional dispatch.
 * A pair has its low word first. */
enum { DZ = 2, COUNT, Q, QH, R, RH, D, DH, TRIAL, TH, BIT = 14, BORROW };

static u32 *word_sub(u32 *p, int dst, int x, int y)
{
    p = coordinate(p, ADD, dst, x, -1, y);
    p[-1] |= 1u << 22;
    return p;
}

static u32 *word_imm(u32 *p, int op, int dst, int x, u32 value)
{
    p = coordinate(p, op, dst, x, -1, -1);
    literal(p-4, value);
    return p;
}

/* Split the long coordinate a between its own axis and the low bits
 * of another axis b. For s = 2^shift, the launch covers ceil(a/s)
 * by b*s, where b*s < 2*a*b/65536 <= 32768 for a word tensor.
 * Recover both coordinates in t0 before calculating any address.
 * The last branch skips padding. Its target is set once emission ends. */
u32 *shader_grid(u32 *p, u32 grid[3])
{
    if (!shader_grid_bytes(grid[0], grid[1], grid[2])) return p;
    unsigned a = grid[0] > 65536 ? 0 : grid[1] > 65536 ? 1 : 2;
    unsigned b = a == 1 ? 2 : 1;
    u32 n = grid[a], shift = 0;
    while (grid[a] > 65536) {
        grid[a] = (grid[a]+1)/2;
        grid[b] *= 2;
        ++shift;
    }
    p = word_imm(p, AND, 3, b, (1u<<shift)-1);
    p = word_imm(p, LSHIFT, a, a, shift);
    p = coordinate(p, ADD, a, a, -1, 3);
    p = word_imm(p, RSHIFT, b, b, shift);
    /* Tensor extents can exceed the 20-bit immediate field. */
    p = word_imm(p, MOV, 3, -1, n>>16);
    p = word_imm(p, LSHIFT, 3, 3, 16);
    p = word_imm(p, OR, 3, 3, n & 65535);
    return spatial_branch(p, GE, a, 3, 0);
}

static u32 *word_if(u32 *p, int cond, int dst, int x, int y, int value)
{
    p = coordinate(p, MOV, dst, x, y, value);
    p[-4] |= cond << 6;
    return p;
}

static u32 *trigonometric(u32 *p, unsigned op, int dst, int x, int base)
{
    /* t1..3 are scratch. The first write mask identifies the function
     * in the decoder. Multiply from the least significant word up. */
    enum { M = 4, TMP = 7, P, CARRY = P+6, SHIFT_N };
    int m = M + op-EX_SIN;
    p = coordinate(p, AND, m, x, -1, base+7);
    p = coordinate(p, OR, m, m, -1, base+8);
    p = coordinate(p, MULLO, P, m, base, -1);
    p = coordinate(p, SP_HIGH, CARRY, m, base, -1);
    for (int i = 1; i < 6; ++i) {
        p = coordinate(p, SP_MAD, P+i, m, base+i, CARRY);
        p = coordinate(p, CMP, TMP, P+i, CARRY, -1);
        p[-4] |= LT << 6;
        literal(p-4, 1);
        p = coordinate(p, SP_HIGH, CARRY, m, base+i, -1);
        p = coordinate(p, ADD, CARRY, CARRY, -1, TMP);
    }
    /* Extract P >> (279-e). For |x| >= 2^-12, shift by 25..164
     * places. Split a shift by 32 into 31 and 1. */
    p = coordinate(p, AND, SHIFT_N, x, -1, base+6);
    p = word_imm(p, RSHIFT, SHIFT_N, SHIFT_N, 23);
    p = word_sub(p, SHIFT_N, base+9, SHIFT_N);
    shader_instruction(p, MOV, U32, 1, 7);
    shader_source(p, 2, TEMP, 2, XYZW);
    p += 4;
    for (int i = 1; i <= 5; ++i)
        for (int j = 0; j < 3; ++j)
            p = word_if(p, GE, M+j, SHIFT_N, base+11+i, i+j <= 6 ? P+i+j : DZ);
    p = word_imm(p, AND, SHIFT_N, SHIFT_N, 31);
    p = word_sub(p, TMP, base+10, SHIFT_N);
    for (int i = 0; i < 2; ++i) {
        p = coordinate(p, RSHIFT, P+i, M+i, -1, SHIFT_N);
        p = coordinate(p, LSHIFT, M, M+i+1, -1, TMP);
        p = word_imm(p, LSHIFT, M, M, 1);
        p = coordinate(p, OR, P+i, P+i, -1, M);
    }

    /* Center both parts before conversion. This avoids cancellation
     * when the phase lies just below an integer. Compute sine in x
     * and its quarter-turn offset (cosine) in y with the same polynomial. */
    p = word_imm(p, RSHIFT, TMP, P, 31);
    p = coordinate(p, ADD, M, P+1, -1, TMP);
    p = coordinate(p, ADD, M+1, M, -1, base+11);
    p = coordinate(p, ADD, M+2, M+1, -1, base+11);
    p = coordinate(p, AND, M+2, M+2, -1, base+17);
    p = coordinate(p, XOR, TMP, M+1, -1, x);
    p = coordinate(p, AND, TMP, TMP, -1, base+17);
    /* Doubling the high word shifts out the parity bit. Its signed
     * value now measures the distance to the nearest multiple of pi. */
    shader_instruction(p, I2F, I32, 2, 1);
    shader_source(p, 0, TEMP, 2, 0);
    p += 4;
    shader_instruction(p, ADD, I32, 1, 3);
    shader_source(p, 0, TEMP, 1, XYZW);
    shader_source(p, 2, TEMP, 1, XYZW);
    shader_instruction(p+4, I2F, I32, 1, 3);
    shader_source(p+4, 0, TEMP, 1, XYZW);
    shader_instruction(p+8, MUL, F32, 2, 3);
    shader_source(p+8, 0, TEMP, 2, 0);
    scalar(p+8, 1, base-SP_BASE+19);
    p += 12;
    u32 *start = p;
    p = vector(p, MAD, 1, 1, base-SP_BASE+18, 2);
    p = vector(p, MUL, 2, 1, 1, 0);
    p = horner(p, 3, 2, base-SP_BASE+22, base-SP_BASE+27);
    p = vector(p, MUL, 2, 2, 1, 0);
    p = vector(p, MAD, 1, 2, 3, 1);
    for (; start < p; start += 4) start[0] &= ~(12u << 23); /* keep signs in t1.wz */
    shader_instruction(p, XOR, I32, 1, 3);
    shader_source(p, 0, TEMP, 1, XYZW);
    shader_source(p, 2, TEMP, 1, 0x0b);
    p += 4;
    if (op == EX_TAN) {
        u32 *divide = p;
        p = math_alu(p, EX_DIV, 1, 1, 1, 0);
        divide[3] |= 0x55 << 14; /* divide t1.x by t1.y */
    }
    /* For |x| < 2^-12, sin(x) and tan(x) round to x, cos(x) to 1. */
    p = coordinate(p, AND, TMP, x, -1, base+6);
    p = word_if(p, LT, M+(op == EX_COS), TMP, base+20, op == EX_COS ? base+21 : x);
    return coordinate(p, MOV, dst, -1, -1, M+(op == EX_COS));
}

/* Magnitude = mantissa * 2^(exponent-299). Converting a subnormal's
 * fraction to FP32 normalizes it exactly. Offset normal exponents by
 * 149 so both cases use the same bias. */
static u32 *significand(u32 *p, int m, int e, int tmp, int base)
{
    int hidden = base+3;
    p = coordinate(p, I2F, tmp, m, -1, -1);
    p = coordinate(p, CMP, e, m, hidden, -1);
    p[-4] |= GE << 6;
    literal(p-4, 149);
    p = word_if(p, LT, m, m, hidden, tmp);
    p = word_imm(p, RSHIFT, tmp, m, 23);
    p = coordinate(p, ADD, e, e, -1, tmp);
    p = coordinate(p, AND, m, m, -1, base+2);
    return coordinate(p, OR, m, m, -1, hidden);
}

/* Reduce |x| by scaled copies of |y| without rounding a quotient.
 * Guard NaN, infinite x, zero y and infinite y before the finite loop.
 * mode: 0 = EX_FMOD (truncated), 1 = EX_MOD (LiteRT floor mod, dividend
 * sign on exact zeros), 2 = EX_FLOOR_MOD (ONNX floor mod, divisor sign). */
static u32 *remainder_code(u32 *code, u32 *p, int mode, int dst, int x, int y, int base)
{
    enum { SIGNBIT = 4, CHANGE, GAP, RESULT, A, B, EX, EY, TMP, SCALE, SUM, LIMIT };
    int sign = base, hidden = base+3, inf = base+5, mag = base+8, one = base+11;
    p = coordinate(p, AND, RESULT, x, -1, mag);
    p = coordinate(p, AND, B, y, -1, mag);
    u32 *nan_x = p;
    p = spatial_branch(p, GE, RESULT, inf, 0);
    u32 *nan_y = p;
    p = spatial_branch(p, GT, B, inf, 0);
    u32 *zero_y = p;
    p = spatial_branch(p, EQ, B, DZ, 0);
    /* Instruction 5/6 order identifies EX_MOD, EX_FLOOR_MOD and EX_FMOD in the decoder. */
    if (mode == 1) {
        p = coordinate(p, XOR, CHANGE, x, -1, y);
        p = coordinate(p, AND, CHANGE, CHANGE, -1, sign);
        p = coordinate(p, AND, SIGNBIT, x, -1, sign);
    } else if (mode == 2) {
        p = coordinate(p, AND, SIGNBIT, y, -1, sign);
        p = coordinate(p, XOR, CHANGE, x, -1, y);
        p = coordinate(p, AND, CHANGE, CHANGE, -1, sign);
    } else {
        p = coordinate(p, AND, SIGNBIT, x, -1, sign);
    }
    /* If |x| < |y|, return x unless floor rounding changes its sign. */
    u32 *zero = NULL, *inf_y = NULL;
    if (mode) {
        zero = p;
        p = spatial_branch(p, EQ, RESULT, DZ, 0);
        p = coordinate(p, OR, TMP, CHANGE, -1, RESULT);
    }
    u32 *smaller = p;
    p = spatial_branch(p, LT, mode ? TMP : RESULT, B, 0);
    if (mode) {
        inf_y = p;
        p = spatial_branch(p, EQ, B, inf, 0);
    }
    p = coordinate(p, MOV, A, -1, -1, RESULT);
    p = significand(p, A, EX, TMP, base);
    p = significand(p, B, EY, TMP, base);
    u32 *fraction = NULL;
    if (mode) {
        /* When |x| < |y|, subtract in units of the divisor's last bit.
         * A gap above 27 makes x less than a quarter of the smallest
         * interval below B. Capping the gap keeps the ALU operands normal. */
        p = word_sub(p, GAP, EY, EX);
        p = word_if(p, GE, GAP, EX, EY, DZ);
        p = word_if(p, GT, GAP, GAP, base+10, base+10);
        fraction = p;
        p = spatial_branch(p, NE, GAP, DZ, 0);
    }
    /* A < 2*B on entry. One subtraction reduces it below B before
     * doubling for the next bit. Stop early on an exact multiple. */
    u32 loop = (p-code)/4;
    p = word_sub(p, TMP, A, B);
    p = word_if(p, GE, A, A, B, TMP);
    u32 *last = p;
    p = spatial_branch(p, EQ, EX, EY, 0);
    p = coordinate(p, ADD, A, A, -1, A);
    p = word_sub(p, EX, EX, one);
    p = spatial_branch(p, NE, A, DZ, loop);
    last[3] |= ((p-code)/4) << 7;
    if (fraction) fraction[3] |= ((p-code)/4) << 7;
    p = coordinate(p, I2F, RESULT, A, -1, -1);
    u32 *exact = p;
    p = spatial_branch(p, EQ, RESULT, DZ, 0);
    if (mode) {
        p = word_imm(p, LSHIFT, GAP, GAP, 23);
        p = word_sub(p, RESULT, RESULT, GAP);
        p = coordinate(p, I2F, B, B, -1, -1);
        p = scalar_op(p, ADD, F32, TMP, B, -1, RESULT);
        p[-1] |= 1u << 22;
        p = word_if(p, NE, RESULT, CHANGE, DZ, TMP);
        if (mode == 1) p = coordinate(p, XOR, SIGNBIT, SIGNBIT, -1, CHANGE);
    }
    /* The biased result exponent is SUM-299. First add EY-150 to
     * the exponent, expressing the result in units of 2^-149. For
     * subnormals this count is the raw word. For normals remove the
     * extra 149 and mask the unused conversion to avoid overflow. */
    p = word_imm(p, RSHIFT, SUM, RESULT, 23);
    p = coordinate(p, ADD, SUM, SUM, -1, EY);
    p = word_imm(p, MOV, LIMIT, -1, 150);
    p = word_sub(p, SCALE, EY, LIMIT);
    p = word_imm(p, LSHIFT, SCALE, SCALE, 23);
    p = coordinate(p, ADD, RESULT, RESULT, -1, SCALE);
    p = word_sub(p, TMP, LIMIT, one);
    p = word_imm(p, LSHIFT, TMP, TMP, 23);
    p = coordinate(p, ADD, LIMIT, LIMIT, -1, LIMIT);
    p = coordinate(p, CMP, A, SUM, LIMIT, RESULT);
    p[-4] |= LT << 6;
    p = coordinate(p, F2I, A, A, -1, -1);
    p = word_sub(p, RESULT, RESULT, TMP);
    p = word_if(p, LT, RESULT, SUM, LIMIT, A);
    u32 *normal = p;
    p = spatial_branch(p, EQ, DZ, DZ, 0);
    u32 nan_pc = (p-code)/4;
    nan_x[3] |= nan_pc << 7;
    nan_y[3] |= nan_pc << 7;
    zero_y[3] |= nan_pc << 7;
    p = coordinate(p, MOV, SIGNBIT, -1, -1, inf);
    p = word_imm(p, RSHIFT, RESULT, hidden, 1);
    u32 *nan_done = NULL;
    if (mode) {
        nan_done = p;
        p = spatial_branch(p, EQ, DZ, DZ, 0);
        inf_y[3] |= ((p-code)/4) << 7;
        p = coordinate(p, MOV, RESULT, -1, -1, B);
        if (mode == 1) p = coordinate(p, XOR, SIGNBIT, SIGNBIT, -1, CHANGE);
    }
    u32 done = (p-code)/4;
    if (zero) zero[3] |= done << 7;
    smaller[3] |= done << 7;
    exact[3] |= done << 7;
    normal[3] |= done << 7;
    if (nan_done) nan_done[3] |= done << 7;
    return coordinate(p, OR, dst, SIGNBIT, -1, RESULT);
}

/* Binary32 division for rounding-sensitive consumers. Only t1..3
 * are scratch. Both arguments remain live until the final write. */
static u32 *division_rn(u32 *p, int dst, int x, int y, int base)
{
    enum { SIGNBIT = 4, A, B, EX, EY, EXP, SHIFT_N, RECIP, TMP, HI, LO, AUX };
    int sign = base, minus_one = base+1;
    int seed = base+4, infinity = base+5, special = base+6, overflow = base+7;
    int mag = base+8, bias = base+9, max_shift = base+10, one = base+11;
    p = coordinate(p, XOR, SIGNBIT, x, -1, y);
    p = coordinate(p, AND, SIGNBIT, SIGNBIT, -1, sign);
    for (int i = 0; i < 2; ++i) {
        p = coordinate(p, AND, A+i, i ? y : x, -1, mag);
        p = significand(p, A+i, EX+i, TMP, base);
    }
    /* Normalize a/b to [1,2). Offset the biased exponent minus
     * one by 512 so all comparisons are unsigned. */
    p = word_imm(p, ADD, EXP, EX, 512+126);
    p = word_sub(p, EXP, EXP, EY);
    p = coordinate(p, ADD, TMP, A, -1, A);
    p = word_sub(p, AUX, EXP, one);
    p = word_if(p, LT, EXP, A, B, AUX);
    p = word_if(p, LT, A, A, B, TMP);
    p = word_if(p, EQ, EXP, EX, DZ, DZ);
    p = word_if(p, EQ, EXP, EY, special, DZ);
    p = word_if(p, EQ, EXP, EX, special, overflow);

    /* b=B/2^24. In Q30, r=3-2b has |1-br| <= 1/8. Each
     * r <- r*(2-br) squares the relative error and adds < 2^-28
     * from truncation (first product contributes <3 Q30 units,
     * final product drops <4 in the opposite direction). */
    p = word_imm(p, LSHIFT, HI, B, 8);
    p = word_imm(p, LSHIFT, TMP, B, 7);
    p = word_sub(p, RECIP, seed, TMP);
    for (int i = 0; i < 4; ++i) {
        p = coordinate(p, SP_HIGH, TMP, HI, RECIP, -1);
        p = word_sub(p, TMP, sign, TMP);
        p = coordinate(p, SP_HIGH, RECIP, RECIP, TMP, -1);
        p = word_imm(p, LSHIFT, RECIP, RECIP, 2);
    }

    /* z=A*2^23/B is the unrounded significand. After four steps
     * |1-br| < 2^-27, so rounding 2z to an integer q via the
     * reciprocal misses by < 0.75. Its signed residual fits in
     * 25 bits. 2q + sign(residual) is 4z rounded to odd. */
    p = word_imm(p, LSHIFT, TMP, A, 3);
    p = coordinate(p, SP_HIGH, HI, TMP, RECIP, -1);
    p = word_imm(p, ADD, HI, HI, 1);
    p = word_imm(p, RSHIFT, HI, HI, 1);
    p = word_imm(p, LSHIFT, TMP, A, 24);
    p = coordinate(p, MULLO, LO, HI, B, -1);
    p = word_sub(p, LO, TMP, LO);
    p = coordinate(p, CMP, AUX, LO, DZ, -1);
    p[-4] |= NE << 6;
    literal(p-4, 1);
    p = word_if(p, GE, AUX, LO, sign, minus_one);
    p = coordinate(p, ADD, HI, HI, -1, HI);
    p = coordinate(p, ADD, HI, HI, -1, AUX);

    /* Drop at least two bits. A midpoint in the retained precision
     * is even in the odd-rounded precision, so ties stay exact.
     * A shift beyond 26 always rounds to zero. */
    p = coordinate(p, MOV, TMP, -1, -1, EXP);
    p = word_if(p, LT, EXP, EXP, bias, bias);
    p = word_sub(p, SHIFT_N, EXP, TMP);
    p = word_imm(p, ADD, SHIFT_N, SHIFT_N, 2);
    p = word_if(p, GT, SHIFT_N, SHIFT_N, max_shift, max_shift);
    p = coordinate(p, RSHIFT, LO, HI, -1, SHIFT_N);
    p = word_imm(p, AND, LO, LO, 1);
    p = coordinate(p, LSHIFT, TMP, one, -1, SHIFT_N);
    p = word_imm(p, RSHIFT, TMP, TMP, 1);
    p = word_sub(p, TMP, TMP, one);
    p = coordinate(p, ADD, HI, HI, -1, TMP);
    p = coordinate(p, ADD, HI, HI, -1, LO);
    p = coordinate(p, RSHIFT, HI, HI, -1, SHIFT_N);
    p = word_imm(p, LSHIFT, TMP, EXP, 23);
    p = coordinate(p, ADD, HI, HI, -1, TMP);
    p = word_if(p, GE, HI, EXP, overflow, infinity);
    return coordinate(p, OR, dst, SIGNBIT, -1, HI);
}

static u32 *subtract_words(u32 *p, int wide, u32 x, u32 y)
{
    if (wide) {
        p = coordinate(p, CMP, BORROW, x, y, -1);
        p[-4] |= LT << 6;
        literal(p-4, 1);
        p = word_sub(p, TH, x == DZ ? DZ : x+1, y+1);
        p = word_sub(p, TH, TH, BORROW);
    }
    return word_sub(p, TRIAL, x, y);
}

/* Apply the trial difference if the sign bit is set. Magnitudes
 * stay unsigned, including the most negative signed input. */
static u32 *if_negative(u32 *p, int wide, u32 dst, u32 sign)
{
    p = coordinate(p, RSHIFT, BIT, sign, -1, -1);
    literal(p-4, 31);
    for (int i = 0; i <= wide; ++i) {
        p = coordinate(p, MOV, dst+i, BIT, DZ, TRIAL+i);
        p[-4] |= NE << 6;
    }
    return p;
}

static u32 *apply_sign(u32 *p, int wide, u32 dst, u32 sign)
{
    return if_negative(subtract_words(p, wide, DZ, dst), wide, dst, sign);
}

/* Subtract the divisor once if it fits. BIT retains the final borrow. */
static u32 *reduce_once(u32 *p, int wide, u32 x)
{
    p = subtract_words(p, wide, x, D);
    p = coordinate(p, CMP, BIT, x+wide, D+wide, -1);
    p[-4] |= LT << 6;
    literal(p-4, 1);
    if (wide) p = word_if(p, EQ, BIT, x+1, DH, BORROW);
    for (int i = 0; i <= wide; ++i)
        p = word_if(p, EQ, x+i, BIT, DZ, TRIAL+i);
    return p;
}

static u32 *integer_division(u32 *p, u32 start, unsigned format, unsigned op,
                             u32 dst, u32 a, u32 b)
{
    int wide = expression_wide(format), sign = expression_signed(format);
    unsigned bits = expression_cell(format)*8;
    u32 *base = p, ah = 4*(a + wide*PAIR), bh = 4*(b + wide*PAIR);
    p = coordinate(p, MOV, COUNT, -1, -1, -1);
    literal(p-4, bits);
    p = coordinate(p, MOV, Q, -1, -1, 4*a);
    p = coordinate(p, MOV, D, -1, -1, 4*b);
    /* Count up from -bits so the back edge uses only a positive literal. */
    p = coordinate(p, ADD, COUNT, DZ, -1, COUNT);
    p[-1] |= 1u << 22;
    if (wide) {
        p = coordinate(p, MOV, QH, -1, -1, ah);
        p = coordinate(p, MOV, DH, -1, -1, bh);
    }
    if (sign) {
        p = apply_sign(p, wide, Q, ah);
        p = apply_sign(p, wide, D, bh);
    }
    if (bits < 32) {
        p = coordinate(p, LSHIFT, Q, Q, -1, -1);
        literal(p-4, 32-bits);
    }
    p = coordinate(p, MOV, R, -1, -1, DZ);
    if (wide) p = coordinate(p, MOV, RH, -1, -1, DZ);
    u32 loop = start + (p-base)/4;
    /* Shift the next dividend bit into the remainder. The shifted
     * remainder fits because it never exceeds the consumed prefix. */
    for (int i = R+wide; i >= Q; --i) {
        if (!wide && i == QH) continue;
        p = coordinate(p, ADD, i, i, -1, i);
        if (i == Q) break;
        p = coordinate(p, RSHIFT, BIT, i == R ? Q+wide : i-1, -1, -1);
        literal(p-4, 31);
        p = coordinate(p, ADD, i, i, -1, BIT);
    }
    p = reduce_once(p, wide, R);
    if (op == EX_DIV) {
        p = coordinate(p, XOR, BIT, BIT, -1, -1);
        literal(p-4, 1);
        p = coordinate(p, ADD, Q, Q, -1, BIT);
    }
    p = coordinate(p, ADD, COUNT, COUNT, -1, -1);
    literal(p-4, 1);
    p = spatial_branch(p, NE, COUNT, DZ, loop);
    u32 result = op == EX_DIV ? Q : R;
    if (sign) {
        if (op == EX_MOD) {
            /* A nonzero remainder with opposite signs has magnitude
             * |b| - r and takes the divisor's sign. */
            p = coordinate(p, OR, BIT, R, -1, R+wide);
            p = coordinate(p, XOR, COUNT, ah, -1, bh);
            p = coordinate(p, MOV, COUNT, BIT, DZ, DZ);
            p[-4] |= EQ << 6;
            p = if_negative(subtract_words(p, wide, D, R), wide, R, COUNT);
        }
        if (op == EX_DIV) p = coordinate(p, XOR, COUNT, ah, -1, bh);
        p = apply_sign(p, wide, result, op == EX_DIV ? COUNT : op == EX_MOD ? bh : ah);
    }
    if (wide) p = coordinate(p, MOV, 4*(dst+PAIR), -1, -1, result+1);
    return coordinate(p, MOV, 4*dst, -1, -1, result);
}

/* Multiply modulo the lane width. Only low*low carries into the
 * high word. Consume both high operands before overwriting either. */
static u32 *word_product(u32 *p, int high, int dst, int a, int b)
{
    if (high) {
        p = coordinate(p, SP_HIGH, BORROW, a, b, -1);
        p = coordinate(p, SP_MAD, BORROW, a+high, b, BORROW);
        p = coordinate(p, SP_MAD, dst+high, a, b+high, BORROW);
    }
    return coordinate(p, MULLO, dst, a, b, -1);
}

/* R * Q^D is invariant. D shifts logically, so even an invalid negative
 * exponent terminates after at most one iteration per bit. */
static u32 *integer_power(u32 *p, u32 start, int wide, u32 dst, u32 a, u32 b)
{
    p = word_imm(p, MOV, R, -1, 1);
    p = coordinate(p, MOV, Q, -1, -1, 4*a);
    p = coordinate(p, MOV, D, -1, -1, 4*b);
    if (wide) {
        p = coordinate(p, MOV, RH, -1, -1, DZ);
        p = coordinate(p, MOV, QH, -1, -1, 4*(a+PAIR));
        p = coordinate(p, MOV, DH, -1, -1, 4*(b+PAIR));
    }
    p = word_imm(p, AND, BIT, D, 1);
    p = word_product(p, wide, TRIAL, R, Q);
    for (int i = 0; i <= wide; ++i)
        p = word_if(p, NE, R+i, BIT, DZ, TRIAL+i);
    p = word_product(p, wide, Q, Q, Q);
    p = word_imm(p, RSHIFT, D, D, 1);
    if (wide) {
        p = word_imm(p, LSHIFT, BIT, DH, 31);
        p = coordinate(p, OR, D, D, -1, BIT);
        p = word_imm(p, RSHIFT, DH, DH, 1);
        p = coordinate(p, OR, BIT, D, -1, DH);
    }
    p = spatial_branch(p, NE, wide ? BIT : D, DZ, start + 3*(1+wide));
    if (wide) p = coordinate(p, MOV, 4*(dst+PAIR), -1, -1, RH);
    return coordinate(p, MOV, 4*dst, -1, -1, R);
}

/* Exact (m << d) % n for normalized 53-bit binary64 significands m, n
 * and unsigned shift d (masked to 12 bits so the loop is bounded).
 * Starts with MOV to t1.x (Q) so the decoder distinguishes it from
 * integer_division (t0.w) and integer_power (t1.z). */
static u32 *integer_modshift(u32 *code, u32 *p, u32 dst, u32 a, u32 b, u32 c)
{
    p = coordinate(p, MOV, Q, -1, -1, 4*a);
    p = coordinate(p, MOV, D, -1, -1, 4*b);
    p = word_imm(p, AND, COUNT, 4*c, 4095);
    p = coordinate(p, MOV, QH, -1, -1, 4*(a+PAIR));
    p = coordinate(p, MOV, DH, -1, -1, 4*(b+PAIR));
    p = word_sub(p, COUNT, DZ, COUNT);
    /* Both m and twice a reduced remainder are less than 2n. */
    u32 *initial = p;
    p = spatial_branch(p, EQ, DZ, DZ, 0);

    u32 loop = (p-code)/4;
    p = word_imm(p, ADD, COUNT, COUNT, 1);
    p = word_imm(p, RSHIFT, BIT, Q, 31);
    p = coordinate(p, ADD, QH, QH, -1, QH);
    p = coordinate(p, ADD, QH, QH, -1, BIT);
    p = coordinate(p, ADD, Q, Q, -1, Q);

    initial[3] |= (p-code)/4 << 7;
    p = reduce_once(p, 1, Q);
    p = spatial_branch(p, NE, COUNT, DZ, loop);

    p = coordinate(p, MOV, 4*(dst+PAIR), -1, -1, QH);
    return coordinate(p, MOV, 4*dst, -1, -1, Q);
}

static int division(unsigned op)
{
    return op == EX_DIV || op == EX_MOD || op == EX_FMOD;
}

/* Through the last conditional update of the remainder. */
static unsigned division_prefix(unsigned format)
{
    /* Two counter instructions, three words per operand width and
     * two optional negations, then shift, trial and selection. */
    if (expression_wide(format)) return 2 + 6 + 2*7*expression_signed(format) + 10 + 4 + 4;
    return 2 + 3 + 2*3*expression_signed(format) + (expression_cell(format) < 4) + 4 + 1 + 2;
}

static unsigned integer_length(unsigned format, unsigned op)
{
    if (op == EX_CLZ) return format == EX_U64 ? 12 : 0;
    if (op == EX_MODSHIFT) return format == EX_U64 ? 23 : 0;
    if (op == EX_POW) return format == EX_I64 ? 25 : format == EX_I32 ? 10 : 0;
    if (division(op)) {
        unsigned sign = expression_signed(format), wide = expression_wide(format);
        unsigned negate = wide ? 7 : 3;
        unsigned loop = division_prefix(format) + 2*(op == EX_DIV) + 2;
        unsigned adjust = op == EX_MOD ? 3+negate : op == EX_DIV;
        return loop + sign*(negate + adjust) + 1 + wide;
    }
    if (expression_wide(format)) {
        int sign = expression_signed(format);
        if (op == EX_SHL || op == EX_SHR) return 14 + (sign && op == EX_SHR);
        if (op == EX_ABS) return sign ? 7 : 2;
        if (op == EX_MIN || op == EX_MAX) return 5;
        if (op == EX_ADD || op == EX_SUB || op == EX_NEG || op == EX_MUL ||
            expression_comparison(op)) return 4;
        if (op == EX_SIGN) return sign ? 5 : 4;
        if (op == EX_WHERE) return 3;
        if (op == EX_RELU || op == EX_AND || op == EX_OR || op == EX_XOR || op == EX_NOT) return 2;
        return 0;
    }
    if (op == EX_SHL || op == EX_SHR) return op == EX_SHR && expression_signed(format) ? 4 : 2;
    return 1 + (op == EX_NOT && format == EX_BOOL);
}

/* Like Cast, treat every nonzero byte as true. The image load only
 * defines the low byte. All later boolean results are already 0 or 1. */
static u32 *boolean_load(u32 *p, u32 reg)
{
    p = extend(p, EX_U8, reg);
    cast_op(p, CMP, U32, reg, reg, 0, 0);
    p[0] |= NE << 6;
    shader_source(p, 1, IMMEDIATE, 0, 0);
    literal(p, 1);
    return p + 4;
}

static u32 *integer_alu(u32 *p, unsigned format, unsigned op, u32 dst, u32 a, u32 b, u32 c)
{
    u32 type = expression_signed(format) ? I32 : U32;
    u32 code = integer_code[op];
    if (expression_comparison(op)) {
        cast_op(p, CMP, type, dst, a, b, 0);
        p[0] |= (op - EX_GT + 1) << 6;
        literal(p, 1);
    } else if (code == SELECT) {
        cast_op(p, SELECT, type, dst, a, op == EX_RELU ? 0 : b, op == EX_WHERE ? c : a);
        if (op == EX_RELU) shader_source(p, 1, IMMEDIATE, 0, 0);
        p[0] |= (op == EX_WHERE ? 11u : op == EX_MIN ? GT : LT) << 6;
    } else if (op == EX_SHL || op == EX_SHR) {
        /* A shift by a negative count or at least 32 fills with
         * sign bits for arithmetic right shift and zero otherwise.
         * Narrow values already have the required extension. */
        p = cast_op(p, code, type, 1, a, 0, b);
        if (op == EX_SHR && type == I32) {
            p = cast_op(p, RSHIFT, I32, 2, a, 0, 0);
            literal(p-4, 31);
            cast_op(p, MOV, U32, 2, b, 0, 1);
        } else cast_op(p, CMP, U32, dst, b, 0, 1);
        p[0] |= LT << 6;
        shader_source(p, 1, IMMEDIATE, 32, 0);
        p[2] |= 4u << 27;
        if (op == EX_SHR && type == I32) {
            p += 4;
            cast_op(p, MOV, U32, dst, 0, 0, 2);
        }
    } else if (op == EX_NEG) {
        cast_op(p, ADD, I32, dst, 0, 0, a);
        shader_source(p, 0, IMMEDIATE, 0, 0);
        p[3] |= 1u << 22;
    } else if (!expression_has_b(op)) {
        cast_op(p, code, type, dst, 0, 0, a);
        if (op == EX_NOT && format == EX_BOOL) {
            p = cast_op(p+4, AND, U32, dst, dst, 0, 0) - 4;
            literal(p, 1);
        }
    } else if (op == EX_MUL) cast_op(p, code, type, dst, a, b, 0);
    else {
        cast_op(p, code, type, dst, a, 0, b);
        if (op == EX_SUB) p[3] |= 1u << 22;
    }
    return p;
}

/* Low registers t4..t8 have their high words in t9..t13. Compute
 * carry and predicates before either operand can be overwritten.
 * narrow_cond indicates a Where mask produced by a comparison node,
 * whose high word is already zero. */
static u32 *wide_alu(u32 *p, unsigned format, unsigned op, u32 dst, u32 a, u32 b, u32 c, int narrow_cond)
{
    u32 ah = a+PAIR, bh = b+PAIR, high = dst+PAIR;
    if (op == EX_MUL) return word_product(p, 4*PAIR, 4*dst, 4*a, 4*b) - 4;
    if (op == EX_CLZ) {
        /* Exact branchless 64-bit count leading zeros (0..64, clz(0) = 64).
         * W & ~(W >> 8) clears bit k-8 for MSB k >= 8 so I2F U32 never
         * rounds up to 2^(k+1), keeping bits((float)T) >> 23 == 127 + k. */
        enum { W = 4, T, N, C }; /* t1.xyzw */
        p = coordinate(p, SELECT, W, 4*ah, 4*ah, 4*a);
        p[-4] |= 11u << 6; /* NZ: W = ah ? ah : a */
        p = word_imm(p, RSHIFT, T, W, 8);
        p = coordinate(p, NOT, T, -1, -1, T);
        p = coordinate(p, AND, T, W, -1, T);
        p = coordinate(p, I2F, T, T, -1, -1);
        p = word_imm(p, RSHIFT, T, T, 23);
        p = coordinate(p, CMP, N, 4*ah, DZ, -1);
        p[-4] |= EQ << 6;
        literal(p-4, 32); /* N = (ah == 0) ? 32 : 0 */
        p = word_imm(p, ADD, N, N, 158);
        p = word_sub(p, N, N, T);
        p = word_imm(p, MOV, C, -1, 64);
        p = coordinate(p, MOV, 4*high, -1, -1, DZ);
        p = coordinate(p, SELECT, 4*dst, W, N, C);
        p[-4] |= 11u << 6;
        return p - 4;
    }
    if (op == EX_ADD) {
        if (dst == a && dst == b) {
            p = integer_alu(p, EX_U32, EX_ADD, high, ah, bh, 0) + 4;
            p = cast_op(p, RSHIFT, U32, 2, a, 0, 0);
            literal(p-4, 31);
            p = integer_alu(p, EX_U32, EX_ADD, dst, a, b, 0) + 4;
        } else {
            p = integer_alu(p, EX_U32, EX_ADD, dst, a, b, 0) + 4;
            p = integer_alu(p, EX_U32, EX_LT, 2, dst, dst == a ? b : a, 0) + 4;
            p = integer_alu(p, EX_U32, EX_ADD, high, ah, bh, 0) + 4;
        }
        return integer_alu(p, EX_U32, EX_ADD, high, high, 2, 0);
    }
    if (op == EX_SUB) {
        p = integer_alu(p, EX_U32, EX_SUB, high, ah, bh, 0) + 4;
        p = integer_alu(p, EX_U32, EX_LT, 2, a, b, 0) + 4;
        p = integer_alu(p, EX_U32, EX_SUB, high, high, 2, 0) + 4;
        return integer_alu(p, EX_U32, EX_SUB, dst, a, b, 0);
    }
    if (op == EX_NEG) {
        p = integer_alu(p, EX_U32, EX_NEG, dst, a, 0, 0) + 4;
        p = cast_op(p, CMP, U32, 2, dst, 0, 0);
        p[-4] |= NE << 6;
        shader_source(p-4, 1, IMMEDIATE, 0, 0);
        literal(p-4, 1);
        p = integer_alu(p, EX_U32, EX_NEG, high, ah, 0, 0) + 4;
        return integer_alu(p, EX_U32, EX_SUB, high, high, 2, 0);
    }
    if (op == EX_ABS) {
        if (!expression_signed(format)) {
            p = cast_op(p, MOV, U32, high, 0, 0, ah);
            return cast_op(p, MOV, U32, dst, 0, 0, a) - 4;
        }
        p = cast_op(p, MOV, U32, dst, 0, 0, a);
        p = cast_op(p, RSHIFT, I32, 2, ah, 0, 0);
        literal(p-4, 31);
        p = cast_op(p, XOR, U32, 1, dst, 0, 2);
        p = integer_alu(p, EX_U32, EX_SUB, dst, 1, 2, 0) + 4;
        p = integer_alu(p, EX_U32, EX_LT, 1, dst, 1, 0) + 4;
        p = cast_op(p, XOR, U32, high, ah, 0, 2);
        return cast_op(p, ADD, U32, high, high, 0, 1) - 4;
    }
    if (op == EX_RELU) {
        if (!expression_signed(format)) {
            p = integer_alu(p, EX_U32, EX_RELU, high, ah, 0, 0) + 4;
            return integer_alu(p, EX_U32, EX_RELU, dst, a, 0, 0);
        }
        p = cast_op(p, SELECT, I32, dst, ah, 0, a);
        shader_source(p-4, 1, IMMEDIATE, 0, 0);
        p[-4] |= LT << 6;
        return integer_alu(p, EX_I32, EX_RELU, high, ah, 0, 0);
    }
    if (op == EX_SIGN) {
        p = cast_op(p, CMP, U32, 1, a, 0, 0);
        p[-4] |= NE << 6;
        shader_source(p-4, 1, IMMEDIATE, 0, 0);
        literal(p-4, 1);
        if (expression_signed(format)) {
            p = cast_op(p, CMP, I32, 2, ah, 0, 0);
            p[-4] |= GT << 6;
            shader_source(p-4, 1, IMMEDIATE, 0, 0);
            literal(p-4, 1);
            p = cast_op(p, OR, U32, 1, 1, 0, 2);
            p = cast_op(p, RSHIFT, I32, high, ah, 0, 0);
            literal(p-4, 31);
            return cast_op(p, OR, U32, dst, 1, 0, high) - 4;
        }
        p = cast_op(p, CMP, U32, 2, ah, 0, 0);
        p[-4] |= NE << 6;
        shader_source(p-4, 1, IMMEDIATE, 0, 0);
        literal(p-4, 1);
        p = cast_op(p, MOV, U32, high, 0, 0, 0);
        literal(p-4, 0);
        return cast_op(p, OR, U32, dst, 1, 0, 2) - 4;
    }
    if (op == EX_SHL || op == EX_SHR) {
        /* Split the cross-word shift by 32-s into (31-s) and 1 so every
         * hardware shift stays in 0..31 and s == 0 contributes zero carry. */
        int left = op == EX_SHL;
        int arithmetic = !left && expression_signed(format);
        int fill = arithmetic ? 7 : DZ;
        p = word_imm(p, AND, 4, 4*b, 31);
        p = coordinate(p, left ? LSHIFT : RSHIFT, 8, 4*a, -1, 4);
        p = word_imm(p, XOR, 5, 4, 31);
        p = coordinate(p, left ? RSHIFT : LSHIFT, 6, 4*(left ? a : ah), -1, 5);
        p = word_imm(p, left ? RSHIFT : LSHIFT, 6, 6, 1);
        if (left) {
            p = coordinate(p, LSHIFT, 9, 4*ah, -1, 4);
            p = coordinate(p, OR, 9, 9, -1, 6);
        } else {
            p = coordinate(p, OR, 8, 8, -1, 6);
            p = scalar_op(p, RSHIFT, arithmetic ? I32 : U32, 9, 4*ah, -1, 4);
            if (arithmetic) {
                p = scalar_op(p, RSHIFT, I32, fill, 4*ah, -1, -1);
                literal(p-4, 31);
            }
        }
        p = word_imm(p, AND, 6, 4*b, 32);
        p = coordinate(p, SELECT, left ? 9 : 8, 6, left ? 8 : 9, left ? 9 : 8);
        p[-4] |= 11u << 6;
        p = coordinate(p, SELECT, left ? 8 : 9, 6, fill, left ? 8 : 9);
        p[-4] |= 11u << 6;
        p = word_imm(p, RSHIFT, 6, 4*b, 6);
        p = coordinate(p, OR, 6, 6, -1, 4*bh);
        p = coordinate(p, SELECT, 4*high, 6, fill, 9);
        p[-4] |= 11u << 6;
        p = coordinate(p, SELECT, 4*dst, 6, fill, 8);
        p[-4] |= 11u << 6;
        return p - 4;
    }
    if (expression_comparison(op) || op == EX_MIN || op == EX_MAX) {
        /* Only the high words carry the sign. Compare low words
         * as unsigned when the high words tie. */
        unsigned test = op == EX_MIN ? EX_LT : op == EX_MAX ? EX_GT : op;
        u32 pred = expression_comparison(op) ? dst : 2;
        p = integer_alu(p, EX_U32, test, 1, a, b, 0) + 4;
        p = integer_alu(p, format, test, pred, ah, bh, 0) + 4;
        p = cast_when(p, 5, pred, ah, bh, 1);
        if (expression_comparison(op))
            return integer_alu(p, EX_U32, EX_XOR, high, ah, ah, 0);
        c = b;
        b = a;
        a = 2;
        op = EX_WHERE;
    } else if (op == EX_WHERE && !narrow_cond) {
        p = integer_alu(p, EX_U32, EX_OR, 2, a, ah, 0) + 4;
        a = 2;
    }
    p = integer_alu(p, EX_U32, op, high, op == EX_WHERE ? a : ah, b+PAIR, c+PAIR) + 4;
    return integer_alu(p, EX_U32, op, dst, a, b, c);
}

/* A positive binary32 gain has the form M * 2^(E-150). Form the
 * complete unsigned 32 by 24 product. Rounding a binary32 product
 * instead would lose the side of a tie, even for 3 * float32(1/6).
 * The byte zero point is added later so magnitudes above 255 all
 * saturate. E <= 94 always rounds to zero and E >= 135 saturates
 * for every nonzero sum. Clamping E keeps the shifts in range. */
enum { SCALE_INSTRUCTIONS = 37 };
static int scale_code(u32 repeat, u32 width, u32 rows, u32 *code, u32 *state)
{
    enum { Z = 24, O, MASK, HIDDEN, BITS, LOW, HIGH, OFFSET, WORD, LAST, LIMIT, MAX2 };
    enum { MULHI = 0x40 };
    u32 *p = code;
    image(p, 0, 0, 1, EX_I32, XYYY);
    image(p+4, 0, 2, 2, EX_F32, repeat == 1 ? ZZZZ : repeat ? XZZZ : XYYY);
    p = cast_op(p+8, IABS, I32, 3, 0, 0, 1);
    p = cast_op(p, AND, U32, 4, 2, 0, MASK);
    p = cast_op(p, OR, U32, 4, 4, 0, HIDDEN);
    p = cast_op(p, MULLO, U32, 5, 3, 4, 0);
    p = cast_op(p, MULHI, U32, 6, 3, 4, 0);
    p = cast_op(p, RSHIFT, U32, 2, 2, 0, BITS);
    p = cast_when(p, LT, 2, 2, LOW, LOW);
    p = cast_when(p, GT, 2, 2, HIGH, HIGH);
    p = cast_op(p, ADD, U32, 2, OFFSET, 0, 2);
    p[-1] |= 1u << 22;

    /* Extract floor(2*scaled) and the discarded bits. If the half bit
     * lies in the high word, the whole low word contributes to sticky.
     * Otherwise cap the high part before shifting it into the quotient. */
    p = cast_op(p, AND, U32, 3, 2, 0, LAST);
    p = cast_op(p, MOV, U32, 4, 0, 0, 5);
    p = cast_when(p, GE, 4, 2, WORD, 6);
    p = cast_when(p, LT, 5, 2, WORD, Z);
    p = cast_op(p, LSHIFT, U32, 7, O, 0, 3);
    p = cast_op(p, ADD, U32, 7, 7, 0, O);
    p[-1] |= 1u << 22;
    p = cast_op(p, AND, U32, 7, 7, 0, 4);
    p = cast_op(p, OR, U32, 5, 5, 0, 7);
    p = cast_op(p, RSHIFT, U32, 4, 4, 0, 3);
    p = cast_when(p, GT, 6, 6, MAX2, MAX2);
    p = cast_when(p, GE, 6, 2, WORD, Z);
    p = cast_op(p, ADD, U32, 3, WORD, 0, 3);
    p[-1] |= 1u << 22;
    p = cast_op(p, LSHIFT, U32, 6, 6, 0, 3);
    p = cast_op(p, OR, U32, 4, 4, 0, 6);

    /* Half rounds up only with sticky or an odd retained bit. */
    p = cast_when(p, NE, 5, 5, Z, O);
    p = cast_op(p, RSHIFT, U32, 3, 4, 0, O);
    p = cast_op(p, OR, U32, 3, 3, 0, 5);
    p = cast_op(p, AND, U32, 3, 3, 0, O);
    p = cast_op(p, ADD, U32, 4, 4, 0, 3);
    p = cast_op(p, RSHIFT, U32, 4, 4, 0, O);
    p = cast_when(p, GT, 4, 4, LIMIT, LIMIT);
    p = cast_op(p, RSHIFT, I32, 1, 1, 0, LAST);
    p = cast_op(p, XOR, I32, 4, 4, 0, 1);
    p = cast_op(p, ADD, I32, 4, 4, 0, 1);
    p[-1] |= 1u << 22;
    p = cast_op(p, I2F, I32, 4, 4, 0, 0);
    image(p, 1, 4, 4, EX_F32, XYYY);
    u32 count = (p-code)/4 + 1;
    memset(p + 4, 0, (-count & 15) * 16);
    p = image_state(shader_prologue(state), 0, EX_I32, width, rows);
    p = image_state(p, 1, EX_F32, repeat == 1 ? 1 : width, repeat ? 1 : rows);
    p = image_state(p, 2, EX_F32, width, rows);
    p = shader_uniform(p, Z, (u32[]){0,1,0x7fffff,0x800000});
    p = shader_uniform(p, BITS, (u32[]){23,94,135,149});
    p = shader_uniform(p, WORD, (u32[]){32,31,255,511});
    u32 y = shader_group(rows);
    shader_dispatch_group(shader_setup(p), count, 8, 1, y, 1, (width+3)/4, rows/y, 1);
    return count == SCALE_INSTRUCTIONS;
}

u32 shader_expression_bytes(unsigned format, unsigned inputs, unsigned count, const struct shader_node *nodes)
{
    if (format == EX_I32_SCALE)
        return inputs == 2 && count == 1 && nodes && nodes->op == EX_MUL &&
               !nodes->a && nodes->b == 1 && !nodes->c ? SCALE_INSTRUCTIONS*16 : 0;
    if ((format > EX_F16 && format != EX_F32_MASK && !expression_integer(format)) || !inputs || inputs > 8 ||
        !count || count > 256 - inputs || !nodes) return 0;
    if (format == EX_F32_MASK && !expression_comparison(nodes[count-1].op) &&
        !expression_classifies(nodes[count-1].op)) return 0;
    u32 instructions = inputs + 1 + (format == EX_F32_MASK) + extensions(format)*(inputs + count - 1);
    if (format == EX_BOOL) instructions += 2*inputs;
    if (expression_wide(format)) {
        if (inputs > PAIR) return 0;
        instructions = WIDE_START_WORDS/4 + 4*inputs + (expression_comparison(nodes[count-1].op) ? 1 : 4);
    }
    for (unsigned i = 0; i < count; ++i) {
        struct shader_node n = nodes[i];
        if (n.op >= EX_COUNT || (format == EX_F16 && n.op > EX_RELU) ||
            n.a >= inputs + i || n.b >= inputs + i || n.c >= inputs + i ||
            (!expression_has_b(n.op) && n.b != n.a) ||
            (!expression_has_c(n.op) && n.c != n.a)) return 0;
        /* A materialized mask is a zero/one input. An internal one
         * comes from SET or CMP, with the same representation. */
        if (format != EX_BOOL && n.op == EX_WHERE && n.a >= inputs &&
            !expression_comparison(nodes[n.a-inputs].op) && !expression_classifies(nodes[n.a-inputs].op)) return 0;
        if (expression_integer(format)) {
            if (!integer_code[n.op] && !expression_comparison(n.op) && !division(n.op) &&
                n.op != EX_POW && n.op != EX_CLZ && n.op != EX_MODSHIFT) return 0;
            if (format == EX_BOOL && !expression_comparison(n.op) && n.op != EX_WHERE &&
                n.op != EX_AND && n.op != EX_OR && n.op != EX_XOR && n.op != EX_NOT) return 0;
            unsigned length = integer_length(format, n.op);
            if (!length) return 0;
            if (expression_wide(format) && n.op == EX_WHERE && n.a >= inputs) --length;
            instructions += length;
        } else if (n.op >= EX_AND && !expression_remainder_op(n.op) &&
                   n.op != EX_DIV_RN && !expression_classifies(n.op)) return 0;
        else instructions += format == EX_F16 ? expression_length(n.op <= EX_MAX) : f32_length(n.op);
    }
    if (expression_wide(format) && (instructions >> 15)) return 0;
    return instructions * 16;
}

int shader_expression(unsigned format, unsigned inputs, unsigned count, const struct shader_node *nodes,
                      const u32 *repeat, u32 width, u32 rows, u32 *code, u32 *state)
{
    if (format == EX_I32_SCALE) return scale_code(repeat[1], width, rows, code, state);
    /* Half values need two unpack/compute/convert passes and one pack.
     * Binary32 computes directly on the loaded register. */
    int half = format == EX_F16;
    uint8_t last[256] = {0}, reg[256];
    for (unsigned i = 0; i < count; ++i) {
        last[nodes[i].a] = inputs + i;
        last[nodes[i].b] = inputs + i;
        last[nodes[i].c] = inputs + i;
    }
    u32 *p = code, used = 0, temps = FIRST_VALUE;
    u32 low = 2 * (inputs + 1);
    int scales = expression_scales(count, nodes);
    unsigned angles = trig_vectors(count, nodes), divide = division_vectors(format, count, nodes);
    int wide = expression_wide(format);
    if (wide) p += WIDE_START_WORDS;
    for (unsigned i = 0; i < inputs + count; ++i) {
        if (!last[i] && i + 1 != inputs + count) return 0;
        if (i >= inputs) {
            struct shader_node n = nodes[i - inputs];
            for (u32 r = 1; half && r <= 2; ++r) {
                lanes(p, r, low + 4*(r-1), reg[n.a], reg[n.a]);
                p += 4;
                if (n.op <= EX_MAX) {
                    lanes(p, 3, low + 4*(r-1), reg[n.b], reg[n.b]);
                    p += 4;
                }
                alu(p, n.op, r, r, 3, 0);
                shader_convert_half(p + 4, r);
                p += 8;
            }
            if (last[n.a] == i) used &= ~(1u << reg[n.a]);
            if (last[n.b] == i) used &= ~(1u << reg[n.b]);
            if (last[n.c] == i) used &= ~(1u << reg[n.c]);
        }
        unsigned dst = FIRST_VALUE;
        while (used & (1u << dst)) ++dst;
        if (dst == (wide ? FIRST_VALUE + PAIR : TEMPS)) return 0;
        used |= 1u << dst;
        reg[i] = dst;
        if (temps <= dst) temps = dst + 1;
        /* The dispatch is two-dimensional, so z always selects zero. */
        if (wide && i < inputs) {
            p = wide_io(p, 2*i, dst, dst+PAIR, 0, repeat[i]);
            continue;
        }
        if (i < inputs) {
            const u32 coords[] = {XYYY, ZZZZ, XZZZ, 0x56 /* zyyy */};
            image(p, 0, 2*i, dst, format, coords[repeat[i]]);
        }
        else if (half) lanes(p, dst, low + 8, 1, 2);
        else if (expression_integer(format)) {
            struct shader_node n = nodes[i - inputs];
            if (division(n.op))
                p = integer_division(p, (p-code)/4, format, n.op, dst, reg[n.a], reg[n.b]) - 4;
            else if (n.op == EX_POW)
                p = integer_power(p, (p-code)/4, wide, dst, reg[n.a], reg[n.b]) - 4;
            else if (n.op == EX_MODSHIFT)
                p = integer_modshift(code, p, dst, reg[n.a], reg[n.b], reg[n.c]) - 4;
            else if (wide) p = wide_alu(p, format, n.op, dst, reg[n.a], reg[n.b], reg[n.c], n.a >= inputs);
            else p = integer_alu(p, format, n.op, dst, reg[n.a], reg[n.b], reg[n.c]);
        }
        else {
            struct shader_node n = nodes[i - inputs];
            if (expression_classifies(n.op)) {
                /* Drop the sign for both-sign tests. Unsigned values above
                 * the shifted infinity code are NaNs. CMP writes FP32 0 or
                 * 1, so both Where and a final mask use the normal path. */
                unsigned kind = n.op - EX_ISNAN; /* t1 lane identifies the test. */
                int base = SP_BASE + 4*(low+scales+angles+divide);
                p = word_imm(p, LSHIFT, 4+kind, 4*reg[n.a], kind < 2);
                p = coordinate(p, CMP, 4*dst, 4+kind, base+(kind ? kind-1 : 0), base+3);
                p[-4] |= (kind ? EQ : GT) << 6;
                continue;
            }
            if (trig(n.op)) {
                p = trigonometric(p, n.op, 4*dst, 4*reg[n.a], SP_BASE+4*(low+scales));
                continue;
            }
            if (expression_remainder_op(n.op)) {
                int mode = n.op == EX_FLOOR_MOD ? 2 : n.op == EX_MOD;
                p = remainder_code(code, p, mode, 4*dst, 4*reg[n.a], 4*reg[n.b],
                                   SP_BASE+4*(low+scales+angles));
                continue;
            }
            if (n.op == EX_DIV_RN) {
                p = division_rn(p, 4*dst, 4*reg[n.a], 4*reg[n.b], SP_BASE+4*(low+scales+angles));
                continue;
            }
            u32 *first = p;
            /* Compute Sign with the same comparisons as a mask. */
            if (n.op == EX_SIGN) {
                for (u32 r = 1; r <= 2; ++r, p += 4) {
                    vector(p, SET | r << 6, r, reg[n.a], 0, 0);
                    shader_source(p, 1, IMMEDIATE, 0, 0);
                }
            }
            if (n.op >= EX_DIV) p = math_alu(p, n.op, dst, reg[n.a], reg[n.b], 4*low);
            else {
                alu(p, n.op, dst, reg[n.a], reg[n.b], reg[n.c]);
                p += 4;
            }
            /* SDK requests denormals. A733 ALU still flushes. */
            for (; first < p; first += 4) first[1] |= 1u << 10;
            continue;
        }
        p += 4;
        if (format == EX_BOOL && i < inputs) p = boolean_load(p, dst);
        if (extensions(format) && i + 1 < inputs + count) p = extend(p, format, dst);
    }
    unsigned out = expression_result(format, nodes[count-1].op);
    u32 result = reg[inputs+count-1];
    if (format == EX_F32_MASK) {
        /* SET returns binary32 zero or one. Store its integer value. */
        shader_instruction(p, F2IRND, I32, result, 1);
        shader_source(p, 0, TEMP, result, XYZW);
        p += 4;
    }
    if (expression_wide(out)) p = wide_io(p, 2*inputs, result, result+PAIR, 1, 0) - 4;
    else image(p, 1, 2*inputs, result, out, XYYY);
    u32 instructions = (p - code) / 4 + 1;
    if (wide) {
        wide_start(code, 4*low, 2*inputs, width, instructions);
        temps += PAIR;
    }
    memset(p + 4, 0, (-instructions & 15) * 16);

    p = shader_prologue(state);
    u32 lanes_per_thread = half ? 8 : 1;
    for (u32 i = 0; i <= inputs; ++i) {
        u32 view = i == inputs ? READ_MATRIX : repeat[i];
        u32 w = view == READ_SCALAR || view == READ_COLUMN ? lanes_per_thread : width;
        u32 h = view == READ_SCALAR || view == READ_ROW ? 1 : rows;
        p = image_state(p, i, i == inputs ? out : format, w, h);
    }
    for (u32 i = 0; half && i < 3; ++i) {
        u32 m[16] = {0};
        shader_half_mapping(m, 4*i, i == 2);
        for (u32 j = 0; j < 16; j += 4) p = shader_uniform(p, 4*low + 16*i + j, m + j);
    }
    if (wide) {
        wide_grid(&width, &rows);
        p = shader_uniform(p, 4*low, (u32[]){width,0,0,0});
    } else if (scales) {
        p = shader_uniform(p, 4*low, (u32[]){LOG2_E,LN_2,0,0});
        if (scales > 1) {
            u32 coeff[4*ERF_VECTORS];
            memcpy(coeff, erf_coeff, sizeof coeff);
            for (unsigned i = 0; i < ERF_VECTORS; ++i)
                p = shader_uniform(p, 4*(low+1+i), coeff+4*i);
        }
    }
    if (angles) {
        u32 coeff[4*TRIG_VECTORS];
        memcpy(coeff, trig_coeff, sizeof coeff);
        memcpy(coeff+22, sin_coeff+4, 6*sizeof(u32));
        for (unsigned i = 0; i < TRIG_VECTORS; ++i)
            p = shader_uniform(p, 4*(low+scales+i), coeff+4*i);
        scales += TRIG_VECTORS;
    }
    if (divide) {
        u32 slot = 4*(low+scales);
        p = shader_uniform(p, slot, (u32[]){0x80000000,UINT32_MAX,0x7fffff,0x800000});
        p = shader_uniform(p, slot+4, (u32[]){0xc0000000,0x7f800000,255+149,512+254});
        p = shader_uniform(p, slot+8, (u32[]){0x7fffffff,512,27,1});
    }
    if (class_vectors(count, nodes))
        p = shader_uniform(p, 4*(low+scales+divide), (u32[]){0xff000000,0x7f800000,0xff800000,0x3f800000});
    u32 y = shader_group(rows);
    shader_dispatch_group(shader_setup(p), instructions, temps, lanes_per_thread, y, 1,
                          (width-1)/(4*lanes_per_thread)+1, rows/y, 1);
    return instructions * 16 == shader_expression_bytes(format, inputs, count, nodes);
}

/* Each thread handles one contiguous row. Treat each row as a plane
 * with a byte stride so the image width never limits the loop count.
 * t0.x is the row, t0.y is zero and t0.z holds the current address. */
static u32 *row_io(u32 *p, u32 port, u32 reg)
{
    return word_io(p, port, reg, port == OUTPUT, 0, 0xa5); /* yyzz */
}

static u32 *row_base(u32 *p, u32 port)
{
    enum { IMADLO = 0x4c };
    shader_instruction(p, IMADLO, I32, 0, 4);
    shader_source(p, 0, TEMP, 0, 0);
    shader_source(p, 1, UNIFORM, port + 1, 0);
    shader_source(p, 2, UNIFORM, port, 0);
    return p + 4;
}

/* Each thread owns C[batch,row,col]. The loop reads A along its row
 * and B down its column. A shared matrix has a zero batch stride.
 * Image coordinates are (0,0) with an explicit address, so K does not
 * have to fit an image dimension and padding never enters a product. */
static u32 *matrix_address(u32 *p, u32 coord, u32 index, u32 stride)
{
    shader_instruction(p, 0x4c, I32, 1, 1u << coord); /* IMADLO */
    shader_source(p, 0, TEMP, 0, index);
    scalar(p, 1, stride);
    if (index == ZZZZ) scalar(p, 2, 8*coord); /* matrix base */
    else shader_source(p, 2, TEMP, 1, coord * 0x55);
    return p + 4;
}

static u32 *matrix_io(u32 *p, u32 port, u32 reg)
{
    return word_io(p, port, reg, port == 4, 1, 0xf | (port/2 * 0x50)); /* wwxx, wwyy, wwzz */
}

/* One raw 16-byte read supplies four contiguous FP32 weights. The column
 * offset is already in t1.y, so the image coordinates stay at zero. */
static u32 *matrix_load4(u32 *p)
{
    shader_instruction(p, 0x34, U8, 3, 0);
    p[0] |= 15u << 27;
    shader_source(p, 0, UNIFORM, 2, XYZW);
    shader_source(p, 1, TEMP, 1, 0x5f); /* wwyy */
    literal(p, 0);
    return p + 4;
}

int shader_matmul(u32 rows, u32 k, u32 cols, u32 batch, u32 batches_a, u32 batches_b, int integer, int bias,
                   u32 *code, u32 *state)
{
    enum { BRANCH = 0x16, YYYY = 0x55, PARAM = 24 };
    int vec4 = shader_matmul_vec4(integer, bias, cols);
    u32 bytes = shader_matmul_bytes(integer, bias, cols, rows, batch);
    memset(code, 0, (bytes + 255) & ~255u);
    u32 grid[] = {vec4 ? cols/4 : cols, rows, batch};
    u32 *start = shader_grid(code, grid);
    shader_instruction(start, BRANCH, I32, UINT32_MAX, 0);
    start[0] |= 3u << 6; /* padded column >= cols (or cols/4) */
    shader_source(start, 0, TEMP, 0, 0);
    scalar(start, 1, PARAM+4);
    shader_instruction(start+4, MOV, I32, 1, 8);
    shader_source(start+4, 2, IMMEDIATE, 0, 0);
    u32 *p = start + 8;
    for (unsigned n = 0; n < 3; ++n) {
        p = matrix_address(p, n, ZZZZ, PARAM+n);
        p = matrix_address(p, n, n == 1 ? 0 : YYYY, n == 1 ? PARAM+3 : 8*n+1);
    }
    p = matrix_address(p, 2, 0, PARAM+3);
    /* W in t0 holds the exclusive end address for the A row. */
    shader_instruction(p, ADD, I32, 0, 8);
    shader_source(p, 0, TEMP, 1, 0);
    scalar(p, 2, PARAM+5);
    p += 4;
    shader_instruction(p, MOV, F32, 4, 15);
    shader_source(p, 2, IMMEDIATE, 0, 0);
    p += 4;
    u32 loop = (p-code)/4;
    p = matrix_io(p, 0, 2);
    p = vec4 ? matrix_load4(p) : matrix_io(p, 2, 3);
    if (integer) {
        /* IMADLO keeps the same low word for signed and unsigned inputs. */
        p = cast_op(p, 0x4c, I32, 4, 2, 3, 4);
    } else {
        if (vec4) {
            shader_instruction(p, MUL, F32, 2, 15);
            shader_source(p, 0, TEMP, 2, 0);
            shader_source(p, 1, TEMP, 3, XYZW);
            p += 4;
        } else p = vector(p, MUL, 2, 2, 3, 0);
        p = vector(p, ADD, 4, 4, 0, 2);
    }
    shader_instruction(p, ADD, I32, 1, 3);
    shader_source(p, 0, TEMP, 1, XYZW);
    shader_source(p, 2, UNIFORM, (PARAM+4)/4, 0xfe); /* zwww: 4, 4*cols */
    p += 4;
    shader_instruction(p, BRANCH, I32, UINT32_MAX, 0);
    p[0] |= 6u << 6; /* advance until A reaches its exclusive end */
    shader_source(p, 0, TEMP, 1, 0);
    shader_source(p, 1, TEMP, 0, 0xff);
    p[3] |= loop << 7;
    p += 4;
    /* The final B increment points at the bias row. Add it only after
     * the last rounded sum so cancellation cannot erase the bias. */
    if (bias) {
        p = vec4 ? matrix_load4(p) : matrix_io(p, 2, 3);
        p = vector(p, ADD, 4, 4, 0, 3);
    }
    if (vec4) {
        for (u32 i = 0; i < 4; ++i) {
            if (i) p = advance_word(p, 1);
            p = matrix_io(p, 4, 4);
            p[-1] = 0;
            shader_source(p-4, 2, TEMP, 4, i * 0x55);
        }
    } else p = matrix_io(p, 4, 4);
    u32 count = (p-code)/4;
    shader_grid_end(code, start, count);
    start[3] |= count << 7;

    p = shader_prologue(state);
    const u32 width[] = {k,cols,cols}, height[] = {rows*batches_a,k*batches_b+bias,rows*batch};
    for (unsigned n = 0; n < 3; ++n) {
        u32 pitch = 4*width[n];
        int packed = vec4 && n == 1;
        p = shader_uniform(p, 8*n, (u32[]){0,pitch,0x10000 | (packed ? pitch : 1),
                                           packed ? 0x444051f0 : 0x44405032});
        p = shader_uniform(p, 8*n+4, (u32[]){pitch,height[n],packed ? 0x10da10b0 : 0,0});
    }
    p = shader_uniform(p, PARAM, (u32[]){batches_a == 1 ? 0 : 4*rows*k,
                                        batches_b == 1 ? 0 : 4*k*cols, 4*rows*cols, vec4 ? 16 : 4});
    p = shader_uniform(p, PARAM+4, (u32[]){vec4 ? cols/4 : cols,4*k,4,4*cols});
    u32 y = shader_group(grid[1]), z = shader_group(grid[2]);
    shader_dispatch_group(shader_setup(p), count, 5, 1, y, z, (grid[0]+3)/4, grid[1]/y, grid[2]/z);
    return count * 16 == bytes;
}

/* z = image * outputs + channel. For d = outputs or outputs/group,
 * high(z * ceil(2^32/d)) gives floor(z/d). Rounding adds less than
 * z/2^32 < 1/d, the smallest possible gap to the next integer. */
static u32 reciprocal(u32 d)
{
    return d == 1 ? 0 : UINT32_MAX/d + 1;
}

static u32 *plane_index(u32 *p, u32 dst, u32 divisor, u32 scale)
{
    return divisor == 1 ? coordinate(p, MOV, dst, -1, -1, 2) : coordinate(p, SP_HIGH, dst, 2, scale, -1);
}

/* Floating SELECT flushes subnormal results on the A733. Compare signed
 * integer keys and move the original word, retaining the first tie.
 * For negative words, sign_bit - bits gives the negated magnitude. */
static u32 *extreme(u32 *p, u32 cond, u32 win, u32 sample, u32 first, u32 second, u32 sign, u32 zero)
{
    for (unsigned i = 0; i < 2; ++i) {
        u32 x = i ? sample : win, key = i ? second : first;
        p = cast_op(p, ADD, I32, key, sign, 0, x);
        p[-1] |= 1u << 22;
        p = cast_op(p, MOV, I32, key, x, zero, x);
        p[-4] |= GE << 6;
    }
    p = cast_op(p, MOV, I32, win, second, first, sample);
    p[-4] |= cond << 6;
    return p;
}

/* One writer per output word. The scan visits matching updates in input
 * order, so reductions need neither atomics nor reads from the output.
 * Only a validated grid coordinate contributes to a memory address. */
u32 shader_scatter(struct npu_scatter s, u32 *code, u32 *state)
{
    /* Scalar lanes 11 through 16 hold the target tuple. Image loads
     * overwrite a full register, so keep their results above t4. */
    enum { X, BASE, QUOT, REM, ADDR, OUT, UPDATES, NIL, INDEX, END, VALUE, TARGET };
    enum { ACC = 5, LO, HI, KEY, OTHER };
    enum { AXIS = SP_BASE+32, MODE, TOTAL, SIGN, STEP_I, STEP_U, SPAN, CLEAR, DIM };
    int cells = s.axis < s.rank, wide = s.index == EX_I64;
    u32 depth = cells ? 1 : s.shape[0], width = wide ? 8 : 4;
    u32 grid[] = {s.total,1,1}, *skip[12], *copy[6], ns = 0, nc = 0;
    u32 *start = shader_grid(code, grid);
    u32 *p = spatial_branch(start, GE, X, TOTAL, 0);
    p = coordinate(p, MOV, NIL, -1, -1, CLEAR);
    p = coordinate(p, SP_MAD, ADDR, X, SP_BASE+1, SP_BASE);
    p = coordinate(p, SP_MAD, OUT, X, SP_BASE+1, SP_BASE+24);
    p = word_io(p, 0, ACC, 0, 1, 0x0f); /* wwxx */

    /* Unpack the destination once. For ScatterElements the unselected
     * axes give a base in the smaller update grid. For ScatterND the
     * trailing axes give the column inside each updated slice. */
    u32 dims[6][4] = {0}, stride = 1, step = 1;
    p = coordinate(p, MOV, BASE, -1, -1, NIL);
    for (u32 d = 0; d < s.rank; ++d) {
        int indexed = cells ? d == s.axis : d >= s.rank-depth;
        u32 size = s.sizes[d], limit = cells ? s.shape[d] : size;
        u32 param = DIM+4*d, *u = dims[d];
        u[0] = size;
        u[1] = limit;
        u[2] = stride;
        /* For 2^k < size <= 2^(k+1), round 2^(32+k)/size up.
         * X < 2^30, so the quotient error is below 1/size. */
        u32 shift = 0;
        while ((size-1) >> (shift+1)) ++shift;
        if (size == 1) p = coordinate(p, MOV, REM, -1, -1, NIL);
        else {
            u[3] = ((UINT64_C(1) << (32+shift)) + size-1) / size;
            p = coordinate(p, SP_HIGH, QUOT, X, param+3, -1);
            if (shift) p = word_imm(p, RSHIFT, QUOT, QUOT, shift);
            p = coordinate(p, MULLO, REM, QUOT, param, -1);
            p = word_sub(p, REM, X, REM);
            p = coordinate(p, MOV, X, -1, -1, QUOT);
        }
        if (indexed) {
            u32 i = cells ? 0 : s.rank-1-d;
            p = coordinate(p, MOV, TARGET+i, -1, -1, REM);
            step = stride;
        } else {
            if (limit < size) {
                copy[nc++] = p;
                p = spatial_branch(p, GE, REM, param+1, 0);
            }
            p = coordinate(p, SP_MAD, BASE, REM, param+2, BASE);
        }
        if (cells || !indexed) stride *= limit;
    }
    p = coordinate(p, SP_MAD, UPDATES, BASE, SP_BASE+17, SP_BASE+16);
    p = coordinate(p, SP_MAD, INDEX, cells ? BASE : NIL, SP_BASE+9, SP_BASE+8);
    p = coordinate(p, ADD, END, INDEX, -1, SPAN);
    u32 loop = (p-code)/4;
    for (u32 i = 0; i < depth; ++i) {
        u32 dim = DIM + 4*(cells ? s.axis : s.rank-1-i);
        p = word_imm(p, ADD, ADDR, INDEX, i*width);
        p = word_io(p, 2, LO, 0, 1, 0x0f);
        if (wide) {
            /* All valid coordinates fit INT32. Require sign extension. */
            p = word_imm(p, ADD, ADDR, ADDR, 4);
            p = word_io(p, 2, HI, 0, 1, 0x0f);
            p = cast_op(p, RSHIFT, I32, KEY, LO, 0, 0);
            literal(p-4, 31);
            skip[ns++] = p;
            p = spatial_branch(p, NE, 4*HI, 4*KEY, 0);
        }
        /* A target t accepts only t and t-size. */
        p = coordinate(p, ADD, VALUE, 4*LO, -1, dim);
        p = word_if(p, LT, VALUE, 4*LO, SIGN, 4*LO);
        skip[ns++] = p;
        p = spatial_branch(p, NE, VALUE, TARGET+i, 0);
    }
    p = word_io(p, 4, LO, 0, 1, 0xaf); /* wwzz */
    int fp = s.format == EX_F32;
    u32 type = fp ? F32 : s.format == EX_I32 ? I32 : U32;
    if (s.mode == SCATTER_NONE) p = cast_op(p, MOV, U32, ACC, 0, 0, LO);
    else if (s.mode == SCATTER_ADD) p = cast_op(p, ADD, type, ACC, ACC, 0, LO);
    else if (s.mode == SCATTER_MUL) p = cast_op(p, fp ? MUL : MULLO, type, ACC, ACC, LO, 0);
    else {
        u32 cond = s.mode == SCATTER_MAX ? GT : LT;
        if (fp) p = extreme(p, cond, ACC, LO, KEY, OTHER, SIGN-SP_BASE, CLEAR-SP_BASE);
        else {
            p = cast_op(p, MOV, type, ACC, LO, ACC, LO);
            p[-4] |= cond << 6;
        }
    }
    for (u32 i = 0; i < ns; ++i) skip[i][3] |= (p-code)/4 << 7;
    p = coordinate(p, ADD, INDEX, INDEX, -1, STEP_I);
    p = coordinate(p, ADD, UPDATES, UPDATES, -1, STEP_U);
    p = spatial_branch(p, NE, INDEX, END, loop);
    for (u32 i = 0; i < nc; ++i) copy[i][3] |= (p-code)/4 << 7;
    p = word_io(p, 6, ACC, 1, 1, 0x5f); /* wwyy */
    u32 count = (p-code)/4;
    shader_grid_end(code, start, count);
    start[3] |= count << 7;

    p = shader_prologue(state);
    u32 lengths[] = {s.total,s.indices,s.updates,s.total};
    for (u32 j = 0; j < 4; ++j) {
        u32 cell = j == 1 ? width : 4;
        p = shader_uniform(p, 8*j, (u32[]){0,cell,0x10000 | cell/4,0x44405032});
        p = shader_uniform(p, 8*j+4, (u32[]){cell,lengths[j],0,0});
    }
    u32 delta = (cells ? step : depth)*width;
    u32 scans = cells ? s.shape[s.axis] : s.indices/depth;
    p = shader_uniform(p, 32, (u32[]){s.axis,s.mode,s.total,0x80000000});
    p = shader_uniform(p, 36, (u32[]){delta,4*step,delta*scans,0});
    for (u32 d = 0; d < 6; ++d) p = shader_uniform(p, 40+4*d, dims[d]);
    u32 y = shader_group(grid[1]);
    shader_dispatch_group(shader_setup(p), count, OTHER+1, 1, y, 1, (grid[0]+3)/4, grid[1]/y, 1);
    return count*16;
}

/* A 1x1 projection shares an input vector across adjacent filters in
 * the same group. Broadcast OIHW weights, keeping the original order
 * of separate FP32 products and sums, then add the bias once. */
static u32 projection(struct npu_spatial s, u32 *code, u32 *state)
{
    /* Z is dead once RESULT, INPUT_PTR and FILTER are derived, so END
     * reuses t0.z. Filter pointers span t1.xyz (with NIL in t1.w) and
     * t2.x (with NIL2 in t2.w) so every explicit load keeps (0,0) in
     * its own coordinate register. */
    enum { X, Y, Z, INPUT_PTR,
           FILTER, SECOND, THIRD, NIL,
           FOURTH, RESULT, BIAS_ADDR, NIL2,
           END = Z };
    enum { SAMPLE = 3, PRODUCT, WEIGHT };
    enum { WIDTH = SP_PARAM, FOUR, PLANE, GROUP_BYTES, KERNEL = SP_PARAM+10,
           ONE, GROUP_RECIP, BATCH_RECIP, NEG_M, BIAS_OFFSET, CLEAR, STEP_BACK };
    u32 channels = s.c/s.group, outputs = s.m/s.group;
    u32 filters = outputs % 4 == 0 ? 4 : outputs % 2 == 0 ? 2 : 1, planes = s.n*s.m/filters;
    u32 sum = WEIGHT + filters;
    /* Fold consecutive rows into complete four-pixel vectors. */
    while (s.w % 4) { s.w *= 2; s.h /= 2; }
    int bias = s.mode == SP_FILTER_BIAS;
    u32 *p = spatial_branch(code, GE, X, WIDTH, 0);
    if (filters == 2) p = coordinate(p, ADD, Z, Z, -1, Z);
    else if (filters == 4) p = word_imm(p, LSHIFT, Z, Z, 2);
    p = coordinate(p, SP_MAD, RESULT, Z, PLANE, SP_BASE+16);
    p = plane_index(p, INPUT_PTR, outputs, GROUP_RECIP);
    p = coordinate(p, SP_MAD, INPUT_PTR, INPUT_PTR, GROUP_BYTES, SP_BASE);
    p = plane_index(p, FILTER, s.m, BATCH_RECIP);
    p = coordinate(p, SP_MAD, FILTER, FILTER, NEG_M, Z);
    p = coordinate(p, ADD, END, INPUT_PTR, -1, GROUP_BYTES);
    p = coordinate(p, MOV, NIL, -1, -1, CLEAR);
    if (filters == 4) p = coordinate(p, MOV, NIL2, -1, -1, CLEAR);
    if (bias) {
        p = coordinate(p, SP_MAD, BIAS_ADDR, FILTER, FOUR, SP_BASE+8);
        p = coordinate(p, ADD, BIAS_ADDR, BIAS_ADDR, -1, BIAS_OFFSET);
    }
    p = coordinate(p, SP_MAD, FILTER, FILTER, KERNEL, SP_BASE+8);
    if (filters >= 2) p = coordinate(p, ADD, SECOND, FILTER, -1, KERNEL);
    if (filters == 4) {
        p = coordinate(p, ADD, THIRD, SECOND, -1, KERNEL);
        p = coordinate(p, ADD, FOURTH, THIRD, -1, KERNEL);
    }
    for (u32 f = 0; f < filters; ++f) p = vector(p, MOV, sum+f, 0, 0, CLEAR-SP_BASE);

    u32 loop = (p-code)/4;
    for (u32 f = 0; f < filters; ++f)
        p = word_io(p, 2, WEIGHT+f, 0, f < 3 ? 1 : 2, f < 3 ? 0x0f + f*0x50 : 0x0f);
    p = word_io(p, 0, SAMPLE, 0, 0, 0xf4); /* xyww */
    for (u32 i = 1; i < 4; ++i) {
        p = coordinate(p, ADD, X, X, -1, ONE);
        p = word_io(p, 0, PRODUCT, 0, 0, 0xf4);
        p = coordinate(p, MOV, 4*SAMPLE+i, -1, -1, 4*PRODUCT);
    }
    p = coordinate(p, ADD, X, X, -1, STEP_BACK);
    for (u32 f = 0; f < filters; ++f) {
        shader_instruction(p, MUL, F32, PRODUCT, 15);
        shader_source(p, 0, TEMP, SAMPLE, XYZW);
        shader_source(p, 1, TEMP, WEIGHT+f, 0);
        p = vector(p+4, ADD, sum+f, sum+f, 0, PRODUCT);
    }
    shader_instruction(p, ADD, U32, 1, (1u << (filters < 4 ? filters : 3)) - 1);
    shader_source(p, 0, TEMP, 1, XYZW);
    scalar(p, 2, FOUR-SP_BASE);
    p += 4;
    if (filters == 4) p = coordinate(p, ADD, FOURTH, FOURTH, -1, FOUR);
    p = coordinate(p, ADD, INPUT_PTR, INPUT_PTR, -1, PLANE);
    p = spatial_branch(p, NE, INPUT_PTR, END, loop);
    if (bias) {
        p = coordinate(p, MOV, FILTER, -1, -1, BIAS_ADDR);
        for (u32 f = 0; f < filters; ++f) {
            if (f) p = coordinate(p, ADD, FILTER, FILTER, -1, FOUR);
            p = word_io(p, 2, WEIGHT+f, 0, 1, 0x0f);
        }
        for (u32 f = 0; f < filters; ++f) {
            shader_instruction(p, ADD, F32, sum+f, 15);
            shader_source(p, 0, TEMP, sum+f, XYZW);
            shader_source(p, 2, TEMP, WEIGHT+f, 0);
            p += 4;
        }
    }
    p = coordinate(p, MOV, INPUT_PTR, -1, -1, RESULT);
    for (u32 f = 0; f < filters; ++f) {
        if (f) p = coordinate(p, ADD, INPUT_PTR, INPUT_PTR, -1, PLANE);
        if (f) p = coordinate(p, ADD, X, X, -1, STEP_BACK);
        for (u32 i = 0; i < 4; ++i) {
            if (i) p = coordinate(p, ADD, X, X, -1, ONE);
            p = word_io(p, 4, sum+f, 1, 0, 0xf4);
            p[-1] = 0;
            shader_source(p-4, 2, TEMP, sum+f, i*0x55);
        }
    }
    u32 count = (p-code)/4;
    code[3] |= count << 7;

    p = shader_prologue(state);
    u32 plane = 4*s.w*s.h, kernel = 4*channels;
    for (u32 i = 0; i < 3; ++i) {
        u32 pitch = i == 1 ? 4*s.m : 4*s.w, rows = i == 1 ? 1 : s.h;
        u32 depth = i == 0 ? s.n*s.c : i == 1 ? channels+bias : s.n*s.m;
        p = shader_uniform(p, 8*i, (u32[]){0,pitch,rows << 16 | pitch/4,0x44405032});
        p = shader_uniform(p, 8*i+4, (u32[]){pitch*rows,depth,0,0});
    }
    /* Keep spatial geometry in the same uniform slots for decoding. */
    u32 params[28] = {s.w,4,plane,plane*channels,s.sw,s.sh,s.dw,s.dh,-s.left,-s.top,
                      kernel,1,reciprocal(outputs),reciprocal(s.m),-s.m,kernel*s.m,
                      0,-3u,0,0,s.kh,s.kw,s.group,s.mode};
    for (u32 i = 0; i < 28; i += 4) p = shader_uniform(p, 24+i, params+i);
    u32 y = shader_group(s.h), z = shader_group(planes);
    shader_dispatch_group(shader_setup(p), count, sum+filters, 4, y, z, (s.w+15)/16, s.h/y, planes/z);
    return count*16;
}

u32 shader_spatial(struct npu_spatial s, u32 *code, u32 *state)
{
    if (s.mode <= SP_FILTER_BIAS && s.kw == 1 && s.kh == 1 && s.sw == 1 && s.sh == 1 &&
        !s.top && !s.left && s.w == s.ow && s.h == s.oh &&
        s.w/shader_group(s.w) <= UINT16_MAX/4 && s.w*s.h % 4 == 0)
        return projection(s, code, state);

    /* t0.xy holds the origin. Once z has selected the group and
     * filter, t0.z holds the bottom edge. t1 and t3 each keep w zero
     * for explicit-address transfers. t2 tracks the nested loops. */
    enum { X, Y, Z, PAD, INPUT_BASE, FILTER, RESULT, NIL, COL, ROW, END, BIAS_ADDR,
           ROW_BASE, SAMPLE, RIGHT, BLANK, BOTTOM = Z };
    enum { WIDTH = SP_PARAM, HEIGHT, OW, FOUR, SX, SY, DX, DY, X0, Y0, XSPAN, YSPAN,
           PLANE, GROUP_BYTES, OUT_PLANE, KERNEL, GROUP_RECIP, BATCH_RECIP, NEG_M, BIAS_OFFSET,
           KH, KW, GROUP, MODE, INITIAL, GAIN, INCREMENT, CLEAR };
    int conv = s.mode <= SP_FILTER_BIAS;
    u32 channels = s.c/s.group, outputs = s.m/s.group, taps = s.kh*s.kw;
    /* As in ReduceMean, round the reciprocal before multiplying.
     * If both extreme windows fit, every window has the full area. */
    if (s.mode == SP_AVG && !s.left && !s.top &&
        (s.ow-1)*s.sw + (s.kw-1)*s.dw < s.w &&
        (s.oh-1)*s.sh + (s.kh-1)*s.dh < s.h) s.mode = SP_AVG_PAD;
    u32 *p = spatial_branch(code, GE, X, OW, 0);
    p = coordinate(p, MOV, NIL, -1, -1, CLEAR);
    p = coordinate(p, MOV, BLANK, -1, -1, CLEAR);
    p = coordinate(p, SP_MAD, RESULT, Z, OUT_PLANE, SP_BASE+16);
    p = coordinate(p, SP_MAD, RESULT, Y, SP_BASE+17, RESULT);
    p = coordinate(p, SP_MAD, RESULT, X, FOUR, RESULT);
    p = plane_index(p, INPUT_BASE, outputs, GROUP_RECIP);
    p = coordinate(p, SP_MAD, INPUT_BASE, INPUT_BASE, GROUP_BYTES, SP_BASE);
    if (conv) {
        if (channels > 1) p = coordinate(p, ADD, END, INPUT_BASE, -1, GROUP_BYTES);
        p = plane_index(p, FILTER, s.m, BATCH_RECIP);
        p = coordinate(p, SP_MAD, FILTER, FILTER, NEG_M, Z);
        if (s.mode == SP_FILTER_BIAS) {
            p = coordinate(p, SP_MAD, BIAS_ADDR, FILTER, FOUR, SP_BASE+8);
            p = coordinate(p, ADD, BIAS_ADDR, BIAS_ADDR, -1, BIAS_OFFSET);
        }
        p = coordinate(p, SP_MAD, FILTER, FILTER, KERNEL, SP_BASE+8);
    }
    p = coordinate(p, SP_MAD, X, X, SX, X0);
    p = coordinate(p, SP_MAD, Y, Y, SY, Y0);
    p = coordinate(p, ADD, RIGHT, X, -1, XSPAN);
    p = coordinate(p, ADD, BOTTOM, Y, -1, YSPAN);
    p = cast_op(p, MOV, F32, 6, 0, 0, INITIAL-SP_BASE);
    if (s.mode == SP_AVG) p = cast_op(p, MOV, I32, 7, 0, 0, CLEAR-SP_BASE);

    /* Iterate in OIHW order. Unsigned bounds also reject negative
     * coordinates. A padded tap advances the filter without a load. */
    u32 channel = (p-code)/4;
    p = coordinate(p, MOV, ROW, -1, -1, Y);
    u32 row = (p-code)/4;
    p = coordinate(p, MOV, COL, -1, -1, X);
    p = coordinate(p, SP_MAD, ROW_BASE, ROW, SP_BASE+1, INPUT_BASE);
    u32 col = (p-code)/4;
    p = spatial_branch(p, GE, ROW, HEIGHT, 0);
    p = spatial_branch(p, GE, COL, WIDTH, 0);
    p = coordinate(p, SP_MAD, SAMPLE, COL, FOUR, ROW_BASE);
    p = word_io(p, 0, 4, 0, 3, 0x5f); /* wwyy */
    if (conv) {
        p = matrix_io(p, 2, 5);
        p = vector(p, MUL, 4, 4, 5, 0);
    }
    if (s.mode == SP_MAX)
        p = extreme(p, GT, 6, 4, 5, 7, GAIN-SP_BASE, CLEAR-SP_BASE);
    else p = vector(p, ADD, 6, 6, 0, 4);
    if (s.mode == SP_AVG) p = cast_op(p, ADD, I32, 7, 7, 0, INCREMENT-SP_BASE);
    code[4*col+3] |= ((p-code)/4) << 7;
    code[4*col+7] |= ((p-code)/4) << 7;
    if (conv) p = coordinate(p, ADD, FILTER, FILTER, -1, FOUR);
    p = coordinate(p, ADD, COL, COL, -1, DX);
    p = spatial_branch(p, NE, COL, RIGHT, col);
    p = coordinate(p, ADD, ROW, ROW, -1, DY);
    p = spatial_branch(p, NE, ROW, BOTTOM, row);
    if (conv && channels > 1) {
        p = coordinate(p, ADD, INPUT_BASE, INPUT_BASE, -1, PLANE);
        p = spatial_branch(p, NE, INPUT_BASE, END, channel);
    }
    if (s.mode == SP_FILTER_BIAS) {
        p = coordinate(p, MOV, FILTER, -1, -1, BIAS_ADDR);
        p = matrix_io(p, 2, 5);
        p = vector(p, ADD, 6, 6, 0, 5);
    }
    /* The count fits signed 32 bits because each valid tap names a
     * distinct word in the input. Convert once after the reduction. */
    if (s.mode == SP_AVG) {
        p = cast_op(p, I2F, I32, 7, 7, 0, 0);
        p = cast_op(p, RCP, F32, 7, 0, 0, 7);
        p = cast_op(p, MUL, F32, 6, 6, 7, 0);
    } else if (s.mode == SP_AVG_PAD) p = cast_op(p, MUL, F32, 6, 6, GAIN-SP_BASE, 0);
    p = matrix_io(p, 4, 6);
    u32 count = (p-code)/4;
    code[3] |= count << 7;

    p = shader_prologue(state);
    u32 plane = 4*s.w*s.h, kernel = 4*taps*channels, planes = s.n*s.m;
    for (unsigned i = 0; i < 3; ++i) {
        if (i == 1 && !conv) continue;
        u32 pitch = i == 0 ? 4*s.w : i == 1 ? 4*s.m : 4*s.ow;
        u32 rows = i == 0 ? s.n*s.c*s.h : i == 1 ? taps*channels + (s.mode == SP_FILTER_BIAS) : planes*s.oh;
        p = shader_uniform(p, 8*i, (u32[]){0,pitch,0x10001,0x44405032});
        p = shader_uniform(p, 8*i+4, (u32[]){pitch,rows,0,0});
    }
    float gain = s.mode == SP_AVG_PAD ? 1.f/taps : 0;
    u32 params[] = {s.w,s.h,s.ow,4,s.sw,s.sh,s.dw,s.dh,-s.left,-s.top,s.kw*s.dw,s.kh*s.dh,
                    plane,plane*channels,4*s.ow*s.oh,kernel,reciprocal(outputs),reciprocal(s.m),-s.m,kernel*s.m,
                    s.kh,s.kw,s.group,s.mode,s.mode == SP_MAX ? 0xff800000 : 0,0,1,0};
    if (s.mode == SP_MAX) params[GAIN-SP_PARAM] = 0x80000000;
    else memcpy(params+(GAIN-SP_PARAM), &gain, 4);
    for (u32 i = 0; i < 28; i += 4) p = shader_uniform(p, 24+i, params+i);
    u32 y = shader_group(s.oh), z = shader_group(planes);
    shader_dispatch_group(shader_setup(p), count, 8, 1, y, z, (s.ow+3)/4, s.oh/y, planes/z);
    return count*16;
}

/* One thread per (outer, inner) pair. t0.xy are the input and output
 * cursors, t0.z stays zero and t0.w is the exclusive input end address.
 * A reverse scan can wrap the end address but never dereferences it.
 * A reduction scans packed rows and writes only their final sums. */
static u32 *scan_io(u32 *p, u32 port, u32 reg, int wide)
{
    int store = port == OUTPUT;
    u32 coords = store ? 0x5a : 0x0a; /* zzyy or zzxx */
    p = word_io(p, port, reg, store, 0, coords);
    if (!wide) return p;
    p = coordinate(p, ADD, store, store, -1, -1);
    literal(p-4, 4); /* high word */
    return word_io(p, port, reg+PAIR, store, 0, coords);
}

/* NT copies require forward spans. For reverse reads one thread moves
 * one raw element at (column, selected row, batch). The host checks both
 * endpoints before forming the signed byte step modulo 2^32. */
u32 shader_slice(u32 cell, u32 inner, u32 length, u32 outer, unsigned axis,
                 u32 first, u32 count, int32_t step, u32 *code, u32 *state)
{
    enum { CELL = SP_BASE+1, INNER = SP_BASE+16, START, STEP, PITCH, OUTPUT_PITCH = SP_BASE+23 };
    u32 grid[] = {inner, count, outer}, stride = inner*cell;
    u32 *start = shader_grid(code, grid);
    u32 *p = spatial_branch(start, GE, 0, INNER, 0);
    p = coordinate(p, SP_MAD, 3, 1, STEP, START);
    p = coordinate(p, SP_MAD, 3, 2, PITCH, 3);
    p = coordinate(p, SP_MAD, 3, 0, CELL, 3);
    p = coordinate(p, SP_MAD, 1, 1, INNER, 0);
    p = coordinate(p, SP_MAD, 1, 1, CELL, SP_BASE+4*OUTPUT);
    p = coordinate(p, SP_MAD, 1, 2, OUTPUT_PITCH, 1);
    p = coordinate(p, ADD, 0, 3, -1, SP_BASE+4*INPUT);
    p = word_imm(p, MOV, 2, -1, 0);
    for (u32 port = INPUT; port <= OUTPUT; port += 2) {
        if (cell >= 4) {
            p = scan_io(p, port, 1, cell == 8);
        } else {
            int store = port == OUTPUT;
            shader_instruction(p, store ? 0x35 : 0x34, cell == 1 ? U8 : I16, store ? UINT32_MAX : 1, 0);
            shader_source(p, 0, UNIFORM, port, XYZW);
            shader_source(p, 1, TEMP, 0, store ? 0x5a : 0x0a);
            if (store) {
                p[0] |= 1u << 11;
                shader_source(p, 2, TEMP, 1, XYZW);
            } else literal(p, 0);
            p += 4;
        }
    }
    u32 instructions = (p-code)/4;
    shader_grid_end(code, start, instructions);
    start[3] |= instructions << 7;

    p = shader_prologue(state);
    for (u32 port = INPUT; port <= OUTPUT; port += 2) {
        u32 depth = inner*outer*(port == INPUT ? length : count);
        p = plane_state(p, port, cell, depth);
    }
    p = shader_uniform(p, 16, (u32[]){inner,first*stride,step*stride,length*stride});
    p = shader_uniform(p, 20, (u32[]){axis,first,step,count*stride});
    u32 y = shader_group(grid[1]), z = shader_group(grid[2]);
    shader_dispatch_group(shader_setup(p), instructions, cell == 8 ? 2+PAIR : 2, 1, y, z,
                          (grid[0]+3)/4, grid[1]/y, grid[2]/z);
    return instructions*16;
}

u32 shader_scan(unsigned format, u32 count, const u32 *sizes, unsigned axis,
                unsigned reverse, unsigned exclusive, unsigned product, u32 rows, u32 inner,
                u32 *code, u32 *state)
{
    enum { CELL = SP_BASE+1, INNER = SP_BASE+16, START, STEP, SPAN, PITCH = SP_BASE+23 };
    enum { SUM = 4, SAMPLE = 5 };
    u32 cell = expression_cell(format);
    if (!cell || !count || count > UINT32_MAX / cell || product > 1 ||
        (rows && (product || !inner || count % rows || rows % inner))) return 0;
    if (!rows) {
        inner = 1;
        for (unsigned i = 0; i < axis; ++i) inner *= sizes[i];
    }
    u32 length = rows ? count/rows : sizes[axis];
    u32 outer = count / length / inner, stride = inner*cell, pitch = length*stride;
    int wide = cell == 8, strided = rows && inner > 1;
    u32 width = rows && !strided ? rows : inner, grid[] = {width, rows && !strided ? 1 : outer, 1};
    u32 *start = shader_grid(code, grid);
    u32 *p = spatial_branch(start, GE, 0, INNER, 0);
    if (rows && !strided) {
        p = coordinate(p, SP_MAD, 1, 0, CELL, SP_BASE+4*OUTPUT);
        p = coordinate(p, SP_MAD, 0, 0, PITCH, SP_BASE+4*INPUT);
    } else if (strided) {
        p = coordinate(p, SP_MAD, 3, 0, CELL, SP_BASE+4*OUTPUT);
        p = coordinate(p, SP_MAD, 0, 0, CELL, SP_BASE+4*INPUT);
        p = coordinate(p, SP_MAD, 0, 1, PITCH, 0);
        p = coordinate(p, SP_MAD, 1, 1, START, 3);
    } else {
        p = coordinate(p, SP_MAD, 0, 0, CELL, START);
        p = coordinate(p, SP_MAD, 0, 1, PITCH, 0);
        p = coordinate(p, ADD, 1, 0, -1, SP_BASE+4*OUTPUT);
        p = coordinate(p, ADD, 0, 0, -1, SP_BASE+4*INPUT);
    }
    p = coordinate(p, ADD, 3, 0, -1, SPAN);
    if (product) {
        p = word_imm(p, MOV, 4*SUM, -1, 1);
        if (format == EX_F32) p = coordinate(p, I2F, 4*SUM, 4*SUM, -1, -1);
    } else p = coordinate(p, MOV, 4*SUM, -1, -1, 2);
    if (wide) p = coordinate(p, MOV, 4*(SUM+PAIR), -1, -1, 2);

    u32 loop = (p-code)/4;
    p = scan_io(p, INPUT, SAMPLE, wide);
    if (exclusive) p = scan_io(p, OUTPUT, SUM, wide);
    if (wide) p = wide_alu(p, format, product ? EX_MUL : EX_ADD, SUM, SUM, SAMPLE, 0, 0) + 4;
    else if (product) p = cast_op(p, format == EX_F32 ? MUL : MULLO, format == EX_F32 ? F32 : U32, SUM, SUM, SAMPLE, 0);
    else p = cast_op(p, ADD, format == EX_F32 ? F32 : U32, SUM, SUM, 0, SAMPLE);
    if (!exclusive && !rows) p = scan_io(p, OUTPUT, SUM, wide);
    shader_instruction(p, ADD, I32, 0, rows ? 1 : 3);
    shader_source(p, 0, TEMP, 0, XYZW);
    scalar(p, 2, STEP-SP_BASE);
    p = spatial_branch(p+4, NE, 0, 3, loop);
    if (rows) p = scan_io(p, OUTPUT, SUM, wide);
    u32 instructions = (p-code)/4;
    if (instructions > 32) return 0;
    shader_grid_end(code, start, instructions);
    start[3] |= instructions << 7;

    p = shader_prologue(state);
    for (u32 port = INPUT; port <= OUTPUT; port += 2) {
        p = shader_uniform(p, port*4, (u32[]){0,cell,0x10000 | cell/4,0x44405032});
        u32 depth = port == OUTPUT && rows ? rows : count;
        p = shader_uniform(p, port*4+4, (u32[]){cell,depth,0,0});
    }
    /* Each moving wide cursor has already advanced to the high word. */
    u32 step = (reverse ? -stride : stride) - (wide ? 4 : 0);
    p = shader_uniform(p, 16, (u32[]){width,strided ? stride : reverse ? pitch-stride : 0,
                                      step,reverse ? -pitch : pitch});
    p = shader_uniform(p, 20, (u32[]){strided ? inner : axis,reverse,exclusive,pitch});
    u32 y = shader_group(grid[1]), z = shader_group(grid[2]);
    shader_dispatch_group(shader_setup(p), instructions, wide ? 6+PAIR : 6, 1, y, z, (grid[0]+3)/4, grid[1]/y, grid[2]/z);
    return instructions*16;
}

/* One serial thread scans length int32 flags in ascending order, writes
 * each selected index into the output prefix and fills the remaining
 * capacity with zeros. Every slot is written once and stays in bounds. */
u32 shader_compact(u32 length, u32 *code, u32 *state)
{
    enum { ONE = SP_BASE+16, SPAN = SP_BASE+19 };
    enum { IDX = 1, SAMPLE = 2, OUT_END = 3 };
    if (!length || length > UINT32_MAX / 4 || !code || !state) return 0;
    u32 bytes = 4 * length;
    u32 *start = spatial_branch(code, GE, 0, ONE, 0);
    u32 *p = coordinate(start, MOV, 0, -1, -1, SP_BASE+4*INPUT);
    p = coordinate(p, MOV, 1, -1, -1, SP_BASE+4*OUTPUT);
    p = word_imm(p, MOV, 2, -1, 0);
    p = coordinate(p, ADD, 3, 0, -1, SPAN);
    p = coordinate(p, ADD, 4*OUT_END, 1, -1, SPAN);
    p = coordinate(p, MOV, 4*IDX, -1, -1, 2);

    u32 loop = (p-code)/4;
    p = scan_io(p, INPUT, SAMPLE, 0);
    u32 *skip = p;
    p = spatial_branch(p, EQ, 4*SAMPLE, 2, 0);
    p = scan_io(p, OUTPUT, IDX, 0);
    p = word_imm(p, ADD, 1, 1, 4);
    skip[3] |= (p-code)/4 << 7;
    p = word_imm(p, ADD, 0, 0, 4);
    p = word_imm(p, ADD, 4*IDX, 4*IDX, 1);
    p = spatial_branch(p, NE, 0, 3, loop);

    u32 *done = p;
    p = spatial_branch(p, EQ, 1, 4*OUT_END, 0);
    p = coordinate(p, MOV, 4*IDX, -1, -1, 2);
    u32 tail = (p-code)/4;
    p = scan_io(p, OUTPUT, IDX, 0);
    p = word_imm(p, ADD, 1, 1, 4);
    p = spatial_branch(p, NE, 1, 4*OUT_END, tail);

    u32 instructions = (p-code)/4;
    if (instructions > 32) return 0;
    code[3] |= instructions << 7;
    done[3] |= instructions << 7;

    p = shader_prologue(state);
    for (u32 port = INPUT; port <= OUTPUT; port += 2)
        p = plane_state(p, port, 4, length);
    p = shader_uniform(p, 16, (u32[]){1, 0, 4, bytes});
    p = shader_uniform(p, 20, (u32[]){length, 0, 0, bytes});
    shader_dispatch_group(shader_setup(p), instructions, OUT_END+1, 1, 1, 1, 1, 1, 1);
    return instructions*16;
}

/* Sort (key, index) pairs so that either direction retains the first tie.
 * The index occupies x, the low and high key words occupy y and z.
 * Compare unsigned words from least to most significant. */
enum { SAMPLE_KEY = 1, RAW = 2, SWAP = 3, LIMIT_KEY = 5, FIRST_KEY = 6, CHUNK = TEMPS-FIRST_KEY,
       COLUMN = 16, WRITTEN, BEFORE, NEGATIVE, THREADS = SP_BASE+16, STRIDE, STEP, LENGTH,
       K = SP_BASE+22, FLIP, SIGN_BIT, WORST, INVERT, INPUT_PITCH, OUTPUT_PITCH };

static u32 *precedes(u32 *p, u32 other, int wide)
{
    p = coordinate(p, CMP, BEFORE, 4*SAMPLE_KEY, 4*other, -1);
    p[-4] |= LT << 6;
    literal(p-4, 1);
    for (int i = 1; i <= 1 + wide; ++i) {
        int x = 4*SAMPLE_KEY+i, y = 4*other+i;
        p = word_if(p, GT, BEFORE, x, y, 2);
        p = word_if(p, LT, BEFORE, x, y, WORST);
    }
    return p;
}

static u32 *key_move(u32 *p, u32 dst, u32 src, int replace)
{
    shader_instruction(p, MOV, U32, dst, 7);
    if (replace) {
        p[0] |= NE << 6;
        shader_source(p, 0, TEMP, BEFORE/4, ZZZZ);
        shader_source(p, 1, TEMP, 0, ZZZZ);
    }
    shader_source(p, 2, TEMP, src, XYZW);
    return p+4;
}

/* One thread per (outer, inner). Keep up to eight winners in registers.
 * For larger K start each new scan just beyond the previous (key, index)
 * boundary. Neither an input-sized scratch buffer nor output reads are needed. */
u32 shader_topk(unsigned format, u32 count, const u32 *sizes, unsigned axis, u32 k, unsigned largest,
                u32 *code, u32 *state)
{
    u32 inner = 1, length = sizes[axis], cell = expression_cell(format);
    for (unsigned i = 0; i < axis; ++i) inner *= sizes[i];
    u32 outer = count / length / inner, width = k < CHUNK ? k : CHUNK;
    int wide = cell == 8, repeat = k > width;
    /* t0.xy hold row addresses, z stays zero and w is the input cursor. */
    /* Dispatch contiguous rows along x when there is no inner axis.
     * Otherwise three lanes of every group would be inactive. */
    u32 threads = inner == 1 ? outer : inner, rows = inner == 1 ? 1 : outer;
    u32 grid[] = {threads,rows,1};
    u32 *start = shader_grid(code, grid);
    u32 *p = spatial_branch(start, GE, 0, THREADS, 0);
    p = coordinate(p, SP_MAD, 3, 0, inner == 1 ? INPUT_PITCH : SP_BASE+1, SP_BASE);
    p = coordinate(p, SP_MAD, 0, 0, inner == 1 ? OUTPUT_PITCH : SP_BASE+9, SP_BASE+8);
    p = coordinate(p, SP_MAD, 0, 1, OUTPUT_PITCH, 0);
    p = coordinate(p, SP_MAD, 1, 1, INPUT_PITCH, 3);
    if (repeat) {
        p = coordinate(p, MOV, WRITTEN, -1, -1, 2);
        shader_instruction(p, MOV, U32, LIMIT_KEY, 7);
        shader_source(p, 2, TEMP, 0, ZZZZ);
        p += 4;
    }
    u32 batch = (p-code)/4;
    p = coordinate(p, MOV, COLUMN, -1, -1, 2);
    p = coordinate(p, MOV, 3, -1, -1, 1);
    for (u32 i = 0; i < width; ++i, p += 4) {
        shader_instruction(p, MOV, U32, FIRST_KEY+i, 7);
        scalar(p, 2, WORST-SP_BASE);
    }
    u32 loop = (p-code)/4;
    p = word_io(p, INPUT, RAW, 0, 0, 0xfa); /* zzww */
    p = coordinate(p, MOV, 4*SAMPLE_KEY, -1, -1, COLUMN);
    if (wide) {
        p = coordinate(p, XOR, 4*SAMPLE_KEY+1, 4*RAW, -1, INVERT);
        p = word_imm(p, ADD, 3, 3, 4);
        p = word_io(p, INPUT, RAW, 0, 0, 0xfa);
    }
    if (format == EX_F32) {
        /* sign_bit - bits maps negatives to signed order and -0 to 0. */
        p = word_sub(p, NEGATIVE, SIGN_BIT, 4*RAW);
        p = word_if(p, GE, 4*RAW, 4*RAW, SIGN_BIT, NEGATIVE);
    }
    p = coordinate(p, XOR, 4*SAMPLE_KEY+1+wide, 4*RAW, -1, FLIP);
    u32 *skip = NULL;
    if (repeat) {
        skip = precedes(p, LIMIT_KEY, wide);
        p = spatial_branch(skip, NE, BEFORE, 2, 0);
    }
    /* Once the register set fills, most candidates need just the
     * comparison with the worst retained key. */
    u32 *reject = NULL;
    if (width > 1 && length > width) {
        reject = precedes(p, FIRST_KEY+width-1, wide);
        p = spatial_branch(reject, EQ, BEFORE, 2, 0);
    }
    for (u32 i = 0; i < width; ++i) {
        u32 slot = FIRST_KEY+i;
        p = precedes(p, slot, wide);
        if (i+1 < width) p = key_move(p, SWAP, slot, 0);
        p = key_move(p, slot, SAMPLE_KEY, 1);
        if (i+1 < width) p = key_move(p, SAMPLE_KEY, SWAP, 1);
    }
    if (reject) reject[3] |= (p-code)/4 << 7;
    if (skip) skip[3] |= (p-code)/4 << 7;
    p = coordinate(p, ADD, 3, 3, -1, STRIDE);
    p = word_imm(p, ADD, COLUMN, COLUMN, 1);
    p = spatial_branch(p, NE, COLUMN, LENGTH, loop);
    p = coordinate(p, MOV, 4*RAW, -1, -1, 2);
    u32 *done = NULL;
    for (u32 i = 0; i < width; ++i) {
        p = word_io(p, OUTPUT, FIRST_KEY+i, 1, 0, 0x0a); /* zzxx */
        p = word_imm(p, ADD, 0, 0, 4);
        p = word_io(p, OUTPUT, RAW, 1, 0, 0x0a);
        p = coordinate(p, ADD, 0, 0, -1, STEP);
        if (repeat) {
            p = word_imm(p, ADD, WRITTEN, WRITTEN, 1);
            if ((i+1)%width == k%width) {
                done = p;
                p = spatial_branch(p, EQ, WRITTEN, K, 0);
            }
        }
    }
    if (repeat) {
        p = key_move(p, LIMIT_KEY, FIRST_KEY+width-1, 0);
        p = word_imm(p, ADD, 4*LIMIT_KEY, 4*LIMIT_KEY, 1);
        p = spatial_branch(p, EQ, 2, 2, batch);
        done[3] |= (p-code)/4 << 7;
    }
    u32 instructions = (p-code)/4;
    shader_grid_end(code, start, instructions);
    start[3] |= instructions << 7;
    p = shader_prologue(state);
    for (u32 port = INPUT; port <= OUTPUT; port += 2) {
        u32 size = port == INPUT ? cell : 8;
        p = shader_uniform(p, port*4, (u32[]){0,size,0x10000 | size/4,0x44405032});
        p = shader_uniform(p, port*4+4, (u32[]){size,outer*inner*(port == INPUT ? length : k),0,0});
    }
    u32 invert = largest ? UINT32_MAX : 0;
    u32 flip = (expression_signed(format) || format == EX_F32) ? invert ^ 0x80000000 : invert;
    p = shader_uniform(p, 16, (u32[]){threads,inner*cell-4*wide,inner*8-4,length});
    p = shader_uniform(p, 20, (u32[]){axis,largest,k,flip});
    p = shader_uniform(p, 24, (u32[]){0x80000000,UINT32_MAX,invert,inner*cell*length});
    p = shader_uniform(p, 28, (u32[]){inner*8*k,0,0,0});
    u32 y = shader_group(grid[1]), z = shader_group(grid[2]);
    shader_dispatch_group(shader_setup(p), instructions, FIRST_KEY+width, 1, y, z, (grid[0]+3)/4, grid[1]/y, grid[2]/z);
    return instructions*16;
}

/* t1 accumulates the sum. TwoSum splits t1+t2 into its rounded sum s
 * and the error (a-(s-v))+(b-v), where v=s-a. Accumulate errors in t3. */
static u32 *two_sum(u32 *p)
{
    p = vector(p, ADD, 4, 1, 0, 2);
    p = vector(p, ADD, 5, 4, 0, -1);
    p = vector(p, ADD, 6, 4, 0, -5);
    p = vector(p, ADD, 1, 1, 0, -6);
    p = vector(p, ADD, 2, 2, 0, -5);
    p = vector(p, ADD, 1, 1, 0, 2);
    p = vector(p, ADD, 3, 3, 0, 1);
    return vector(p, MOV, 1, 0, 0, 4);
}

/* A signed Q31 high product is twice the high word plus the rounded
 * top two bits of the low word. Keep the low word in t5.x. */
static u32 *high_product(u32 *p, int dst, int a, int b)
{
    p = coordinate(p, MULLO, 20, a, b, -1);
    p = scalar_op(p, SP_HIGH, I32, dst, a, b, -1);
    p = word_imm(p, RSHIFT, 20, 20, 30);
    p = word_imm(p, ADD, 20, 20, 1);
    p = word_imm(p, RSHIFT, 20, 20, 1);
    p = coordinate(p, ADD, dst, dst, -1, dst);
    return coordinate(p, ADD, dst, dst, -1, 20);
}

/* One thread per row. t0 = (row, zero, column, distance from peak).
 * Load a single byte per column so even the last row needs no halo. */
u32 shader_softmax_q31(u32 rows, u32 cols, int sign, int wide, u32 *code, u32 *state)
{
    enum { COL = 2, DIST, BYTE, EXP = 8, PEAK = 12, SUM, SHIFT, INV, ERR, TMP,
           INITIAL = SP_PARAM, SLOPE, UNIT, HALF, MAX_CODE, MAX_WORD, LAST_SHIFT, ROWS };
    memset(code, 0, SOFTMAX_Q31_PROGRAM_BYTES);
    u32 *p = spatial_branch(code, GE, 0, ROWS, 0);
    p = word_imm(p, MOV, PEAK, -1, 0);
    p = word_imm(p, MOV, SUM, -1, 0);
    for (int pass = 0; pass < 3; ++pass) {
        if (pass == 2) {
            /* The Q12.19 sum is at least one. Normalize it directly
             * to the Q31 half denominator and track output shift - 1. */
            p = word_imm(p, MOV, SHIFT, -1, wide ? 25 : 33);
            p = word_imm(p, MOV, TMP, -1, 1);
            u32 *skip = p;
            p = spatial_branch(p, GE, SUM, HALF, 0);
            p = word_imm(p, LSHIFT, SUM, SUM, 1);
            p = word_sub(p, SHIFT, SHIFT, TMP);
            p = spatial_branch(p, LT, SUM, HALF, (skip+4-code)/4);
            skip[3] |= ((p-code)/4) << 7;
            p = word_if(p, GT, SHIFT, SHIFT, LAST_SHIFT, LAST_SHIFT);

            /* Newton reciprocal in Q2.29, then saturating double to Q31. */
            p = high_product(p, INV, SUM, SLOPE);
            p = coordinate(p, ADD, INV, INV, -1, INITIAL);
            for (int i = 0; i < 3; ++i) {
                p = high_product(p, ERR, SUM, INV);
                p = word_sub(p, ERR, UNIT, ERR);
                p = high_product(p, TMP, INV, ERR);
                p = word_imm(p, LSHIFT, TMP, TMP, 2);
                p = coordinate(p, ADD, INV, INV, -1, TMP);
            }
            p = word_imm(p, LSHIFT, INV, INV, 1);
            p = word_if(p, GT, INV, INV, MAX_WORD, MAX_WORD);
        }
        p = word_imm(p, MOV, COL, -1, 0);
        u32 loop = (p-code)/4;
        transfer(p, 0, 0, BYTE/4, U8, 1, 0x52); /* zxyy */
        p = word_imm(p+4, AND, BYTE, BYTE, 255);
        if (sign) p = word_imm(p, XOR, BYTE, BYTE, 128);
        if (!pass) p = word_if(p, GT, PEAK, BYTE, PEAK, BYTE);
        else {
            p = word_sub(p, DIST, PEAK, BYTE);
            transfer(p, 0, 2, EXP/4, F32, 1, 0x57); /* wyyy, raw word */
            p += 4;
            if (pass == 1) {
                p = word_imm(p, ADD, EXP, EXP, 2048);
                p = word_imm(p, RSHIFT, EXP, EXP, 12);
                p = coordinate(p, ADD, SUM, SUM, -1, EXP);
            } else {
                p = high_product(p, BYTE, EXP, INV);
                p = coordinate(p, RSHIFT, BYTE, BYTE, -1, SHIFT);
                p = word_imm(p, ADD, BYTE, BYTE, 1);
                p = word_imm(p, RSHIFT, BYTE, BYTE, 1);
                p = word_if(p, GT, BYTE, BYTE, MAX_CODE, MAX_CODE);
                if (wide) p = word_imm(p, XOR, BYTE, BYTE, 0x8000);
                else if (sign) p = word_imm(p, XOR, BYTE, BYTE, 128);
                transfer(p, 1, 4, BYTE/4, wide ? I16 : U8, 1, 0x52);
                p += 4;
            }
        }
        p = word_imm(p, ADD, COL, COL, 1);
        p = spatial_branch(p, LT, COL, SP_BASE+1, loop);
    }
    u32 count = (p-code)/4;
    code[3] |= count << 7;
    p = image_state(shader_prologue(state), 0, EX_U8, cols, rows);
    p = image_state(p, 1, EX_F32, 256, 1);
    p = image_state(p, 2, wide ? EX_I16 : EX_U8, cols, rows);
    p = shader_uniform(p, 24, (u32[]){1515870810,-1010580540,1u<<29,1u<<30});
    p = shader_uniform(p, 28, (u32[]){wide ? 65535 : 255,INT32_MAX,31,rows});
    shader_dispatch_group(shader_setup(p), count, 6, 1, 1, 1, (rows+3)/4, 1, 1);
    return count*16;
}

enum { ROW_BRANCH = 0x16, ROW_Z = 0xaa, ROW_W = 0xff };

static u32 *row_loop(u32 *p, u32 loop, int strided)
{
    shader_instruction(p, ROW_BRANCH, I32, UINT32_MAX, 0);
    p[0] |= 6u << 6; /* current address != end */
    shader_source(p, 0, TEMP, 0, strided ? 0 : ROW_Z);
    shader_source(p, 1, TEMP, 0, ROW_W);
    p[3] |= loop << 7;
    return p + 4;
}

/* Keep the rounded value in a binary32 register. A half difference
 * below the normal range is already a multiple of 2^-24. Differences
 * beyond half range are negative and exponentiate to zero either way. */
enum { ROW_SHIFT = 4*SCALE+4, ROW_ONE, ROW_BIAS, ROW_MASK,
       ROW_HALF, ROW_MIN, ROW_OVERFLOW, ROW_INF };
static u32 *row_round(u32 *p, enum npu_reduction op, u32 reg, int exponential)
{
    if (op == ROW_SOFTMAX) return p;
    if (op == ROW_SOFTMAX_F16 && exponential) {
        /* For subnormal exponentials, 0.5 + x has a 2^-24 ULP. */
        p = vector(p, ADD, 5, reg, 0, ROW_HALF);
        p = vector(p, ADD, 5, 5, 0, -ROW_HALF);
        p = cast_when(p, LT, reg, reg, ROW_MIN, 5);
    }
    p = cast_op(p, RSHIFT, U32, 4, reg, 0, ROW_SHIFT);
    p = cast_op(p, AND, U32, 4, 4, 0, ROW_ONE);
    p = cast_op(p, ADD, U32, 4, 4, 0, ROW_BIAS);
    p = cast_op(p, ADD, U32, reg, reg, 0, 4);
    p = cast_op(p, AND, U32, reg, reg, 0, ROW_MASK);
    return p;
}

/* One independent row per thread. Rereading logits avoids a temporary
 * tensor and a device-wide barrier. Only the last pass writes memory. */
static u32 *softmax_row(u32 *code, u32 *p, enum npu_reduction op)
{
    p = row_base(p, INPUT);
    shader_instruction(p, ADD, I32, 0, 8);
    shader_source(p, 0, TEMP, 0, ROW_Z);
    shader_source(p, 2, UNIFORM, INPUT, 0x55); /* exclusive end */
    p += 4;
    /* Start at -FLT_MAX. All masked scores then have exponential zero. */
    shader_instruction(p, MOV, F32, 7, 15);
    scalar(p, 2, 4*SCALE + 1);
    p += 4;
    u32 loop = (p-code)/4;
    p = row_io(p, INPUT, 2);
    alu(p, EX_MAX, 7, 7, 2, 0);
    p = row_loop(advance_word(p + 4, 0), loop, 0);
    for (int output = 0; output < 2; ++output) {
        if (output) {
            /* Keep a separate output cursor in t8.yz. Both y lanes are zero. */
            p = row_base(p, OUTPUT);
            shader_instruction(p, MOV, I32, 8, 15);
            shader_source(p, 2, TEMP, 0, XYZW);
            p += 4;
        } else {
            for (unsigned reg = 1; reg <= 3; reg += 2, p += 4) {
                shader_instruction(p, MOV, F32, reg, 15);
                shader_source(p, 2, IMMEDIATE, 0, 0);
            }
        }
        p = row_base(p, INPUT);
        loop = (p-code)/4;
        p = row_io(p, INPUT, 2);
        p = vector(p, ADD, 2, 2, 0, -7);
        p = row_round(p, op, 2, 0);
        p = math_alu(p, EX_EXP, 2, 2, 0, 4*SCALE);
        p = row_round(p, op, 2, 1);
        if (output) {
            p = math_alu(p, EX_DIV, 2, 2, 1, 0);
            p = word_io(p, OUTPUT, 2, 1, 8, 0xa5);
            p = advance_word(p, 8);
        } else {
            p = two_sum(p);
        }
        p = row_loop(advance_word(p, 0), loop, 0);
        if (!output) {
            p = vector(p, ADD, 1, 1, 0, 3);
            p = row_round(p, op, 1, 0);
            if (op == ROW_SOFTMAX_F16) p = cast_when(p, GE, 1, 1, ROW_OVERFLOW, ROW_INF);
            /* A nonempty finite row has at least one exp(0). */
            vector(p, SELECT | 2 << 6, 1, 1, 0, 1);
            scalar(p, 1, 4*SCALE + 2);
            p += 4;
        }
    }
    return p;
}

/* Ordered signed keys preserve subnormals. For negative binary32
 * words, sign_bit - bits gives the negated magnitude, including -0 -> 0. */
enum { ROW_SIGN = 4*SCALE + 2, ROW_ZERO = 4*SCALE + 3 };
static u32 *row_key(u32 *p, u32 reg)
{
    p = cast_op(p, ADD, I32, 5, ROW_SIGN, 0, reg);
    p[-1] |= 1u << 22;
    cast_op(p, MOV, I32, reg, reg, ROW_ZERO, 5);
    p[0] |= LT << 6;
    return p + 4;
}

/* For inner > 1, one thread owns (outer, inner): t0.x is the moving input
 * address, t0.y is the output address, t0.z stays zero and t0.w is the
 * inclusive final input address. Keep the contiguous inner=1 path unchanged. */
static u32 *reduce_row(u32 *code, u32 *p, enum npu_reduction op, u32 cols, int strided)
{
    enum { R_IN_CELL = SP_BASE+1, R_OUT_CELL = SP_BASE+9, R_STRIDE = SP_BASE+21, R_PITCH, R_OUT_PITCH };
    int sum = op <= REDUCE_MEAN, index = op >= REDUCE_ARGMAX;
    if (strided) {
        p = coordinate(p, SP_MAD, 3, 0, R_OUT_CELL, SP_BASE+4*OUTPUT);
        p = coordinate(p, SP_MAD, 0, 0, R_IN_CELL, SP_BASE+4*INPUT);
        p = coordinate(p, SP_MAD, 0, 1, R_PITCH, 0);
        p = coordinate(p, SP_MAD, 1, 1, R_OUT_PITCH, 3);
        p = word_io(p, INPUT, 1, 0, 0, 0x0a); /* zzxx */
    } else p = row_io(row_base(p, INPUT), INPUT, 1);
    if (index) {
        p = row_key(p, 1);
        p = cast_op(p, MOV, I32, 3, 0, 0, ROW_ZERO); /* winning column */
        p = cast_op(p, MOV, I32, 4, 0, 0, ROW_ZERO); /* current column */
    }
    if (cols > 1) {
        shader_instruction(p, ADD, I32, 0, 8);
        shader_source(p, 0, TEMP, 0, strided ? 0 : ROW_Z);
        shader_source(p, 2, UNIFORM, SCALE, 0);
        p += 4;
        if (sum) {
            shader_instruction(p, MOV, F32, 3, 15);
            shader_source(p, 2, IMMEDIATE, 0, 0);
            p += 4;
        }
        u32 loop = (p - code) / 4;
        if (strided) p = word_io(coordinate(p, ADD, 0, 0, -1, R_STRIDE), INPUT, 2, 0, 0, 0x0a);
        else p = row_io(advance_word(p, 0), INPUT, 2);
        if (sum) {
            p = two_sum(p);
        } else if (op == REDUCE_PROD) {
            p = vector(p, MUL, 1, 1, 2, 0);
        } else if (index) {
            p = row_key(p, 2);
            p = cast_op(p, ADD, I32, 4, 4, 0, 0);
            literal(p-4, 1);
            /* Strict comparison retains the first tie. GE and LE replace it. */
            u32 cond = 1 + op - REDUCE_ARGMAX;
            p = cast_op(p, MOV, I32, 3, 2, 1, 4);
            p[-4] |= cond << 6;
            p = cast_op(p, MOV, I32, 1, 2, 1, 2);
            p[-4] |= cond << 6;
        } else {
            p = extreme(p, op == REDUCE_MAX ? GT : LT, 1, 2, 3, 4, ROW_SIGN, ROW_ZERO);
        }
        p = row_loop(p, loop, strided);
        if (sum) p = vector(p, ADD, 1, 1, 0, 3);
        if (op == REDUCE_MEAN) {
            shader_instruction(p, MUL, F32, 1, 15);
            shader_source(p, 0, TEMP, 1, XYZW);
            shader_source(p, 1, UNIFORM, SCALE, 0x55);
            p += 4;
        }
    }
    if (strided) {
        if (index) {
            p = word_io(p, OUTPUT, 3, 1, 0, 0x5a); /* zzyy */
            p = word_imm(p, ADD, 1, 1, 4);
            p = cast_op(p, MOV, I32, 1, 0, 0, ROW_ZERO); /* high word */
        }
        return word_io(p, OUTPUT, 1, 1, 0, 0x5a);
    }
    p = row_base(p, OUTPUT);
    if (index) {
        p = row_io(p, OUTPUT, 3);
        p = advance_word(p, 0);
        p = cast_op(p, MOV, I32, 1, 0, 0, ROW_ZERO); /* high word */
    }
    return row_io(p, OUTPUT, 1);
}

static u32 row_bytes(enum npu_reduction op, u32 cols)
{
    /* Round two differences, two exponentials and one sum. Half
     * additionally handles subnormal exponentials and sum overflow. */
    if (op >= ROW_SOFTMAX) return (40 + 25*(op != ROW_SOFTMAX) + 7*(op == ROW_SOFTMAX_F16))*16;
    if (op >= REDUCE_ARGMAX) return (12 + (cols > 1 ? 9 : 0))*16;
    /* Guard and two addressed transfers. The loop adds four control
     * instructions to the compensated sum, product or exact selection. */
    u32 fold = op <= REDUCE_MEAN ? 10 + (op == REDUCE_MEAN) : op == REDUCE_PROD ? 1 : 5;
    return (5 + (cols > 1 ? 4 + fold : 0))*16;
}

u32 shader_reduce_bytes(enum npu_reduction op, u32 rows, u32 cols, u32 inner)
{
    int softmax = op >= ROW_SOFTMAX, index = !softmax && op >= REDUCE_ARGMAX;
    if (!rows || !cols || !inner || rows % inner || cols > (UINT32_MAX / 4) / rows ||
        (index && rows > UINT32_MAX / 8) || (inner > 1 && softmax)) return 0;
    u32 gx = inner > 1 ? inner : rows, gy = inner > 1 ? rows/inner : 1;
    return row_bytes(op, cols) + (inner > 1 ? 2*16 : 0) + shader_grid_bytes(gx, gy, 1);
}

int shader_reduce(enum npu_reduction op, u32 rows, u32 cols, u32 inner, u32 *code, u32 *state)
{
    u32 bytes = shader_reduce_bytes(op, rows, cols, inner);
    if (!bytes) return 0;
    int softmax = op >= ROW_SOFTMAX, index = !softmax && op >= REDUCE_ARGMAX, strided = inner > 1;
    memset(code, 0, (bytes + 255) & ~255u);
    /* Skip the unused threads in the last group before forming an address. */
    u32 grid[] = {strided ? inner : rows, strided ? rows/inner : 1, 1};
    u32 *start = shader_grid(code, grid);
    shader_instruction(start, ROW_BRANCH, I32, UINT32_MAX, 0);
    start[0] |= 3u << 6; /* >= rows or inner */
    shader_source(start, 0, TEMP, 0, 0);
    if (strided) scalar(start, 1, 20);
    else shader_source(start, 1, UNIFORM, INPUT+1, 0x55);
    u32 *p = softmax ? softmax_row(code, start + 4, op) : reduce_row(code, start + 4, op, cols, strided);
    u32 count = (p - code) / 4;
    shader_grid_end(code, start, count);
    start[3] |= count << 7;
    p = shader_prologue(state);
    u32 out_width = index ? 2 : 1;
    for (u32 port = INPUT; port <= OUTPUT; port += 2) {
        u32 width = port == OUTPUT ? out_width : 1;
        u32 stride = strided ? width*4 : (port == INPUT || softmax ? cols*4 : width*4);
        u32 depth = strided && port == INPUT ? rows*cols : rows;
        p = shader_uniform(p, port*4, (u32[]){0,stride,0x10000 | width,0x44405032});
        p = shader_uniform(p, port*4+4, (u32[]){stride,depth,0,0});
    }
    float gain = 1.f / cols;
    u32 params[] = {4*inner*(cols-1),0,op > REDUCE_MEAN ? 0x80000000 : 0,0};
    memcpy(params + 1, &gain, 4);
    p = shader_uniform(p, SCALE*4, softmax ? (u32[]){LOG2_E,0xff7fffff,0x3f800000,0} : params);
    if (strided)
        p = shader_uniform(p, 20, (u32[]){inner,4*inner,4*cols*inner,out_width*4*inner});
    else if (op > ROW_SOFTMAX) {
        u32 shift = op == ROW_SOFTMAX_F16 ? 13 : 16;
        p = shader_uniform(p, ROW_SHIFT, (u32[]){shift,1,(1u << (shift-1))-1,UINT32_MAX << shift});
        p = shader_uniform(p, ROW_HALF, (u32[]){0x3f000000,0x38800000,0x47800000,0x7f800000});
    }
    u32 temps = softmax ? 9 : index ? 6 : op <= REDUCE_MEAN ? 7 : 5;
    if (strided) {
        u32 y = shader_group(grid[1]), z = shader_group(grid[2]);
        shader_dispatch_group(shader_setup(p), count, temps, 1, y, z, (grid[0]+3)/4, grid[1]/y, grid[2]/z);
    } else shader_dispatch_group(shader_setup(p), count, temps, 1, 1, 1, (grid[0]+3)/4, grid[1], 1);
    return count*16 == bytes;
}

/* Binary32 names registers directly. In a binary16 program the first
 * unpacks name the sources and the final pack names the destination.
 * Rebuilding the graph checks all other instruction and state fields. */
unsigned shader_decode_expression(unsigned format, unsigned output, unsigned inputs, const uint8_t *program, size_t bytes,
                                  struct shader_node nodes[256], unsigned *scalars)
{
    int half = format == EX_F16, integer = expression_integer(format);
    unsigned stride = format == EX_BOOL ? 3 : 1 + extensions(format);
    unsigned fixed = inputs * stride + 1 + (format == EX_F32_MASK);
    if (expression_wide(format)) {
        if (inputs > PAIR || bytes < WIDE_START_WORDS*4) return 0;
        program += WIDE_START_WORDS*4;
        bytes -= WIDE_START_WORDS*4;
        stride = 4;
        fixed = inputs * stride + (expression_wide(output) ? 4 : 1);
    }
    if ((format > EX_F16 && format != EX_F32_MASK && !expression_integer(format)) || inputs > 8 || bytes < 16*fixed) return 0;
    uint8_t value[16] = {0};
    *scalars = 0;
    for (unsigned i = 0; i < inputs; ++i) {
        value[FIRST_VALUE+i] = i;
        if (expression_wide(format)) value[FIRST_VALUE+i+PAIR] = i;
        u32 coords;
        memcpy(&coords, program + 16*stride*i + 8, sizeof coords);
        if ((coords >> 17 & 255) == ZZZZ) *scalars |= 1u << i;
    }
    program += 16*stride*inputs;
    bytes -= 16*fixed;
    unsigned count = 0;
    while (bytes) {
        if (bytes < (half ? expression_length(0) : 1)*16 || count == 256-inputs) return 0;
        u32 p[12], dst;
        memcpy(p, program, half ? sizeof p : 16);
        int binary = half && (p[4] & 63) == (LANES & 63);
        unsigned length = half ? expression_length(binary)*16 : 16;
        if (bytes < length) return 0;
        u32 *a = half ? p + (binary ? 8 : 4) : p;
        unsigned kind, cond = a[0] >> 6 & 31;
        unsigned op = (a[0] & 63) | ((a[2] >> 16 & 1) << 6);
        switch (op) {
        case MUL: kind = (a[3] & 7) == UNIFORM ? EX_EXP : EX_MUL; break;
        case SP_HIGH:
            if (!expression_wide(format)) return 0;
            kind = EX_MUL;
            break;
        case RCP: kind = EX_RECIPROCAL; break;
        case RSQ: kind = EX_RSQRT; break;
        case SQRT: kind = EX_SQRT; break;
        case LOG2: kind = EX_LOG; break;
        case DIV: kind = EX_DIV; break;
        case LSHIFT:
            if (integer) kind = EX_SHL;
            else {
                unsigned mask = a[0] >> 23 & 15;
                if (!mask || (mask & (mask-1))) return 0;
                kind = EX_ISNAN + __builtin_ctz(mask);
            }
            break;
        case AND:
            /* Remainders start with both magnitudes and three exception
             * guards. EX_MOD starts sign work with XOR at instruction 5,
             * EX_FLOOR_MOD puts XOR at instruction 6, and EX_FMOD branches at 6. */
            if (!integer && (a[0] >> 23 & 15) == 8) {
                if (bytes < 7*16) return 0;
                kind = (program[80] & 63) == (XOR & 63) ? EX_MOD :
                       (program[96] & 63) == (XOR & 63) ? EX_FLOOR_MOD : EX_FMOD;
                break;
            }
            kind = integer ? EX_AND : (a[0] >> 23 & 15) == 1 ? EX_SIN :
                   (a[0] >> 23 & 15) == 2 ? EX_COS : EX_TAN;
            break;
        case XOR: kind = integer ? EX_XOR : EX_DIV_RN; break;
        case ADD:
            kind = (a[2] >> 3 & 7) == IMMEDIATE ? EX_NEG : a[3] >> 22 & 1 ? EX_SUB : EX_ADD;
            break;
        case SELECT:
            if ((a[3] & 7) == UNIFORM) kind = EX_ERF;
            else if (cond == 11) kind = format == EX_U64 && (a[0] >> 16 & 15) == 1 ? EX_CLZ : EX_WHERE;
            else kind = (a[3] & 7) == IMMEDIATE ? EX_RELU : cond == 1 ? EX_MIN : EX_MAX;
            break;
        case CMP: case SET:
            if (cond < 1 || cond > 6) return 0;
            kind = (a[3] & 7) == IMMEDIATE ? EX_SIGN : EX_GT + cond - 1;
            break;
        case CEIL: kind = EX_CEIL; break;
        case FLOOR: kind = EX_FLOOR; break;
        case MOV:
            if (integer && (p[0] >> 23 & 15) == 4) kind = EX_POW; /* R = 1 in t1.z */
            else if (format == EX_U64 && (p[0] >> 16 & 15) == 1 && (p[0] >> 23 & 15) == 1)
                kind = EX_MODSHIFT; /* Q = a in t1.x */
            else if (integer && (p[0] >> 23 & 15) == 8) {
                /* Only the divider starts with a count in t0.w. Div
                 * appends a quotient bit. Signed Mod tests r != 0. */
                unsigned offset = division_prefix(format)*16;
                if (bytes < offset + 48) return 0;
                kind = (program[offset] & 63) == (XOR & 63) ? EX_DIV :
                       (program[offset+32] & 63) == (OR & 63) ? EX_MOD : EX_FMOD;
            } else kind = a[3] >> 22 & 1 ? EX_NEG : EX_ABS;
            break;
        default:
            if (!integer || !op) return 0;
            for (kind = 0; kind < EX_COUNT && integer_code[kind] != op; ++kind) {}
            if (kind == EX_COUNT) return 0;
        }
        unsigned x = value[p[1] >> 12 & 15], y, z;
        if (half) {
            if (kind > EX_RELU) return 0;
            y = binary ? value[p[5] >> 12 & 15] : x;
            z = x;
        } else {
            unsigned b = value[p[2] >> 7 & 15], c = value[p[3] >> 4 & 15];
            int wide_where_short = 0;
            if (expression_wide(format)) {
                /* Extrema start with the same comparisons but select
                 * rather than clear the high word. Internal Where masks
                 * start directly at SELECT; input masks OR both words. */
                if (expression_comparison(kind)) {
                    if (bytes < 4*16) return 0;
                    if (bytes >= 5*16 && (program[3*16] & 63) == SELECT)
                        kind = kind == EX_LT ? EX_MIN : EX_MAX;
                } else if (kind == EX_WHERE) {
                    wide_where_short = 1;
                } else if (kind == EX_OR && (p[0] >> 16 & 15) == 2) {
                    if (bytes < 3*16) return 0;
                    memcpy(p, program + 2*16, 16);
                    b = value[p[2] >> 7 & 15];
                    c = value[p[3] >> 4 & 15];
                    kind = EX_WHERE;
                } else if (kind == EX_AND && (p[0] >> 16 & 15) == 1) {
                    if (bytes < 14*16) return 0;
                    u32 q[4];
                    memcpy(q, program + 16, sizeof q);
                    unsigned op2 = (q[0] & 63) | ((q[2] >> 16 & 1) << 6);
                    if (op2 != LSHIFT && op2 != RSHIFT) return 0;
                    kind = op2 == LSHIFT ? EX_SHL : EX_SHR;
                    c = x;
                    x = value[q[1] >> 12 & 15];
                }
            }
            length = 16*(integer ? integer_length(format, kind) - wide_where_short : f32_length(kind));
            if (!length) return 0;
            if (length < bytes) length += 16*extensions(format);
            if (bytes < length) return 0;
            /* The first instruction identifies the sources. DIV uses
             * slots 1 and 2. Most unary instructions use slot 2.
             * Relu, wide/floating Sign, Exp and the trig functions use slot 0. */
            if (kind == EX_MODSHIFT) {
                x = c;
                b = value[program[16+12] >> 4];
                c = value[program[32+5] >> 4];
            } else if (integer && (division(kind) || kind == EX_POW)) {
                x = value[program[16+12] >> 4];
                c = value[program[32+12] >> 4];
            } else if (expression_remainder_op(kind)) c = value[program[16+5] >> 4];
            else if (kind == EX_DIV) x = b;
            else if (!expression_has_b(kind) && kind != EX_RELU &&
                     ((integer && !expression_wide(format)) || kind != EX_SIGN) &&
                     kind != EX_EXP && !trig(kind) && !expression_classifies(kind))
                x = c;
            int slot2 = kind <= EX_SUB || division(kind) || kind == EX_FLOOR_MOD || kind == EX_POW ||
                        kind == EX_DIV_RN || (kind >= EX_AND && kind <= EX_SHR);
            y = slot2 ? c : expression_has_b(kind) ? b : x;
            z = expression_has_c(kind) ? c : x;
        }
        nodes[count] = (struct shader_node){kind,x,y,z};
        bytes -= length;
        program += length;
        memcpy(&dst, program - 16, sizeof dst);
        unsigned reg = dst >> 16 & 15;
        if (expression_wide(format)) {
            if (reg >= FIRST_VALUE+PAIR && reg < TEMPS) reg -= PAIR;
            if (reg < FIRST_VALUE || reg >= FIRST_VALUE+PAIR) return 0;
            value[reg+PAIR] = inputs + count;
        }
        value[reg] = inputs + count++;
    }
    return count;
}

int shader_elementwise(enum shader_op op, u32 width, u32 rows, u32 *code, u32 *state)
{
    u32 bytes = shader_code_bytes(op);
    if (!bytes || !code || !state || !width || !rows || width > UINT16_MAX ||
        rows > UINT16_MAX || width * rows > UINT32_MAX / 2) return 0;
    /* Exp places log2(e) beside the input scale, so the fourth
     * affine constant travels in a separate scalar packet. */
    u32 extra = op == SHADER_REFERENCE_EXP || op == SHADER_EXP;
    u32 scale = extra ? SCALE * 4 + 1 : (PACK - 1) * 4;
    memset(code, 0, shader_program_words(op) * sizeof *code);
    program(op, code, scale);

    u32 uniform[(UNIFORMS + 1) * 4] = {0};
    for (u32 i = INPUT; i <= OUTPUT; i += 2) {
        u32 *d = uniform + 4 * i;
        d[1] = width * 2;
        d[2] = rows << 16 | width;
        d[3] = 0x44404071 | (rows > 1 ? 1u << 12 : 0);
        d[4] = d[1] * rows;
        d[5] = 1;
        d[6] = 0x10dd10b0;
    }
    if (extra) uniform[SCALE * 4] = LOG2_E;
    if (op == SHADER_EXP) uniform[SCALE * 4 + 2] = 0x3f000000; /* round n */
    shader_half_mapping(uniform + 4 * (UNPACK_LOW + extra), 0, 0);
    shader_half_mapping(uniform + 4 * (UNPACK_HIGH + extra), 4, 0);
    uniform[scale] = uniform[scale + 2] = 0x3f800000;
    shader_half_mapping(uniform + 4 * (PACK + extra), 0, 1);

    u32 *p = shader_prologue(state);
    for (u32 i = 0; i < UNIFORMS + extra; ++i) {
        if (extra && i == PACK) {
            *p++ = 0x0801d800 + i * 4;
            *p++ = 0;
        } else p = shader_uniform(p, i * 4, uniform + i * 4);
    }
    if (op == SHADER_EXP || op == SHADER_SIN) {
        const u32 *coeff = op == SHADER_EXP ? exp_coeff : sin_coeff;
        for (u32 i = 0; i < 12; i += 4) p = shader_uniform(p, COEFF + i, coeff + i);
    }
    p = shader_setup(p);
    if (op == SHADER_REFERENCE_SIN || op == SHADER_SIN) {
        *p++ = 0x0801d800 + UNIFORMS * 4 + 2;
        *p++ = INV_PI;
    }
    u32 temps = op == SHADER_FLOOR ? 3 : op == SHADER_REFERENCE_EXP ? 4 : op == SHADER_SIN ? 6 : 5;
    /* The image width masks a partial vector. Issue only complete row groups. */
    u32 y = shader_group(rows);
    shader_dispatch_group(p, bytes / 16, temps, 8, y, 1, (width + 31) / 32, rows / y, 1);
    return 1;
}

/* Register order and pinned sync values follow the loader's shader
 * grammar. Each vec4 uniform packet ends with one alignment word. */
enum { NOP = 0x18000000, STALL = 0x48000000, TOKEN = 0x701 };

u32 *shader_prologue(u32 *p)
{
    const u32 prologue[] = {0x08015580,2,0x08010e02,TOKEN,STALL,TOKEN};
    memcpy(p, prologue, sizeof prologue);
    return p + sizeof prologue / 4;
}

u32 *shader_uniform(u32 *p, u32 offset, const u32 data[4])
{
    p[0] = 0x0804d800 + offset;
    memcpy(p + 1, data, 16);
    p[5] = NOP;
    return p + 6;
}

u32 *shader_setup(u32 *p)
{
    const u32 setup[] = {0x080102a4,0, 0x08010420,0, 0x08010416,0, 0x08010409,0};
    memcpy(p, setup, sizeof setup);
    return p + sizeof setup / 4;
}

void shader_dispatch(u32 *p, u32 count, u32 temps, u32 dimensions, u32 gx, u32 gy, u32 gz)
{
    shader_dispatch_group(p, count, temps, 8, dimensions > 1 ? 4 : 1, dimensions > 2 ? 4 : 1,
                          gx, gy, gz);
}

void shader_dispatch_group(u32 *p, u32 count, u32 temps, u32 lanes, u32 y, u32 z,
                           u32 gx, u32 gy, u32 gz)
{
    const u32 setup[] = {
        0x0801021f,0,
        0x08010424,count, 0x0801040a,0, 0x08015580,2, 0x0801021a,1,
        0x08010425,count-1, 0x08010427,0, 0x08030402,0x1f01,temps,0xf00,
        0x08010228,0, 0x0801028c,0x100, 0x08010e07,0, 0x0801040c,0,
        0x0801020c,0x0f3f0000, 0x08010201,1, 0x080102aa,0, 0x08010e22,0x007f0000,
        0x08010412,0, 0x08010e27,0, 0x08010240,0x03000003, 0x08010249,0,
        0x0801022e,0x80, 0x08010247,y * z, 0x0801024b,0, 0x0801024d,0, 0x0801024f,0,
        0x08010256,lanes, 0x08010257,1, 0x08010258,1,
        0x08060250,gx - 1,gy - 1,gz - 1,3,y - 1,z - 1,NOP,
        0x08010248,0xbadabeeb, 0x08010e03,0x24, 0x08010e02,TOKEN, STALL,TOKEN
    };
    _Static_assert(sizeof setup == 74 * sizeof *p, "shader dispatch size");
    memcpy(p, setup, sizeof setup);
}

static float from_bits(u32 bits)
{
    float x;
    memcpy(&x, &bits, 4);
    return x;
}

static float round_to_zero(double result)
{
    float rounded = (float)result;
    if (result < 0 ? rounded < result : rounded > result) {
        u32 bits;
        memcpy(&bits, &rounded, 4);
        rounded = from_bits(bits - 1);
    }
    return rounded;
}

static int floor_i(float x)
{
    return (int)x - (x < (int)x);
}

static float horner_value(float x, const u32 coeff[12], int first)
{
    float p = from_bits(coeff[9]);
    for (int k = 8; k >= first; --k) p = x * p + from_bits(coeff[k]);
    return p;
}

static float sin_poly_value(float r)
{
    int n = floor_i(r * from_bits(INV_PI) + 0.5f);
    r -= n * from_bits(sin_coeff[0]);
    r -= n * from_bits(sin_coeff[1]);
    r -= n * from_bits(sin_coeff[10]);
    r -= n * from_bits(sin_coeff[11]);
    float correction = r * r * r * horner_value(r * r, sin_coeff, 4);
    float y = round_to_zero((double)r + correction);
    u32 bits;
    memcpy(&bits, &y, 4);
    y = from_bits(bits | 1);
    return n % 2 ? -y : y;
}

static float phase_sine(u32 high, float low)
{
    float r = (int32_t)(high << 1) * from_bits(trig_coeff[18]) + low;
    float y = r + r*r*r * horner_value(r*r, sin_coeff, 4);
    return (high + 0x40000000u) >> 31 ? -y : y;
}

float shader_expression_trig(unsigned op, float x)
{
    if (__builtin_fabsf(x) < 0x1p-12f) return op == EX_COS ? 1.f : x;
    u32 bits, product[8] = {0};
    memcpy(&bits, &x, 4);
    u32 m = (bits & 0x7fffff) | 0x800000;
    uint64_t carry = 0;
    for (unsigned i = 0; i < 6; ++i) {
        carry += (uint64_t)m * trig_coeff[i];
        product[i] = carry;
        carry >>= 32;
    }
    product[6] = carry;
    unsigned shift = 279 - (bits >> 23 & 255);
    u32 *p = product + shift/32;
    shift %= 32;
    u32 lo = (p[0] | (uint64_t)p[1]<<32) >> shift;
    u32 hi = (p[1] | (uint64_t)p[2]<<32) >> shift;
    hi += lo >> 31;
    float low = (int32_t)lo * from_bits(trig_coeff[19]);
    float s = phase_sine(hi, low), c = phase_sine(hi + 0x40000000u, low);
    if (x < 0) s = -s;
    return op == EX_COS ? c : op == EX_SIN ? s : s/c;
}

static const double ln2 = 0.69314718055994530942;

/* Compute the base-2 instruction in double after rounding the input
 * scale to binary32. The nearest power may be 2^128, so factor out
 * two before forming the binary32 exponent in that interval. */
float shader_expression_exp(float x)
{
    float scaled = x * from_bits(LOG2_E);
    if (scaled >= 128) return __builtin_inff();
    if (scaled < -126) return 0;
    int n = (int)(scaled + (scaled < 0 ? -0.5 : 0.5));
    double d = ((double)scaled - n) * ln2;
    double y = 1;
    for (int i = 12; i; --i) y = 1 + d * y / i;
    if (n == 128) { --n; y *= 2; }
    return (float)(y * from_bits((u32)(n + 127) << 23));
}

float shader_expression_log(float x)
{
    /* x = m * 2^n. Taking 3/4 <= m < 3/2 bounds |t| by 1/5 and
     * avoids subtracting nearly equal terms near x = 1.
     * ln(m) = 2 atanh(t). The first omitted power is t^23. */
    u32 bits;
    memcpy(&bits, &x, 4);
    int n = (int)(bits >> 23) - 127;
    double m = from_bits((bits & 0x7fffff) | 0x3f800000);
    if (m >= 1.5) { m *= 0.5; ++n; }
    double t = (m - 1) / (m + 1), y = 0;
    for (int i = 21; i > 0; i -= 2) y = 1.0/i + t*t*y;
    /* LOG2 requests round toward zero before the base conversion. */
    float log2 = round_to_zero(n + 2*t*y / ln2);
    return log2 * from_bits(LN_2);
}

/* For the SDK instructions, use longer series with remainders below 1e-12. */
static float transcendental_value(enum shader_op op, float input, enum npu_sin_mode mode)
{
    if (op == SHADER_SIN) return sin_poly_value(input);
    int sine = op == SHADER_REFERENCE_SIN;
    float scaled = input * from_bits(sine ? INV_PI : LOG2_E);
    if (!sine) {
        if (scaled >= 16) return 65504;
        if (scaled < -14) return 0;
    }
    if (op == SHADER_EXP) {
        int n = floor_i(scaled + 0.5f);
        float d = input - n * from_bits(exp_coeff[10]);
        d -= n * from_bits(exp_coeff[11]);
        float y = horner_value(d, exp_coeff, 1) - 8191;
        return y * from_bits((u32)(n + 127) << 23);
    }
    if (op == SHADER_REFERENCE_EXP) return shader_expression_exp(input);
    int n = (int)(scaled + (scaled < 0 ? -0.5 : 0.5));
    double fraction = (double)scaled - n;
    double y = 1;
    const double pi = 3.14159265358979323846;
    double x = fraction * pi;
    for (int i = 17; i > 1; i -= 2) y = 1 - x * x * y / (i * (i - 1));
    if (mode == NPU_SIN_DEVICE) {
        /* The paired SIN returns a signed gain and twice the distance
         * to the nearest integer. For r = |fraction|, the gain magnitude
         * is sin(pi*r)/(2*r) = pi/2 times the sinc series above.
         * Keep the sign of the fraction on the second operand.
         * The gain can differ in its low bit before half conversion. */
        float gain = (float)((pi / 2) * y);
        float twice = (float)(2 * fraction);
        return (n % 2 ? -gain : gain) * twice;
    }
    /* SDK SIN encodes round-toward-zero. A cast can round away from
     * zero at a half-way boundary for the later binary16 conversion. */
    double result = n % 2 ? -x * y : x * y;
    return round_to_zero(result);
}

int16_t shader_narrow(float value)
{
    /* Narrow to half, ties to even. The lane converter saturates
     * overflow and flushes both input and output subnormals. */
    u32 bits;
    memcpy(&bits, &value, 4);
    u32 mag = bits & 0x7fffffff;
    /* The last half subnormal is one 2^-24 step below 2^-14.
     * The midpoint rounds up to the even smallest normal. */
    if (mag < (113u << 23) - (1u << 13)) return 0;
    if (mag < (113u << 23)) mag = 113u << 23;
    mag = (mag + 4095 + ((mag >> 13) & 1)) >> 13;
    mag = mag >= (143u << 10) ? 0x7bff : mag - (112u << 10);
    return (int16_t)(mag | ((bits >> 31) << 15));
}

int shader_evaluate(enum shader_op op, uint16_t input, int16_t *out, enum npu_sin_mode mode)
{
    unsigned exponent = (input >> 10) & 31, negative = input >> 15;
    if (!out || exponent == 31) return 0;
    if (op == SHADER_REFERENCE_EXP || op == SHADER_EXP || op == SHADER_REFERENCE_SIN || op == SHADER_SIN) {
        u32 mag = exponent ? ((input & 0x7fff) + (112u << 10)) << 13 : 0;
        float x = from_bits(mag | negative << 31);
        float value = transcendental_value(op, x, mode);
        *out = shader_narrow(value);
        return 1;
    }
    if (op != SHADER_FLOOR) return 0;
    /* The lane converter flushes subnormals, and the zero offsets
     * normalize both signed zeros. Above 2^10 every half is integral. */
    if (exponent < 15) input = exponent && negative ? 0xbc00 : 0;
    else if (exponent < 25) {
        unsigned unit = 1u << (25 - exponent);
        input = (input + (negative ? unit - 1 : 0)) & ~(unit - 1);
    }
    *out = (int16_t)input;
    return 1;
}
