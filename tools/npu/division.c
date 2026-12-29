#include "division.h"
#include "shader.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;
enum { ADD = 1, MAD = 2, MUL = 3, MOV = 9, SELECT = 15, SET = 16, FLOOR = 0x25, F2IRND = 0x2f, LOAD = 0x32,
       IMAGE_LOAD = 0x34, IMAGE_STORE = 0x35, CLAMP = 0x36,
       LANES = 0x45, IMADLO = 0x4c, XOR = 0x5e, DIV = 0x64 };
enum { F32 = 0, I32 = 1, F16 = 4, I16 = 5, U8 = 7, TEMP = 0, UNIFORM = 2, CONTROL = 4, IMMEDIATE = 7 };
enum { XXXX = 0, XYYY = 0x54, ZYYY = 0x56, YYYY = 0x55, XYZZ = 0xa4, ZZZZ = 0xaa, XYZW = 0xe4, WWWW = 0xff };
enum { NUMERATOR = 0, DENOMINATOR = 2, RESULT = 4, SCALE = 6, HALF_ZERO = 7,
       LOW = 8, HIGH = 12, DENOM_ZERO = 16, PACK = 17 };

static void image_io(u32 *p, u32 descriptor, u32 coords, u32 type)
{
    int store = descriptor == RESULT;
    shader_instruction(p, store ? IMAGE_STORE : IMAGE_LOAD, type, store ? UINT32_MAX : coords, 0);
    p[0] |= 7u << 27 | (store ? 1u << 11 : 0);
    shader_source(p, 0, UNIFORM, descriptor, XYZW);
    shader_source(p, 1, TEMP, coords, XYZZ);
    if (store) shader_source(p, 2, TEMP, 1, XYZW);
    else {
        shader_source(p, 2, IMMEDIATE, 0, 0);
        p[3] |= 2u << 25;
    }
}

/* Preserve t0.xy for subsequent loads. The image instruction needs a
 * plane address in the Z coordinate. Clamp the thread plane against
 * depth - 1 before computing base + plane * byte_stride. */
static void image(u32 *p, u32 descriptor, u32 coords, u32 xy)
{
    int store = descriptor == RESULT;
    shader_instruction(p, MOV, I32, coords, 3);
    shader_source(p, 2, TEMP, 0, xy);
    p += 4;
    shader_instruction(p, ADD, I32, 0, 8);
    shader_source(p, 0, UNIFORM, descriptor + 1, YYYY);
    shader_source(p, 2, IMMEDIATE, 511, 255);
    p[3] |= 3u << 25 | 3u << 22; /* signed 20-bit -1 */
    p += 4;
    shader_instruction(p, CLAMP, I32, 0, store ? 4 : 8);
    p[1] |= 1u << 10;
    shader_source(p, 0, TEMP, 0, ZZZZ);
    shader_source(p, 1, TEMP, 0, WWWW);
    p += 4;
    shader_instruction(p, IMADLO, I32, coords, 4);
    shader_source(p, 0, TEMP, 0, store ? ZZZZ : WWWW);
    shader_source(p, 1, UNIFORM, descriptor + 1, XXXX);
    shader_source(p, 2, UNIFORM, descriptor, XXXX);
    p += 4;
    image_io(p, descriptor, coords, I16);
}

/* Expand two groups of four codes to floats. t3 holds the zero point.
 * The high group can reuse the source register once the low group is read. */
static void unpack(u32 *p, u32 src, u32 zero, u32 type)
{
    shader_instruction(p, MOV, I32, 3, 1);
    shader_source(p, 2, UNIFORM, zero, XXXX);
    for (u32 half = 0; half < 2; ++half) {
        p += 4;
        shader_instruction(p, LANES, F32, half ? src : src + 3, 0);
        p[0] |= 19u << 27 | 2u << 13;
        p[1] |= type << 3 | (type == U8 ? U8 : I16) << 6;
        shader_source(p, 0, TEMP, src, XXXX);
        shader_source(p, 1, TEMP, 3, XXXX);
        shader_source(p, 2, CONTROL, half ? HIGH : LOW, XYZW);
    }
}

/* The two-component DIV result needs a multiply, as in Mesa's
 * etnaviv_nir.c. Interleave two scalar divisions, then combine their
 * pairs in one multiply. The second pair needs a scratch register. */
static void divide4(u32 *p, u32 numerator, u32 denominator, u32 result)
{
    for (u32 pair = 0; pair < 2; ++pair) {
        u32 temp = pair ? result + 2 : result;
        for (u32 lane = 0; lane < 2; ++lane, p += 4) {
            u32 component = (2 * pair + lane) * 0x55;
            shader_instruction(p, DIV, F32, temp, lane ? 12 : 3);
            p[1] |= 1;
            shader_source(p, 1, TEMP, numerator, component);
            shader_source(p, 2, TEMP, denominator, component);
        }
        shader_instruction(p, MUL, F32, result, pair ? 12 : 3);
        shader_source(p, 0, TEMP, temp, pair ? 0x80 : 0xa8); /* xxxz or xzzz */
        shader_source(p, 1, TEMP, temp, pair ? 0xd5 : 0xfd); /* yyyw or ywww */
        p += 4;
    }
}

/* A733 DIV can put a value just above a rounding midpoint on the
 * midpoint itself. Given k = floor(approx(N/d)), compare (k+.5)*d
 * directly with N = 2^(15+fraction). For positive integral d a tie
 * would require (2k+1)*d = 2N, impossible here. With fraction <= 8
 * each half-integer below N is representable in binary32. Rounding
 * down to N from above still fails the strict comparison. The test
 * tolerates a quotient error less than half a code even across k.
 * t0.w holds N, t6 is free after the two-component divisions. */
static u32 *round_mass(u32 *p, u32 k, u32 d)
{
    shader_instruction(p, FLOOR, F32, k, 15);
    shader_source(p, 2, TEMP, k, XYZW);
    shader_instruction(p + 4, ADD, F32, 6, 15);
    shader_source(p + 4, 0, TEMP, k, XYZW);
    shader_source(p + 4, 2, UNIFORM, SCALE, WWWW);
    shader_instruction(p + 8, MUL, F32, 6, 15);
    shader_source(p + 8, 0, TEMP, 6, XYZW);
    shader_source(p + 8, 1, TEMP, d, XYZW);
    shader_instruction(p + 12, SET, F32, 6, 15);
    p[12] |= 2u << 6; /* LT */
    shader_source(p + 12, 0, TEMP, 6, XYZW);
    shader_source(p + 12, 1, TEMP, 0, WWWW);
    shader_instruction(p + 16, ADD, F32, k, 15);
    shader_source(p + 16, 0, TEMP, k, XYZW);
    shader_source(p + 16, 2, TEMP, 6, XYZW);
    return p + 20;
}

static void pack_result(u32 *p, u32 type)
{
    shader_instruction(p, LANES, type, 1, 0);
    p[0] |= 23u << 27 | 3u << 13 | 1u << 11;
    if (type == F16) p[1] |= 17u << 5; /* Pack the low half of each converted word. */
    else p[1] = 1u << 21 | 9u << 6 | 8u;
    shader_source(p, 0, TEMP, 1, XXXX);
    shader_source(p, 1, TEMP, 2, XYZW);
    shader_source(p, 2, CONTROL, PACK, XYZW);
}

static void program(u32 *p, int check_midpoint, int fp16)
{
    image(p, NUMERATOR, 1, XYYY);
    image(p + 20, DENOMINATOR, 2, XYYY);
    p += 40;
    /* Scale the broadcast half numerator by the dynamic scalar and
     * inverse denominator scale, keeping t0.w live across both unpacks. */
    shader_instruction(p, LOAD, F32, 0, 8);
    p[1] |= 1u << 10;
    shader_source(p, 0, UNIFORM, SCALE, XXXX);
    shader_source(p, 1, IMMEDIATE, 0, 0);
    p[2] |= 2u << 27;
    p += 4;
    shader_instruction(p, MUL, F32, 0, 8);
    shader_source(p, 0, TEMP, 0, WWWW);
    shader_source(p, 1, UNIFORM, SCALE, YYYY);
    p += 4;
    unpack(p, 1, HALF_ZERO, F16);
    unpack(p + 12, 2, DENOM_ZERO, fp16 ? F16 : I16);
    p += 24;
    for (u32 half = 0; half < 2; ++half, p += 4) {
        shader_instruction(p, MUL, F32, half ? 1 : 3, 15);
        shader_source(p, 0, TEMP, half ? 1 : 4, XYZW);
        shader_source(p, 1, TEMP, 0, WWWW);
    }
    if (check_midpoint) {
        /* Zero mass saturates. A half-code floor avoids division by
         * zero and leaves all positive integer denominators intact. */
        for (u32 d = 2; d <= 5; d += 3, p += 4) {
            shader_instruction(p, SELECT, F32, d, 15);
            p[0] |= 2u << 6;
            shader_source(p, 0, TEMP, d, XYZW);
            shader_source(p, 1, UNIFORM, SCALE, WWWW);
            shader_source(p, 2, TEMP, d, XYZW);
        }
    }
    if (check_midpoint) {
        shader_instruction(p, MUL, F32, 0, 8);
        shader_source(p, 0, TEMP, 0, WWWW);
        shader_source(p, 1, UNIFORM, SCALE, ZZZZ);
        p += 4;
    }
    /* Round the low half before the high division reuses t5 (low d).
     * Leave the high numerator t1 live until both halves are finished. */
    for (u32 r = 1; r <= 2; ++r) {
        u32 d = r == 1 ? 5 : 2, q = 5 - r;
        divide4(p, r == 1 ? 3 : 1, d, q);
        p += 24;
        if (check_midpoint) {
            shader_instruction(p, MUL, F32, q, 15);
            shader_source(p, 0, TEMP, q, XYZW);
            shader_source(p, 1, UNIFORM, SCALE, ZZZZ);
            p = round_mass(p + 4, q, d);
        }
    }
    if (!check_midpoint) {
        for (u32 r = 1; r <= 2; ++r, p += 4) {
            shader_instruction(p, MAD, F32, r, 15);
            shader_source(p, 0, TEMP, 5 - r, XYZW);
            shader_source(p, 1, UNIFORM, SCALE, ZZZZ);
            shader_source(p, 2, UNIFORM, SCALE, WWWW);
        }
    }
    for (u32 r = 1; r <= 2; ++r, p += 4) {
        if (fp16) {
            shader_convert_half(p, r);
            continue;
        }
        shader_instruction(p, F2IRND, I32, r, 15);
        p[1] |= 2; /* nearest even */
        shader_source(p, 0, TEMP, check_midpoint ? 5 - r : r, XYZW);
    }
    pack_result(p, fp16 ? F16 : I16);
    image(p + 4, RESULT, 2, XYYY);
}

static u32 *tensor(u32 *p, u32 slot, u32 width, u32 rows, u32 planes, int half)
{
    const u32 image[] = {0, 2 * width, rows << 16 | width,
                         (half ? 0x44404071 : 0x444040f1) | (planes > 1 || rows > 1 ? 0x1000 : 0),
                         2 * width * rows, planes, half ? 0x10dd10b0 : 0x10d810b0, 0};
    p = shader_uniform(p, slot * 4, image);
    return shader_uniform(p, slot * 4 + 4, image + 4);
}

/* Unpacking pairs each source lane with a zero point and binary16 unit
 * multipliers. Packing takes four words from each register in order. */
static u32 *mapping(u32 *p, u32 slot, int fp16)
{
    u32 m[16] = {0};
    if (slot == PACK && fp16) shader_half_mapping(m, 0, 1);
    else if (slot == PACK) {
        for (u32 lane = 0; lane < 8; ++lane) {
            m[0] |= 3u << (4 * lane);
            m[1] |= (lane / 4) << (4 * lane);
            m[2 + lane / 4] |= (lane % 4) << (8 * (lane % 4));
        }
        m[7] = 0x2400;
    } else {
        for (u32 lane = 0; lane < 4; ++lane) {
            m[0] |= 9u << (8 * lane);
            m[1] |= 4u << (8 * lane);
            m[2 + lane / 2] |= (lane + (slot == HIGH ? 4 : 0)) << (16 * (lane % 2));
            m[4] |= 10u << (8 * lane);
            m[8 + 2 * lane] = 0x3c003c00;
        }
        m[7] = 1u << 8;
    }
    for (u32 i = 0; i < 16; i += 4) p = shader_uniform(p, slot * 4 + i, m + i);
    return p;
}

static u32 *arithmetic(u32 *p, const u32 scales[4], int fp16, u32 left, u32 right)
{
    p = shader_uniform(p, SCALE * 4, scales);
    *p++ = 0x0801d800 + HALF_ZERO * 4;
    *p++ = left;
    p = mapping(p, LOW, fp16);
    p = mapping(p, HIGH, fp16);
    *p++ = 0x0801d800 + DENOM_ZERO * 4;
    *p++ = right;
    p = mapping(p, PACK, fp16);
    return p;
}

static u32 *binary_alu(u32 *p, enum sp_op op, int left, int right, int affine)
{
    /* t4,t5 hold the low lanes and t1,t2 the high lanes. Compute
     * the high result in t2 before packing the low result into t1. */
    int mul = op == SP_MUL;
    for (u32 src = 1; src <= 4; src += 3) {
        u32 dst = src == 1 ? 2 : 1;
        shader_instruction(p, mul ? MUL : ADD, F32, dst, 15);
        shader_source(p, 0, TEMP, left ? 4 : src, left ? XXXX : XYZW);
        shader_source(p, mul ? 1 : 2, TEMP, right ? 5 : src + 1, right ? XXXX : XYZW);
        if (op == SP_SUB) p[3] |= 1u << 22; /* negate source two */
        shader_instruction(p + 4, MUL, F32, dst, 15);
        shader_source(p + 4, 0, TEMP, dst, XYZW);
        shader_source(p + 4, 1, UNIFORM, SCALE, XXXX);
        shader_instruction(p + 8, F2IRND, I32, dst, 15);
        p[9] |= 2; /* nearest even */
        shader_source(p + 8, 0, TEMP, dst, XYZW);
        p += 12;
        if (affine) {
            shader_instruction(p, ADD, I32, dst, 15);
            shader_source(p, 0, TEMP, dst, XYZW);
            shader_source(p, 2, UNIFORM, SCALE, YYYY);
            p += 4;
        }
    }
    return p;
}

void shader_binary(enum sp_op op, int shift, struct shader_operand a, struct shader_operand b,
                   u32 *code, u32 *state)
{
    u32 width = a.width > b.width ? a.width : b.width;
    u32 rows = a.rows > b.rows ? a.rows : b.rows;
    u32 planes = a.planes > b.planes ? a.planes : b.planes;
    int mul = op == SP_MUL, left = a.width < width, right = b.width < width;
    memset(code, 0, SHADER_BINARY_PROGRAM_BYTES);
    /* For a column broadcast the dispatch has one plane, so t0.z is
     * zero. Read column zero and reuse its first lane for both halves.
     * Keep each input in its original position, including for Sub. */
    image(code, NUMERATOR, 1, left ? ZYYY : XYYY);
    image(code + 20, DENOMINATOR, 2, right ? ZYYY : XYYY);
    unpack(code + 40, 1, HALF_ZERO, mul ? I16 : F16);
    unpack(code + 52, 2, DENOM_ZERO, mul ? I16 : F16);
    u32 *p = binary_alu(code + 64, op, left, right, 0);
    pack_result(p, I16);
    image(p + 4, RESULT, 2, XYYY);

    /* The image sampler clamps Y to a singleton row. The image
     * instruction sequence clamps Z before adding the plane offset. */
    p = shader_prologue(state);
    p = tensor(p, NUMERATOR, a.width, a.rows, a.planes, !mul);
    p = tensor(p, DENOMINATOR, b.width, b.rows, b.planes, !mul);
    p = tensor(p, RESULT, width, rows, planes, 0);
    const u32 scales[] = {(127u + shift) << 23, 0, 0, 0};
    p = arithmetic(p, scales, 0, 0, 0);
    u32 y = shader_group(rows), z = shader_group(planes);
    shader_dispatch_group(shader_setup(p), SHADER_BINARY_CODE_BYTES / 16, 6, 8, y, z,
                          (width + 31) / 32, rows / y, planes / z);
}

/* All three images have one plane per channel. The dispatch covers
 * exactly that depth, so base + z * stride needs no clamp. A channel
 * vector reads (0,0) and broadcasts its first byte to both groups. */
static void byte_image(u32 *p, u32 slot, u32 reg, int channel)
{
    shader_instruction(p, MOV, I32, reg, 3);
    if (channel) {
        shader_source(p, 2, IMMEDIATE, 0, 0);
        p[3] |= 2u << 25;
    } else shader_source(p, 2, TEMP, 0, XYYY);
    shader_instruction(p + 4, IMADLO, I32, reg, 4);
    shader_source(p + 4, 0, TEMP, 0, ZZZZ);
    shader_source(p + 4, 1, UNIFORM, slot + 1, XXXX);
    shader_source(p + 4, 2, UNIFORM, slot, XXXX);
    image_io(p + 8, slot, reg, U8);
}

static void rebase(u32 *p, u32 reg)
{
    shader_instruction(p, XOR, I32, reg, 3);
    shader_source(p, 0, TEMP, reg, XYZW);
    shader_source(p, 2, UNIFORM, SCALE, ZZZZ);
}

void shader_product(struct shader_operand a, struct shader_operand b, u32 multiplier,
                    const u32 zero[3], int sign, u32 *code, u32 *state)
{
    int channel = b.width != a.width || b.rows != a.rows;
    memset(code, 0, SHADER_BINARY_PROGRAM_BYTES);
    byte_image(code, NUMERATOR, 1, 0);
    byte_image(code + 12, DENOMINATOR, 2, channel);
    rebase(code + 24, 1);
    rebase(code + 28, 2);
    unpack(code + 32, 1, HALF_ZERO, U8);
    unpack(code + 44, 2, DENOM_ZERO, U8);
    /* The centered integer product fits exactly in binary32. Apply
     * the combined scale once and round before adding the output zero. */
    u32 *p = binary_alu(code + 56, SP_MUL, 0, channel, 1);
    pack_result(p, U8);
    rebase(p + 4, 1);
    byte_image(p + 8, RESULT, 2, 0);

    p = shader_prologue(state);
    for (u32 slot = NUMERATOR; slot <= RESULT; slot += 2) {
        struct shader_operand im = slot == DENOMINATOR ? b : a;
        const u32 desc[] = {0, im.width, im.rows << 16 | im.width, 0x444051f0,
                            im.width * im.rows, im.planes, 0x10da10b0, 0};
        p = shader_uniform(p, slot * 4, desc);
        p = shader_uniform(p, slot * 4 + 4, desc + 4);
    }
    const u32 scales[] = {multiplier, zero[2], sign ? 0x80808080 : 0, 0};
    p = arithmetic(p, scales, 0, zero[0], zero[1]);
    u32 y = shader_group(a.rows), z = shader_group(a.planes);
    shader_dispatch_group(shader_setup(p), SHADER_PRODUCT_CODE_BYTES / 16, 6, 8, y, z,
                          (a.width + 31) / 32, a.rows / y, a.planes / z);
}

static int valid(u32 elements, int fraction)
{
    return elements && elements <= UINT32_MAX / 2 && fraction >= -1 && fraction <= 15;
}

int shader_division(u32 width, u32 rows, int fraction, int check_midpoint, u32 *code,
                    u32 state[SHADER_DIVISION_STATE_BYTES / 4])
{
    if (!code || !state || width > UINT16_MAX || rows > UINT16_MAX ||
        !valid(width * rows, fraction)) return 0;
    int fp16 = fraction == -1;
    if (check_midpoint && (fp16 || fraction > 8)) return 0;
    u32 words = check_midpoint ? SHADER_MASS_PROGRAM_WORDS : SHADER_DIVISION_PROGRAM_WORDS;
    u32 bytes = check_midpoint ? SHADER_MASS_CODE_BYTES : SHADER_DIVISION_CODE_BYTES;
    memset(code, 0, words * sizeof *code);
    program(code, check_midpoint, fp16);
    u32 *p = shader_prologue(state);
    p = tensor(p, NUMERATOR, 1, 1, 1, 1);
    p = tensor(p, DENOMINATOR, width, rows, 1, fp16);
    p = tensor(p, RESULT, width, rows, 1, fp16);
    const u32 scales[] = {0, (127u + (fp16 ? 0 : fraction)) << 23,
                          (127u + (fp16 ? 0 : 15)) << 23, check_midpoint ? 0x3f000000 : 0};
    p = arithmetic(p, scales, fp16, 0, 0);
    u32 y = shader_group(rows);
    shader_dispatch_group(shader_setup(p), bytes / 16, 7, 8, y, 1, (width + 31) / 32, rows / y, 1);
    return 1;
}

int shader_division_run(u32 elements, int fraction, const void *input, void *output)
{
    if (!input || !output || !valid(elements, fraction)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (u32 i = 0; i < elements; ++i) {
        int16_t d;
        memcpy(&d, src + 2 * i, 2);
        /* A zero denominator yields positive infinity before the signed
         * saturating conversion. The two-component DIV is modeled as a
         * binary32 quotient, followed by exact scaling by 2^15. */
        int16_t code;
        if (fraction == -1) {
            if ((d & 0x7c00) == 0x7c00) return 0;
            float x = sp_half(d);
            code = x ? shader_narrow(1.0f / x) : 0x7c00;
        } else code = d ? npu_output_code(((float)(1u << fraction) / d) * 32768.0f) : INT16_MAX;
        memcpy(dst + 2 * i, &code, 2);
    }
    return 1;
}
