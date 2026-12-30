#include "requantize.h"
#include "npucc.h"
#include <string.h>

typedef uint32_t u32;
enum { ADD = 1, MOV = 9, BRANCH = 0x16, DOT = 0x45, SWIZZLE = 0x2b, LOAD = 0x34, STORE = 0x35, CLAMP = 0x36,
       ADDSAT = 0x3b, MULLO = 0x3c, MULHI = 0x40, IMAD = 0x4c, ABS = 0x57,
       LSHIFT = 0x59, RSHIFT = 0x5a, OR = 0x5c, AND = 0x5d, XOR = 0x5e, TABLE_LOAD = 0x79 };
enum { TEMP = 0, UNIFORM = 2, CONTROL = 4, IMMEDIATE = 7, S32 = 1, S8 = 2, S16 = 5, U32 = 6, U8 = 7 };
enum { X = 0, Y = 0x55, Z = 0xaa, W = 0xff, XYZW = 0xe4, XYWW = 0xf4 };
enum { INPUT = 0, TABLE = 2, OUTPUT = 4, LIMIT = 6, STEP = 7 };

static void immediate(u32 *p, u32 value)
{
    shader_source(p, 2, IMMEDIATE, value, 0);
    p[3] |= 4u << 25;
}

static void plane(u32 *p, u32 slot, u32 dst)
{
    shader_instruction(p, IMAD, S32, dst, 8);
    shader_source(p, 0, TEMP, 0, Z);
    shader_source(p, 1, UNIFORM, slot + 1, X);
    shader_source(p, 2, UNIFORM, slot, X);
}

static u32 *vector(u32 *p, u32 op, u32 type, u32 dst, u32 src, u32 group, u32 rhs, u32 swizzle)
{
    shader_instruction(p, op, type, dst, 15);
    shader_source(p, 0, TEMP, src, XYZW);
    if (group == IMMEDIATE) immediate(p, rhs);
    else shader_source(p, 2, group, rhs, swizzle);
    return p + 4;
}

static u32 *scale_q31_reg(u32 *p, u32 reg, u32 group, u32 slot, int right_only)
{
    if (!right_only) p = vector(p, LSHIFT, S32, reg, reg, group, slot, Y);

    /* For signed product P = 2^32 H + L with unsigned L, the rounded
     * high product is 2H + (((L >> 30) + 1) >> 1). Ties round up.
     * Integer multiplies are scalar. The remaining ALU work is vector. */
    for (u32 lane = 0; lane < 4; ++lane)
        for (u32 i = 0; i < 2; ++i, p += 4) {
            shader_instruction(p, i ? MULHI : MULLO, S32, 3+i, 1u << lane);
            shader_source(p, 0, TEMP, reg, lane * Y);
            shader_source(p, 1, group, slot, X);
        }
    p = vector(p, RSHIFT, U32, 3, 3, IMMEDIATE, 30, 0);
    p = vector(p, ADD, U32, 3, 3, IMMEDIATE, 1, 0);
    p = vector(p, RSHIFT, U32, 3, 3, IMMEDIATE, 1, 0);
    p = vector(p, LSHIFT, S32, 4, 4, IMMEDIATE, 1, 0);
    p = vector(p, ADD, S32, 4, 4, TEMP, 3, XYZW);

    /* Round the magnitude in unsigned arithmetic so adding the half
     * divisor cannot overflow. Restore the sign for ties away from zero. */
    p = vector(p, RSHIFT, S32, 3, 4, IMMEDIATE, 31, 0);
    shader_instruction(p, ABS, S32, reg, 15);
    shader_source(p, 2, TEMP, 4, XYZW);
    p = vector(p + 4, ADD, U32, reg, reg, group, slot, W);
    p = vector(p, RSHIFT, U32, reg, reg, group, slot, Z);
    p = vector(p, XOR, S32, reg, reg, TEMP, 3, XYZW);
    p = vector(p, ADD, S32, reg, reg, TEMP, 3, XYZW);
    p[-1] |= 1u << 22;
    return p;
}

static u32 *scale_q31(u32 *p, u32 group, u32 slot, int right_only)
{
    return scale_q31_reg(p, 2, group, slot, right_only);
}

static u32 *shader_scale_q31(u32 *p, int sign, int right_only)
{
    if (sign && right_only) return scale_q31(p, TEMP, 1, 1);
    /* Bias is consumed. Form t1.yz = max(s,0), max(-s,0), skipping
     * the clamp when unsigned rows only shift right. Signed rows
     * already carry -s in Z and the rounding offset in W. */
    shader_instruction(p, ADD, S32, 1, sign ? 2 : 4);
    shader_source(p, 0, UNIFORM, STEP, Z);
    shader_source(p, 2, TEMP, 1, sign ? Z : Y);
    p[3] |= 1u << 22;
    p += 4;
    if (!right_only) {
        shader_instruction(p, CLAMP, S32, 1, 6);
        p[1] |= 1u << 10;
        shader_source(p, 0, TEMP, 1, XYZW);
        shader_source(p, 1, UNIFORM, STEP, X);
        p += 4;
    }
    if (sign) return scale_q31(p, TEMP, 1, 0);
    shader_instruction(p, LSHIFT, U32, 1, 8);
    shader_source(p, 0, UNIFORM, STEP, Y);
    shader_source(p, 2, TEMP, 1, Z);
    shader_instruction(p + 4, RSHIFT, U32, 1, 8);
    shader_source(p + 4, 0, TEMP, 1, W);
    immediate(p + 4, 1);
    return scale_q31(p + 8, TEMP, 1, right_only);
}

static u32 *shader_pack_i8(u32 *p, u32 reg, int add_min)
{
    /* Shift the activation range to [0, high-low] for CLAMP. */
    p = vector(p, ADDSAT, S32, reg, reg, UNIFORM, LIMIT, Z);
    shader_instruction(p, CLAMP, S32, reg, 15);
    p[1] |= 1u << 10;
    shader_source(p, 0, TEMP, reg, XYZW);
    shader_source(p, 1, UNIFORM, LIMIT, Y);
    p += 4;
    if (add_min) p = vector(p, ADD, S32, reg, reg, UNIFORM, LIMIT, X);
    shader_instruction(p, SWIZZLE, U8, reg, 15);
    shader_source(p, 0, TEMP, reg, XYZW);
    shader_source(p, 1, UNIFORM, LIMIT, W);
    immediate(p, 15);
    return p + 4;
}

static u32 *store_u8_reg(u32 *p, u32 reg)
{
    shader_instruction(p, STORE, U8, UINT32_MAX, 0);
    p[0] |= 3u << 27 | 1u << 11;
    shader_source(p, 0, UNIFORM, OUTPUT, XYZW);
    shader_source(p, 1, TEMP, 0, XYWW);
    shader_source(p, 2, TEMP, reg, XYZW);
    return p + 4;
}

static u32 *store_i8(u32 *p)
{
    return store_u8_reg(shader_pack_i8(p, 2, 1), 2);
}

/* Round the 53 significant bits of a positive binary64 scale to 31.
 * The hidden bit gives a significand in [1,2), so a multiplier in
 * [1/2,1) needs exponent bias 1023 minus one. A carry renormalizes it. */
static struct q31_factor factor(double scale)
{
    uint64_t bits;
    memcpy(&bits, &scale, sizeof bits);
    int shift = (int)(bits >> 52) - 1022;
    uint64_t one = 1ull << 52;
    u32 q = ((one | (bits & (one-1))) + (1u << 21)) >> 22;
    if (q == 1u << 31) { q >>= 1; ++shift; }
    return shift < -31 ? (struct q31_factor){0} : (struct q31_factor){q, shift};
}

static u32 peak(int zero)
{
    return zero < 0 ? 127 - zero : 128 + zero;
}

int binary_scales(const struct npu_affine *q, int add, int sign, struct binary_q31 *s)
{
    int center = sign ? 0 : 128;
    u32 a = peak(q[0].zero-center), b = peak(q[1].zero-center), bound;
    if (add) {
        /* ADD aligns both centered bytes with 20 fractional bits. The
         * larger input's multiplier is 1/2, so it needs just a shift. */
        s->large = q[1].scale > q[0].scale;
        double unit = 2.0 * q[s->large].scale;
        s->input = factor(q[1-s->large].scale / unit);
        s->output = factor(unit / (0x1p20 * q[2].scale));
        bound = (a + b) << 19;
    } else {
        /* TFLite rounds both the MUL product and ratio in binary32. */
        s->large = -1;
        s->input = (struct q31_factor){0};
        s->output = factor(q[0].scale * q[1].scale / q[2].scale);
        bound = a * b;
    }
    /* Any positive shift precedes multiplication in signed 32 bits. */
    int left = s->output.shift;
    return left <= 0 || (left <= 30 && bound <= (unsigned)INT32_MAX >> left);
}

enum { RHS = 2, EXTEND = 7, ZERO = 8, ALIGN = 9, RESULT = 10 };

static u32 *load_byte(u32 *p, u32 slot, u32 reg, int sign, int channel)
{
    u32 coord = channel ? reg : 0;
    if (channel) {
        shader_instruction(p, MOV, S32, coord, 3);
        immediate(p, 0);
        p += 4;
    }
    plane(p, slot, coord);
    shader_instruction(p + 4, LOAD, U8, reg, 0);
    if (!channel) p[4] |= 3u << 27;
    shader_source(p + 4, 0, UNIFORM, slot, XYZW);
    shader_source(p + 4, 1, TEMP, coord, XYWW);
    immediate(p + 4, 0);
    /* Move each byte to bits 31:24, then sign- or zero-extend. A
     * channel load uses the first byte in all four components. */
    shader_instruction(p + 8, LSHIFT, U32, reg, 15);
    shader_source(p + 8, 0, TEMP, reg, X);
    shader_source(p + 8, 2, UNIFORM, EXTEND, channel ? X : XYZW);
    p = vector(p + 12, RSHIFT, sign ? S32 : U32, reg, reg, IMMEDIATE, 24, 0);
    return vector(p, ADD, S32, reg, reg, UNIFORM, ZERO, slot == INPUT ? X : Y);
}

static u32 *fixed_scale(u32 *p, u32 slot, struct q31_factor f, unsigned align)
{
    u32 left = f.shift > 0 ? f.shift : 0, right = left - f.shift;
    return shader_uniform(p, slot * 4, (u32[]){f.multiplier, left + align, right, (1u << right) >> 1});
}

u32 shader_binary_q31(const u32 size[3], const struct npu_affine *q, const struct binary_q31 *s,
                      int sign, int channel, u32 *code, u32 *state)
{
    u32 w = size[0], h = size[1], c = size[2];
    memset(code, 0, BINARY_Q31_PROGRAM_BYTES);
    u32 *p = load_byte(code, INPUT, s->large == 0 ? 1 : 2, sign, 0);
    p = load_byte(p, RHS, s->large == 0 ? 2 : 1, sign, channel);
    if (s->large >= 0) {
        p = vector(p, LSHIFT, S32, 1, 1, IMMEDIATE, 19, 0);
        p = scale_q31(p, UNIFORM, ALIGN, 0);
        p = vector(p, ADD, S32, 2, 2, TEMP, 1, XYZW);
    } else {
        for (u32 lane = 0; lane < 4; ++lane, p += 4) {
            shader_instruction(p, MULLO, S32, 2, 1u << lane);
            shader_source(p, 0, TEMP, 2, lane * Y);
            shader_source(p, 1, TEMP, 1, lane * Y);
        }
    }
    plane(p, OUTPUT, 0);
    p = scale_q31(p + 4, UNIFORM, RESULT, 0);
    u32 instructions = (store_i8(p) - code) / 4;
    p = shader_prologue(state);
    for (u32 slot = INPUT; slot <= OUTPUT; slot += 2) {
        int singleton = slot == RHS && channel;
        u32 width = singleton ? 1 : w, height = singleton ? 1 : h;
        u32 d[] = {0, width, height << 16 | width, 0x444051f0, width * height, c, 0x10da10b0, 0};
        p = shader_uniform(p, slot * 4, d);
        p = shader_uniform(p, slot * 4 + 4, d + 4);
    }
    int low = sign ? -128 : 0;
    p = shader_uniform(p, LIMIT * 4, (u32[]){low, 255, q[2].zero-low, 0xc840});
    p = shader_uniform(p, EXTEND * 4, (u32[]){24,16,8,0});
    p = shader_uniform(p, ZERO * 4, (u32[]){-q[0].zero, -q[1].zero, 0, 0});
    p = fixed_scale(p, ALIGN, s->input, 20);
    p = fixed_scale(p, RESULT, s->output, 0);
    u32 y = shader_group(h), z = shader_group(c);
    shader_dispatch_group(shader_setup(p), instructions, 5, 4, y, z, (w+15)/16, h/y, c/z);
    return instructions * 16;
}

/* Four adjacent output points share a 16-byte weight fetch. Each DP
 * consumes two vectors of signed bytes, producing one signed word.
 * Rotate each eight-byte input row to select a window of taps. A shift
 * of zero pairs the sixteen byte lanes in order for a dense product. */
static void dot_mapping(u32 m[16], u32 shift)
{
    for (u32 i = 0; i < 16; ++i) {
        m[0] |= 1u << (2*i);
        m[4] |= 1u << (2*i);
        m[2+i/8] |= (i/8*8 + (i+shift)%8) << (4*(i%8));
        m[5+i/8] |= i << (4*(i%8));
    }
    m[7] = 3u << 8;
}

static void dot_load(u32 *p, u32 dst, u32 row, u32 bytes)
{
    /* t1 = (first point, filter, reduction offset, input plane address). */
    int weight = row >= 4;
    shader_instruction(p, weight ? TABLE_LOAD : LOAD, S8, dst, 0);
    p[0] |= (bytes-1) << 27;
    shader_source(p, 0, UNIFORM, weight ? TABLE : INPUT, XYZW);
    shader_source(p, 1, TEMP, 1, weight ? 0x56 : 0xf2); /* zyyy or zxww */
    immediate(p, (row % 4) << 5);
}

enum { MAP = 8, STRIDE = 12, LANES = 13 };

static u32 *skip_edge(u32 *p, u32 coord, u32 lane, u32 limit)
{
    shader_instruction(p, BRANCH, U32, UINT32_MAX, 0);
    p[0] |= 3u << 6; /* GE */
    shader_source(p, 0, TEMP, coord, lane);
    shader_source(p, 1, UNIFORM, limit, Y);
    return p + 4;
}

static u32 *dot_inputs(u32 *p, u32 lanes, int partial, u32 bytes)
{
    for (u32 i = 0; i < 4; ++i, p += 4) {
        if (partial) {
            shader_instruction(p, MOV, S32, 1, 1);
            shader_source(p, 2, TEMP, lanes, i*Y);
            p += 4;
        }
        dot_load(p, 2+i, partial ? 0 : i, bytes);
    }
    return p;
}

static void dot_lane(u32 *p, u32 dst, u32 weight, u32 i, u32 src, u32 map)
{
    shader_instruction(p, DOT, S32, dst, 0);
    p[0] |= (16u+i) << 27 | i << 23;
    p[1] = S8 << 3 | S8 << 6;
    shader_source(p, 0, TEMP, src, X);
    shader_source(p, 1, TEMP, weight, XYZW);
    shader_source(p, 2, CONTROL, map, XYZW);
}

static u32 *dot_products(u32 *p, u32 dst, u32 weight)
{
    for (u32 i = 0; i < 4; ++i, p += 4) dot_lane(p, dst, weight, i, 2+i, MAP);
    return p;
}

static u32 *dot_store(u32 *p, u32 sum, int sign, int right_only)
{
    p = vector(p, ADD, S32, 2, sum, TEMP, 1, sign ? Y : Z);
    p = shader_scale_q31(p, sign, right_only);
    plane(p, OUTPUT, 0);
    return store_i8(p + 4);
}

static u32 *dot_image(u32 *p, u32 slot, u32 width, u32 height, u32 depth)
{
    u32 d[] = {0, width, height << 16 | width, 0x444051f0, width*height, depth, 0x10da10b0, 0};
    p = shader_uniform(p, slot*4, d);
    return shader_uniform(p, slot*4+4, d+4);
}

static u32 *dot_map_uniforms(u32 *p)
{
    u32 m[16] = {0};
    dot_mapping(m, 0);
    for (u32 i = 0; i < 16; i += 4) p = shader_uniform(p, 4*MAP+i, m+i);
    return p;
}

/* Each thread scans one channel. t1.w advances by sixteen
 * bytes at a time. A short last load gets zero weights past its end. */
u32 shader_average(u32 area, u32 channels, int sign, u32 *code, u32 *state)
{
    enum { OUT = 2, PARAM = 4, GAIN = 5, TAIL = 6, CMP = 0x31, WRITE = 0x7a };
    u32 tail = area % 16;
    memset(code, 0, AVG_PROGRAM_BYTES);
    u32 *p = skip_edge(code, 0, X, OUT);
    shader_instruction(p, IMAD, U32, 1, 8);
    shader_source(p, 0, TEMP, 0, X);
    shader_source(p, 1, UNIFORM, PARAM, X);
    shader_source(p, 2, UNIFORM, INPUT, X);
    shader_instruction(p+4, ADD, U32, 0, 8);
    shader_source(p+4, 0, TEMP, 1, W);
    shader_source(p+4, 2, UNIFORM, PARAM, Y);
    shader_instruction(p+8, MOV, U32, 1, 5);
    immediate(p+8, 0);
    shader_instruction(p+12, MOV, U32, 4, 1);
    immediate(p+12, 0);
    p += 16;
    for (u32 i = area < 16; i <= !!tail; ++i) {
        shader_instruction(p, MOV, U32, 3, 15);
        shader_source(p, 2, UNIFORM, i ? TAIL : PARAM, i ? XYZW : W);
        p += 4;
        u32 loop = (p-code)/4;
        dot_load(p, 2, 0, i ? tail : 16);
        p += 4;
        if (!sign) p = vector(p, XOR, U32, 2, 2, UNIFORM, PARAM, Z);
        dot_lane(p, 5, 3, 0, 2, MAP);
        shader_instruction(p+4, ADD, S32, 4, 1);
        shader_source(p+4, 0, TEMP, 4, X);
        shader_source(p+4, 2, TEMP, 5, X);
        p += 8;
        if (i) break;
        shader_instruction(p, ADD, U32, 1, 8);
        shader_source(p, 0, TEMP, 1, W);
        immediate(p, 16);
        shader_instruction(p+4, BRANCH, U32, UINT32_MAX, 0);
        p[4] |= 6u << 6; /* NE */
        shader_source(p+4, 0, TEMP, 1, W);
        shader_source(p+4, 1, TEMP, 0, W);
        p[7] |= loop << 7;
        p += 8;
    }
    /* DP16 consumes signed bytes. Restore the 128*N shift for UINT8,
     * or translate INT8 to the same positive interval. Bias by N/2,
     * one less on negative signed ties to round them down. */
    if (sign && !(area & 1)) {
        p = vector(p, RSHIFT, S32, 3, 4, IMMEDIATE, 31, 0);
        p = vector(p, ADD, S32, 4, 4, TEMP, 3, XYZW);
    }
    p = vector(p, ADD, U32, 4, 4, UNIFORM, GAIN, X);
    /* A * floor((2^32-1)/N) / 2^32 undershoots A/N by < 1
     * since A fits in a word. Correct the quotient if R >= N. */
    shader_instruction(p, MULHI, U32, 3, 1);
    shader_source(p, 0, TEMP, 4, X);
    shader_source(p, 1, UNIFORM, GAIN, Y);
    shader_instruction(p+4, IMAD, U32, 4, 1);
    shader_source(p+4, 0, TEMP, 3, X);
    shader_source(p+4, 1, UNIFORM, GAIN, Z);
    shader_source(p+4, 2, TEMP, 4, X);
    shader_instruction(p+8, CMP, U32, 4, 1);
    p[8] |= 3u << 6;
    shader_source(p+8, 0, TEMP, 4, X);
    shader_source(p+8, 1, UNIFORM, PARAM, X);
    immediate(p+8, 1);
    p = vector(p+12, ADD, U32, 3, 3, TEMP, 4, XYZW);
    if (sign) p = vector(p, XOR, U32, 3, 3, IMMEDIATE, 128, 0);
    shader_instruction(p, WRITE, U8, UINT32_MAX, 0);
    p[0] |= 1u << 11;
    shader_source(p, 0, UNIFORM, OUT, XYZW);
    shader_source(p, 1, TEMP, 0, 0x54); /* xyyy */
    shader_source(p, 2, TEMP, 3, XYZW);
    u32 instructions = (p+4-code)/4;
    code[3] |= instructions << 7;

    p = dot_image(shader_prologue(state), INPUT, 16, 1, 1);
    p = dot_image(p, OUT, channels, 1, 1);
    p = shader_uniform(p, 4*PARAM, (u32[]){area, area-tail, 0x80808080, 0x01010101});
    p = shader_uniform(p, 4*GAIN, (u32[]){128*area + area/2, UINT32_MAX/area, -area, 0});
    u32 weights[4] = {0};
    memset(weights, 1, tail);
    p = shader_uniform(p, 4*TAIL, weights);
    shader_dispatch_group(shader_setup(dot_map_uniforms(p)), instructions, 6, 1, 1, 1, (channels+3)/4, 1, 1);
    return instructions*16;
}

static u32 *dot_params(u32 *p, int sign, int zero, u32 last)
{
    int low = sign ? -128 : 0;
    p = shader_uniform(p, 4*LIMIT, (u32[]){low, 255, zero-low, 0xc840});
    p = shader_uniform(p, 4*STEP, (u32[]){31, 1, 0, last});
    return dot_map_uniforms(p);
}

u32 shader_dot_bytes(u32 points, u32 rows, u32 k, u32 outputs, u32 groups,
                     int sign, int out_sign, int wz, int zero, u32 *code, u32 *state, int right_only)
{
    u32 padded = (k+15) & ~15u;
    /* t2..t5 hold four points. Alternate weights in t6 and t7 so
     * t8..t13 suffice for products, sums and clamped coordinates.
     * A single filter can overwrite its first point with products. */
    u32 filters = dot_filters(outputs, groups);
    int compact = filters == 1 && !wz;
    u32 products = compact ? 2 : 8, sum = compact ? 7 : 9;
    u32 lanes = sum + filters;
    memset(code, 0, dot_program_bytes(outputs, groups, sign));
    u32 *p = code;
    if (filters > 1) {
        shader_instruction(p, LSHIFT, S32, 0, 4);
        shader_source(p, 0, TEMP, 0, Z);
        immediate(p, filters == 4 ? 2 : 1);
        p += 4;
    }
    shader_instruction(p, MOV, S32, 1, 3);
    shader_source(p, 2, TEMP, 0, 0xa8); /* xzzz */
    shader_instruction(p + 4, MOV, S32, 1, 4);
    immediate(p + 4, 0);
    shader_instruction(p + 8, IMAD, S32, 1, 8);
    shader_source(p + 8, 0, TEMP, 0, Z);
    shader_source(p + 8, 1, UNIFORM, STRIDE, X);
    shader_source(p + 8, 2, UNIFORM, INPUT, X);
    shader_instruction(p + 12, IMAD, S32, 1, 8);
    shader_source(p + 12, 0, TEMP, 0, Y);
    shader_source(p + 12, 1, UNIFORM, INPUT+1, X);
    shader_source(p + 12, 2, TEMP, 1, W);
    p += 16;
    for (u32 j = 0; j < filters; ++j, p += 4) {
        shader_instruction(p, MOV, S32, sum+j, 15);
        immediate(p, 0);
    }
    /* A dispatch covers a multiple of sixteen points. Output masking
     * applies horizontally. The same coordinate addresses input rows,
     * so keep every speculative read within the last valid row. */
    int partial = points % 4 != 0;
    if (points % 16) {
        if (partial) {
            shader_instruction(p, ADD, S32, lanes, 15);
            shader_source(p, 0, TEMP, 0, X);
            shader_source(p, 2, UNIFORM, LANES, XYZW);
            p += 4;
        }
        u32 addr = partial ? lanes : 1;
        shader_instruction(p, CLAMP, S32, addr, partial ? 15 : 1);
        p[1] |= 1u << 10;
        shader_source(p, 0, TEMP, addr, XYZW);
        shader_source(p, 1, UNIFORM, STRIDE, Y);
        p += 4;
    }
    u32 start = (p-code)/4;
    u32 tail = sign ? 0 : k % 16;
    p = dot_inputs(p, lanes, partial, !sign && k < 16 ? k : 16);
    u32 accumulate = (p-code)/4;
    if (!sign)
        for (u32 i = 2; i < 6; ++i) p = vector(p, XOR, U32, i, i, UNIFORM, STRIDE, Z);
    if (wz) {
        /* DOT consumes signed bytes. All filters share the subtraction
         * dot(x-128, wz-128), including the padded taps at that zero. */
        shader_instruction(p, MOV, S32, 6, 15);
        shader_source(p, 2, UNIFORM, STRIDE, W);
        p = dot_products(p + 4, products, 6);
        for (u32 j = 0; j < filters; ++j) {
            p = vector(p, ADD, S32, sum+j, sum+j, TEMP, products, XYZW);
            p[-1] |= 1u << 22;
        }
    }
    dot_load(p, 6, 4, 16);
    p += 4;
    for (u32 j = 0; j < filters; ++j) {
        if (j+1 < filters) {
            dot_load(p, 6+(j+1)%2, 4+j+1, 16);
            p += 4;
        }
        p = dot_products(p, products, 6+j%2);
        p = vector(p, ADD, S32, sum+j, sum+j, TEMP, products, XYZW);
    }
    shader_instruction(p, ADD, S32, 1, 4);
    shader_source(p, 0, TEMP, 1, Z);
    immediate(p, 16);
    shader_instruction(p + 4, BRANCH, S32, UINT32_MAX, 0);
    p[4] |= 2u << 6;
    shader_source(p + 4, 0, TEMP, 1, Z);
    shader_source(p + 4, 1, UNIFORM, STEP, W);
    p[7] |= start << 7;

    /* The trailer follows the final padded weight block. Apply bias and
     * both rounding steps before any narrow store or transfer to DRAM. */
    p += 8;
    if (tail && k > 16) {
        /* After the last complete block t1.z is floor(k/16)*16.
         * Issue a short input read once, then reuse the arithmetic.
         * Padded weights cancel all unused bytes of those registers. */
        u32 *done = p;
        p = skip_edge(p, 1, Z, INPUT);
        p = dot_inputs(p, lanes, partial, tail);
        shader_instruction(p, BRANCH, S32, UINT32_MAX, 0);
        p[0] |= 2u << 6;
        shader_source(p, 0, TEMP, 1, Z);
        shader_source(p, 1, UNIFORM, INPUT, Y);
        p[3] |= accumulate << 7;
        p += 4;
        done[3] |= ((p-code)/4) << 7;
    }
    /* The first trailer can overwrite the coordinates after all
     * other loads have issued. t5..t7 survive the Q31 arithmetic. */
    for (u32 j = 1; j < filters; ++j, p += 4) dot_load(p, 4+j, 4+j, 16);
    dot_load(p, 1, 4, 16);
    p += 4;
    for (u32 j = 0; j < filters; ++j) {
        if (j) {
            shader_instruction(p, ADD, S32, 0, 4);
            shader_source(p, 0, TEMP, 0, Z);
            immediate(p, 1);
            shader_instruction(p + 4, MOV, S32, 1, 15);
            shader_source(p + 4, 2, TEMP, 4+j, XYZW);
            p += 8;
        }
        p = dot_store(p, sum+j, sign, right_only);
    }
    u32 instructions = (p-code)/4;

    p = shader_prologue(state);
    for (u32 slot = INPUT; slot <= OUTPUT; slot += 2) {
        u32 width = slot == TABLE ? padded+16 : slot == INPUT ? k : points;
        u32 height = slot == TABLE ? outputs : slot == INPUT ? points : rows;
        u32 depth = slot == TABLE ? 1 : slot == INPUT ? rows*groups : outputs;
        p = dot_image(p, slot, width, height, depth);
    }
    p = dot_params(p, out_sign, zero, tail ? k-tail : padded);
    p = shader_uniform(p, 4*STRIDE, (u32[]){groups == 1 ? 0 : points*rows*k, points-(partial ? 1 : 4),
                                            sign ? 0 : 0x80808080u, (uint8_t)wz * 0x01010101u});
    p = shader_uniform(p, 4*LANES, (u32[]){0, 1, 2, 3});
    u32 y = shader_group(rows), z = shader_group(outputs/filters);
    shader_dispatch_group(shader_setup(p), instructions, lanes+partial, 4, y, z,
                          (points+15)/16, rows/y, outputs/filters/z);
    return instructions*16;
}

static u32 *unpack_i16(u32 *p, u32 dst, u32 src, u32 swizzle, u32 unpack)
{
    shader_instruction(p, LSHIFT, U32, dst, 15);
    shader_source(p, 0, TEMP, src, swizzle);
    shader_source(p, 2, UNIFORM, unpack, XYZW);
    return vector(p + 4, RSHIFT, S32, dst, dst, IMMEDIATE, 16, 0);
}

static u32 *load_i16(u32 *p, u32 dst, u32 cells)
{
    shader_instruction(p, LOAD, S16, dst, 0);
    p[0] |= (cells - 1u) << 27;
    shader_source(p, 0, UNIFORM, INPUT, XYZW);
    shader_source(p, 1, TEMP, 0, XYWW);
    immediate(p, 0);
    return p + 4;
}

static u32 *advance_plane(u32 *p)
{
    shader_instruction(p, ADD, U32, 0, 8);
    shader_source(p, 0, TEMP, 0, W);
    shader_source(p, 2, UNIFORM, INPUT + 1, X);
    return p + 4;
}

static u32 *add_plane(u32 *p, int wide, u32 unpack)
{
    u32 raw = wide ? 4 : 3;
    p = load_i16(p, raw, wide ? 8 : 4);
    if (!wide) {
        p = unpack_i16(p, 3, raw, 0x50, unpack);
        return vector(p, ADD, S32, 2, 2, TEMP, 3, XYZW);
    }
    shader_instruction(p, LSHIFT, U32, 3, 15);
    shader_source(p, 0, TEMP, raw, 0x50);
    shader_source(p, 2, UNIFORM, unpack, XYZW);
    shader_instruction(p + 4, LSHIFT, U32, 4, 15);
    shader_source(p + 4, 0, TEMP, raw, 0xfa);
    shader_source(p + 4, 2, UNIFORM, unpack, XYZW);
    p = vector(p + 8, RSHIFT, S32, 3, 3, IMMEDIATE, 16, 0);
    p = vector(p, RSHIFT, S32, 4, 4, IMMEDIATE, 16, 0);
    p = vector(p, ADD, S32, 2, 2, TEMP, 3, XYZW);
    return vector(p, ADD, S32, 5, 5, TEMP, 4, XYZW);
}

static u32 *requant_row(u32 *p)
{
    shader_instruction(p, MOV, S32, 1, 1);
    immediate(p, 0);
    shader_instruction(p + 4, MOV, S32, 1, 2);
    shader_source(p + 4, 2, TEMP, 0, Z);
    shader_instruction(p + 8, TABLE_LOAD, S8, 1, 0);
    p[8] |= 15u << 27;
    shader_source(p + 8, 0, UNIFORM, TABLE, XYZW);
    shader_source(p + 8, 1, TEMP, 1, 0x54); /* xyyy */
    immediate(p + 8, 0);
    return p + 12;
}

/* Exact two-step Q31 scaling using unsigned |s| * (2*q):
 * t1.x = 2*q (even U32), t1.y = left shift, t1.z = right shift r, t1.w = (1<<r)>>1.
 * Step 1 rounds halfway products toward +inf: carry = (L > (s < 0 ? 2^31 : 2^31 - 1)).
 * Step 2 rounds |h| away from zero in U32 (max 3*2^30 - 1 < 2^32) and restores sign. */
static u32 *requant_scale_q31(u32 *p, u32 reg, u32 sign_reg, int right_only)
{
    enum { REQUANT_CMP = 0x31 };
    if (!right_only) p = vector(p, LSHIFT, S32, reg, reg, TEMP, 1, Y);
    p = vector(p, RSHIFT, S32, sign_reg, reg, IMMEDIATE, 31, 0);
    shader_instruction(p, ABS, S32, reg, 15);
    shader_source(p, 2, TEMP, reg, XYZW);
    p += 4;
    for (u32 lane = 0; lane < 4; ++lane)
        for (u32 i = 0; i < 2; ++i, p += 4) {
            shader_instruction(p, i ? MULHI : MULLO, U32, 3 + i, 1u << lane);
            shader_source(p, 0, TEMP, reg, lane * Y);
            shader_source(p, 1, TEMP, 1, X);
        }
    shader_instruction(p, ADD, S32, reg, 15);
    shader_source(p, 0, UNIFORM, LIMIT, Y);
    shader_source(p, 2, TEMP, sign_reg, XYZW);
    p[3] |= 1u << 22;
    shader_instruction(p + 4, REQUANT_CMP, U32, reg, 15);
    p[4] |= 1u << 6; /* GT */
    shader_source(p + 4, 0, TEMP, 3, XYZW);
    shader_source(p + 4, 1, TEMP, reg, XYZW);
    immediate(p + 4, 1);
    p = vector(p + 8, ADD, U32, 4, 4, TEMP, reg, XYZW);
    p = vector(p, ADD, U32, 4, 4, TEMP, 1, W);
    p = vector(p, RSHIFT, U32, 4, 4, TEMP, 1, Z);
    p = vector(p, XOR, S32, reg, 4, TEMP, sign_reg, XYZW);
    p = vector(p, ADD, S32, reg, reg, TEMP, sign_reg, XYZW);
    p[-1] |= 1u << 22;
    return p;
}

static u32 *pack_u8_lanes(u32 *p, u32 dst, u32 lo, u32 hi, u32 control)
{
    shader_instruction(p, DOT, U8, dst, 0);
    p[0] |= 23u << 27 | 3u << 13 | 1u << 11;
    p[1] = 1u << 21 | 9u << 6 | 8u;
    shader_source(p, 0, TEMP, lo, X);
    shader_source(p, 1, TEMP, hi, XYZW);
    shader_source(p, 2, CONTROL, control, XYZW);
    return p + 4;
}

/* Process eight horizontal pixels per thread when width > 4 (one 16-byte
 * LOAD S16 per window, one shared channel TABLE_LOAD and Q31 shift setup),
 * peel plane 0 for all paths, and pack all output bytes with one EVIS
 * saturating U8 lane pack and one masked image store. */
u32 shader_requant_bytes(u32 points, u32 rows, u32 channels, u32 depth, u32 windows,
                      int sign, int zero, u32 *code, u32 *state, int right_only)
{
    enum { UNPACK = 8, PACK = 9, UNROLL = 4 };
    int wide = points > 4;
    u32 cells = wide ? 8 : 4;
    u32 sign_reg = wide ? 6 : 5;
    memset(code, 0, REQUANT_PROGRAM_BYTES);
    u32 *p = skip_edge(code, 0, X, OUTPUT);
    if (!windows) {
        /* Variable plane counts. t1.w packs the first plane and count.
         * Keep the scales in t1.xyz and count down in t1.w. */
        p = requant_row(p);
        shader_instruction(p, RSHIFT, U32, 0, 8);
        shader_source(p, 0, TEMP, 1, W);
        immediate(p, 16);
        shader_instruction(p + 4, IMAD, U32, 0, 8);
        shader_source(p + 4, 0, TEMP, 0, W);
        shader_source(p + 4, 1, UNIFORM, INPUT + 1, X);
        shader_source(p + 4, 2, UNIFORM, INPUT, X);
        shader_instruction(p + 8, AND, U32, 1, 8);
        shader_source(p + 8, 0, TEMP, 1, W);
        shader_source(p + 8, 2, IMMEDIATE, 0x1ff, 0x7f);
        p[11] |= 4u << 25;
        p += 12;
    } else if (windows == 1) {
        plane(p, INPUT, 0);
        p = requant_row(p + 4);
    } else {
        shader_instruction(p, MULLO, U32, 1, 1);
        shader_source(p, 0, TEMP, 0, Z);
        shader_source(p, 1, UNIFORM, STEP, W);
        shader_instruction(p + 4, IMAD, U32, 0, 8);
        shader_source(p + 4, 0, TEMP, 1, X);
        shader_source(p + 4, 1, UNIFORM, INPUT + 1, X);
        shader_source(p + 4, 2, UNIFORM, INPUT, X);
        p = requant_row(p + 8);
    }
    /* Every valid channel has at least one plane. Peel plane 0 directly
     * into t2 (and t5 when wide) without zero-initializing accumulators. */
    u32 raw0 = wide ? 5 : 2;
    p = load_i16(p, raw0, cells);
    if (!wide) {
        p = unpack_i16(p, 2, raw0, 0x50, UNPACK);
    } else {
        shader_instruction(p, LSHIFT, U32, 2, 15);
        shader_source(p, 0, TEMP, raw0, 0x50);
        shader_source(p, 2, UNIFORM, UNPACK, XYZW);
        shader_instruction(p + 4, LSHIFT, U32, 5, 15);
        shader_source(p + 4, 0, TEMP, raw0, 0xfa);
        shader_source(p + 4, 2, UNIFORM, UNPACK, XYZW);
        p = vector(p + 8, RSHIFT, S32, 2, 2, IMMEDIATE, 16, 0);
        p = vector(p, RSHIFT, S32, 5, 5, IMMEDIATE, 16, 0);
    }
    if (windows && windows <= UNROLL) {
        for (u32 w = 1; w < windows; ++w) {
            p = advance_plane(p);
            p = add_plane(p, wide, UNPACK);
        }
    } else if (!windows) {
        /* Skip loop and plane advance completely on single-plane channels. */
        u32 *done = p;
        shader_instruction(p, BRANCH, U32, UINT32_MAX, 0);
        p[0] |= 5u << 6; /* EQ */
        shader_source(p, 0, TEMP, 1, W);
        shader_source(p, 1, UNIFORM, STEP, Y);
        p += 4;
        u32 loop = (p - code) / 4;
        p = advance_plane(p);
        p = add_plane(p, wide, UNPACK);
        shader_instruction(p, ADD, U32, 1, 8);
        shader_source(p, 0, TEMP, 1, W);
        shader_source(p, 2, UNIFORM, STEP, Y);
        p[3] |= 1u << 22;
        shader_instruction(p + 4, BRANCH, U32, UINT32_MAX, 0);
        p[4] |= 1u << 6; /* GT */
        shader_source(p + 4, 0, TEMP, 1, W);
        shader_source(p + 4, 1, UNIFORM, STEP, Y);
        p[7] |= loop << 7;
        p += 8;
        done[3] |= ((p - code) / 4) << 7;
    } else {
        /* Uniform B > 4: sum remaining B - 1 planes using sign_reg.x as counter. */
        shader_instruction(p, MOV, U32, sign_reg, 1);
        immediate(p, 1);
        p += 4;
        u32 loop = (p - code) / 4;
        p = advance_plane(p);
        p = add_plane(p, wide, UNPACK);
        shader_instruction(p, ADD, U32, sign_reg, 1);
        shader_source(p, 0, TEMP, sign_reg, X);
        immediate(p, 1);
        shader_instruction(p + 4, BRANCH, U32, UINT32_MAX, 0);
        p[4] |= 2u << 6; /* LT */
        shader_source(p + 4, 0, TEMP, sign_reg, X);
        shader_source(p + 4, 1, UNIFORM, STEP, W);
        p[7] |= loop << 7;
        p += 8;
    }
    p = vector(p, ADD, S32, 2, 2, TEMP, 1, Z);
    if (wide) p = vector(p, ADD, S32, 5, 5, TEMP, 1, Z);
    /* Double q in t1.x once and prepare t1.yzw = (left, right, half) once. */
    shader_instruction(p, LSHIFT, U32, 1, 1);
    shader_source(p, 0, TEMP, 1, X);
    immediate(p, 1);
    shader_instruction(p + 4, ADD, S32, 1, 4);
    shader_source(p + 4, 0, UNIFORM, STEP, Z);
    shader_source(p + 4, 2, TEMP, 1, Y);
    p[7] |= 1u << 22;
    p += 8;
    if (!right_only) {
        shader_instruction(p, CLAMP, S32, 1, 6);
        p[1] |= 1u << 10;
        shader_source(p, 0, TEMP, 1, XYZW);
        shader_source(p, 1, UNIFORM, STEP, X);
        p += 4;
    }
    shader_instruction(p, LSHIFT, U32, 1, 8);
    shader_source(p, 0, UNIFORM, STEP, Y);
    shader_source(p, 2, TEMP, 1, Z);
    shader_instruction(p + 4, RSHIFT, U32, 1, 8);
    shader_source(p + 4, 0, TEMP, 1, W);
    immediate(p + 4, 1);
    p = requant_scale_q31(p + 8, 2, sign_reg, right_only);
    if (wide) p = requant_scale_q31(p, 5, sign_reg, right_only);
    int low = sign ? -128 : 0;
    if (zero != low) {
        p = vector(p, ADDSAT, S32, 2, 2, UNIFORM, LIMIT, Z);
        if (wide) p = vector(p, ADDSAT, S32, 5, 5, UNIFORM, LIMIT, Z);
    }
    p = pack_u8_lanes(p, 2, 2, wide ? 5 : 2, PACK);
    if (sign) {
        shader_instruction(p, XOR, S32, 2, wide ? 3 : 1);
        shader_source(p, 0, TEMP, 2, XYZW);
        shader_source(p, 2, UNIFORM, LIMIT, X);
        p += 4;
    }
    plane(p, OUTPUT, 0);
    shader_instruction(p + 4, STORE, U8, UINT32_MAX, 0);
    p[4] |= (cells - 1u) << 27 | 1u << 11;
    shader_source(p + 4, 0, UNIFORM, OUTPUT, XYZW);
    shader_source(p + 4, 1, TEMP, 0, XYWW);
    shader_source(p + 4, 2, TEMP, 2, XYZW);
    p += 8;
    u32 instructions = (p - code) / 4;
    if (instructions > REQUANT_PROGRAM_BYTES / 16) return 0;
    code[3] |= instructions << 7;

    p = shader_prologue(state);
    u32 in_desc[] = {0, 2 * points, rows << 16 | points,
                     0x444040f1u | (rows > 1 || depth > 1 ? 0x1000u : 0u),
                     2 * points * rows, depth, 0x10d810b0u, 0};
    p = shader_uniform(p, INPUT * 4, in_desc);
    p = shader_uniform(p, INPUT * 4 + 4, in_desc + 4);
    p = dot_image(p, TABLE, 16, channels, 1);
    p = dot_image(p, OUTPUT, points, rows, channels);
    p = shader_uniform(p, LIMIT * 4, (u32[]){0x80808080u, 0x7fffffffu, (u32)(zero - low), 0});
    p = shader_uniform(p, STEP * 4, (u32[]){31, 1, 0, windows == 1 ? 0 : windows});
    p = shader_uniform(p, UNPACK * 4, (u32[]){16, 0, 16, 0});
    u32 pack_map[16] = {0};
    for (u32 lane = 0; lane < 8; ++lane) {
        pack_map[0] |= 3u << (4 * lane);
        pack_map[1] |= (lane / 4) << (4 * lane);
        pack_map[2 + lane / 4] |= (lane % 4) << (8 * (lane % 4));
    }
    pack_map[7] = 0x2400;
    for (u32 i = 0; i < 16; i += 4) p = shader_uniform(p, PACK * 4 + i, pack_map + i);
    /* Keep the loop trip count uniform within a workgroup. */
    u32 y = shader_group(rows), z = windows ? shader_group(channels) : 1, step = 4 * cells;
    shader_dispatch_group(shader_setup(p), instructions, sign_reg + 1, cells, y, z,
                          (points + step - 1) / step, rows / y, channels / z);
    return instructions * 16;
}

static void dw_load(u32 *p, u32 dst, u32 addr, u32 coords, u32 bytes)
{
    shader_instruction(p, LOAD, U8, dst, 0);
    p[0] |= (bytes - 1) << 27;
    shader_source(p, 0, UNIFORM, INPUT, XYZW);
    shader_source(p, 1, TEMP, addr, coords);
    immediate(p, 0);
}

static u32 *dw3_branch_ne(u32 *p, u32 reg, u32 slot, u32 lane)
{
    shader_instruction(p, BRANCH, U32, UINT32_MAX, 0);
    p[0] |= 6u << 6; /* NE */
    shader_source(p, 0, TEMP, reg, X);
    shader_source(p, 1, UNIFORM, slot, lane);
    return p + 4;
}

static u32 *dw3_shift_byte(u32 *p, u32 hi, u32 lo, u32 scratch)
{
    p = vector(p, LSHIFT, U32, hi, hi, IMMEDIATE, 8, 0);
    p = vector(p, RSHIFT, U32, scratch, lo, IMMEDIATE, 24, 0);
    return vector(p, OR, U32, hi, hi, TEMP, scratch, XYZW);
}

static u32 *dw3_splice(u32 *p, u32 dst, u32 lo, u32 hi, u32 tmp)
{
    p = vector(p, RSHIFT, U32, dst, lo, IMMEDIATE, 16, 0);
    p = vector(p, LSHIFT, U32, tmp, hi, IMMEDIATE, 16, 0);
    return vector(p, OR, U32, dst, dst, TEMP, tmp, XYZW);
}

/* One thread fetches a single contiguous span per tap row (6 or 10 bytes at
 * stride 1 for 4 or 8 outputs, 9 bytes at stride 2 for 4 outputs) with all
 * five loads issued before transposing into row-parallel vectors A, B[, C].
 * Left and right horizontal padding run only on the first/last row threads. */
u32 shader_dw3(struct npu_dw_i8 s, int input_zero, int output_zero, u32 *code, u32 *state, int right_only)
{
    enum { ADDR = 3, A = 7, B = 8, C = 9 };
    int wide = s.stride == 1 && s.ow > 4;
    u32 lanes = wide ? 8 : 4;
    u32 span = (lanes - 1) * s.stride + 3;
    int need_c = span > 8;
    int need_bot = (s.oh - 1) * s.stride + 2 >= s.h + s.top;
    int need_right = (s.ow - 1) * s.stride + 3 > s.w + s.left;
    u32 last_x = ((s.ow - 1) / lanes) * lanes;
    u32 r_idx = need_right ? s.w + s.left - last_x * s.stride : 0;
    u32 pad_byte = (uint8_t)input_zero;

    memset(code, 0, DW3_PROGRAM_BYTES);
    /* Skip whole surplus threads before loading any rows. */
    u32 *p = skip_edge(code, 0, X, OUTPUT);
    plane(p, INPUT, ADDR);
    p += 4;
    if (s.stride == 2) {
        shader_instruction(p, LSHIFT, S32, ADDR, 3);
        shader_source(p, 0, TEMP, 0, XYZW);
        immediate(p, 1);
        p += 4;
    }
    u32 src_xy = s.stride == 2 ? ADDR : 0;
    /* Initialize both coordinates, then subtract the row and column halos.
     * For equal offsets a single vector add suffices. */
    if (s.left == s.top) {
        if (s.stride == 1 || s.left) {
            shader_instruction(p, ADD, S32, ADDR, 3);
            shader_source(p, 0, TEMP, src_xy, XYZW);
            shader_source(p, 2, UNIFORM, LANES, X);
            p += 4;
        }
    } else {
        for (u32 axis = 0; axis < 2; ++axis, p += 4) {
            shader_instruction(p, ADD, S32, ADDR, 1u << axis);
            shader_source(p, 0, TEMP, src_xy, XYZW);
            shader_source(p, 2, UNIFORM, axis ? STEP : LANES, axis ? W : X);
        }
    }
    if (s.left) {
        /* Clamp x = -1 on thread 0 to 0 so all row loads start in bounds. */
        shader_instruction(p, CLAMP, S32, ADDR, 1);
        p[1] |= 1u << 10;
        shader_source(p, 0, TEMP, ADDR, X);
        shader_source(p, 1, UNIFORM, INPUT, Y);
        p += 4;
    }

    /* Issue weight (t6) and Q31 trailer (t1) fetches ahead of row loads. */
    shader_instruction(p, MOV, S32, 1, 2);
    shader_source(p, 2, TEMP, 0, Z);
    shader_instruction(p + 4, MOV, S32, 1, 4);
    immediate(p + 4, 0);
    dot_load(p + 8, 6, 4, 16);
    shader_instruction(p + 12, MOV, S32, 1, 4);
    immediate(p + 12, 16);
    dot_load(p + 16, 1, 4, 16);
    p += 20;

    /* Issue all three row loads into distinct registers (t7, t2, t5) before
     * transposing so memory latency overlaps across rows and table reads. */
    const u32 row_reg[3] = {A, 2, 5};
    u32 row_mask = need_c ? 7u : 3u;
    for (u32 row = 0; row < 3; ++row) {
        u32 *skip = NULL;
        if ((row == 0 && s.top) || (row == 2 && need_bot)) {
            shader_instruction(p, MOV, U32, row_reg[row], row_mask);
            shader_source(p, 2, UNIFORM, STRIDE, Z);
            skip = p + 4;
            p = skip_edge(p + 4, ADDR, Y, STRIDE);
        }
        dw_load(p, row_reg[row], ADDR, XYWW, span);
        p += 4;
        if (skip) skip[3] |= ((p - code) / 4) << 7;
        if (row < 2) {
            shader_instruction(p, ADD, S32, ADDR, 2);
            shader_source(p, 0, TEMP, ADDR, Y);
            immediate(p, 1);
            p += 4;
        }
    }

    /* Transpose 3 rows x {2,3} words into row-parallel A, B[, C].xyz. */
    shader_instruction(p, MOV, U32, B, 1);
    shader_source(p, 2, TEMP, A, Y);
    p += 4;
    if (need_c) {
        shader_instruction(p, MOV, U32, C, 1);
        shader_source(p, 2, TEMP, A, Z);
        p += 4;
    }
    for (u32 row = 1; row < 3; ++row) {
        u32 mask = 1u << row, src = row_reg[row];
        shader_instruction(p, MOV, U32, A, mask);
        shader_source(p, 2, TEMP, src, X);
        shader_instruction(p + 4, MOV, U32, B, mask);
        shader_source(p + 4, 2, TEMP, src, Y);
        p += 8;
        if (need_c) {
            shader_instruction(p, MOV, U32, C, mask);
            shader_source(p, 2, TEMP, src, Z);
            p += 4;
        }
    }

    /* Horizontal padding touches only thread 0 (left) and last_x (right). */
    if (s.left) {
        u32 *skip_left = p;
        p = dw3_branch_ne(p, 0, STEP, Z);
        if (need_c) p = dw3_shift_byte(p, C, B, 4);
        p = dw3_shift_byte(p, B, A, 4);
        p = vector(p, LSHIFT, U32, A, A, IMMEDIATE, 8, 0);
        if (pad_byte) p = vector(p, OR, U32, A, A, UNIFORM, STRIDE, X);
        skip_left[3] |= ((p - code) / 4) << 7;
    }
    if (need_right) {
        u32 r_reg = r_idx / 4 == 0 ? A : r_idx / 4 == 1 ? B : C;
        u32 *skip_right = p;
        p = dw3_branch_ne(p, 0, LANES, Z);
        p = vector(p, AND, U32, r_reg, r_reg, UNIFORM, STRIDE, W);
        if (pad_byte) p = vector(p, OR, U32, r_reg, r_reg, UNIFORM, LANES, W);
        skip_right[3] |= ((p - code) / 4) << 7;
    }

    /* Extract 3x3 windows across all three rows and accumulate DP16 dots. */
    if (s.stride == 1) {
        for (u32 half = 0; half <= (u32)wide; ++half) {
            u32 dst = half ? 5 : 2, lo = half ? B : A, hi = half ? C : B;
            dot_lane(p, dst, 6, 0, lo, MAP);
            p = vector(p + 4, RSHIFT, U32, 4, lo, IMMEDIATE, 8, 0);
            dot_lane(p, dst, 6, 1, 4, MAP);
            p = dw3_splice(p + 4, 4, lo, hi, 3);
            dot_lane(p, dst, 6, 2, 4, MAP);
            p = vector(p + 4, RSHIFT, U32, 4, 4, IMMEDIATE, 8, 0);
            dot_lane(p, dst, 6, 3, 4, MAP);
            p += 4;
        }
    } else {
        dot_lane(p, 2, 6, 0, A, MAP);
        p = dw3_splice(p + 4, 4, A, B, 3);
        dot_lane(p, 2, 6, 1, 4, MAP);
        dot_lane(p + 4, 2, 6, 2, B, MAP);
        p = dw3_splice(p + 8, 4, B, C, 3);
        dot_lane(p, 2, 6, 3, 4, MAP);
        p += 4;
    }

    /* Add channel bias before shader_scale_q31 overwrites t1.y (left shift). */
    p = vector(p, ADD, S32, 2, 2, TEMP, 1, Y);
    if (wide) p = vector(p, ADD, S32, 5, 5, TEMP, 1, Y);
    p = shader_scale_q31(p, 1, right_only);
    p = shader_pack_i8(p, 2, !s.unsigned_output);
    if (wide) {
        p = scale_q31_reg(p, 5, TEMP, 1, right_only);
        p = shader_pack_i8(p, 5, !s.unsigned_output);
    }
    plane(p, OUTPUT, 0);
    p = store_u8_reg(p + 4, 2);
    u32 *tail = NULL;
    if (wide) {
        shader_instruction(p, ADD, S32, 0, 1);
        shader_source(p, 0, TEMP, 0, X);
        immediate(p, 4);
        p += 4;
        /* A partial 8-pixel group may have no second vector to store. */
        if (s.ow % 8 && s.ow % 8 <= 4) {
            tail = p;
            p = skip_edge(p, 0, X, OUTPUT);
        }
        p = store_u8_reg(p, 5);
    }

    u32 instructions = (p - code) / 4;
    if (instructions > DW3_PROGRAM_BYTES / 16) return 0;
    code[3] |= instructions << 7;
    if (tail) tail[3] |= instructions << 7;

    p = dot_image(shader_prologue(state), INPUT, s.w, s.h, s.c);
    p = dot_image(p, TABLE, 32, s.c, 1);
    p = dot_image(p, OUTPUT, s.ow, s.oh, s.c);
    p = dot_params(p, !s.unsigned_output, output_zero, -s.top);
    u32 pad = pad_byte * 0x01010101u;
    u32 r_shift = (r_idx % 4) * 8;
    p = shader_uniform(p, 4 * STRIDE, (u32[]){pad_byte, s.h, pad, ~(0xffu << r_shift)});
    p = shader_uniform(p, 4 * LANES, (u32[]){-s.left, s.stride - s.left, last_x, pad_byte << r_shift});
    u32 y = shader_group(s.oh), z = shader_group(s.c), step = 4 * lanes;
    shader_dispatch_group(shader_setup(p), instructions, need_c ? 10 : 9, lanes, y, z,
                          (s.ow + step - 1) / step, s.oh / y, s.c / z);
    return instructions * 16;
}

/* Align two 64-bit row spans packed in reg (.xy = even row, .zw = odd row)
 * loaded in-bounds at c = clamp(x, 0, max(w-8, 0)) to desired column x = c + d.
 * Interior threads with w >= 8 skip all shift/mask work via a single branch. */
static u32 *dw5_align_span(u32 *p, u32 *code, u32 reg, u32 tmp, u32 dreg, u32 d_sw,
                           u32 shL, u32 shR, u32 r_sw, u32 r31_sw, u32 stride_slot,
                           u32 w, int input_zero, int need_left, int need_right, int need_swap)
{
    if (!need_left && !need_right && w >= 8) return p;
    u32 *skip = NULL;
    if (w >= 8) {
        skip = p;
        shader_instruction(p, BRANCH, U32, UINT32_MAX, 0);
        p[0] |= 5u << 6; /* EQ */
        shader_source(p, 0, TEMP, dreg, d_sw);
        shader_source(p, 1, UNIFORM, STEP, Z);
        p += 4;
    }
    if (input_zero) p = vector(p, XOR, U32, reg, reg, UNIFORM, stride_slot, Z);
    if (w < 8) {
        if (w <= 3) {
            shader_instruction(p, AND, U32, reg, 5);
            shader_source(p, 0, TEMP, reg, XYZW);
            shader_source(p, 2, UNIFORM, stride_slot, W);
            shader_instruction(p + 4, MOV, U32, reg, 10);
            shader_source(p + 4, 2, UNIFORM, STEP, Z);
            p += 8;
        } else if (w == 4) {
            shader_instruction(p, MOV, U32, reg, 10);
            shader_source(p, 2, UNIFORM, STEP, Z);
            p += 4;
        } else {
            shader_instruction(p, AND, U32, reg, 10);
            shader_source(p, 0, TEMP, reg, XYZW);
            shader_source(p, 2, UNIFORM, stride_slot, W);
            p += 4;
        }
    }
    if (need_left) {
        /* 64-bit left shift by L in {0, 8, 16}: (lo >> 1) >> (31 - L) is 0 when L == 0. */
        shader_instruction(p, RSHIFT, U32, tmp, 10);
        shader_source(p, 0, TEMP, reg, 0xa0); /* xxzz */
        immediate(p, 1);
        shader_instruction(p + 4, RSHIFT, U32, tmp, 10);
        shader_source(p + 4, 0, TEMP, tmp, XYZW);
        shader_source(p + 4, 2, TEMP, shL, Y);
        shader_instruction(p + 8, LSHIFT, U32, reg, 15);
        shader_source(p + 8, 0, TEMP, reg, XYZW);
        shader_source(p + 8, 2, TEMP, shL, X);
        shader_instruction(p + 12, OR, U32, reg, 10);
        shader_source(p + 12, 0, TEMP, reg, XYZW);
        shader_source(p + 12, 2, TEMP, tmp, XYZW);
        p += 16;
    }
    if (need_right) {
        if (need_swap) {
            /* Signed d >= 4 shifts by 32 bits before the low (d & 3)*8 right shift. */
            shader_instruction(p, MOV, S32, reg, 5);
            p[0] |= 3u << 6; /* GE */
            shader_source(p, 0, TEMP, dreg, d_sw);
            shader_source(p, 1, TEMP, dreg, W);
            shader_source(p, 2, TEMP, reg, 0xf5); /* yyww */
            shader_instruction(p + 4, MOV, S32, reg, 10);
            p[4] |= 3u << 6; /* GE */
            shader_source(p + 4, 0, TEMP, dreg, d_sw);
            shader_source(p + 4, 1, TEMP, dreg, W);
            shader_source(p + 4, 2, UNIFORM, STEP, Z);
            p += 8;
        }
        /* 64-bit right shift by R in {0, 8, 16, 24}: (hi << 1) << (31 - R) is 0 when R == 0. */
        shader_instruction(p, LSHIFT, U32, tmp, 5);
        shader_source(p, 0, TEMP, reg, 0xf5); /* yyww */
        immediate(p, 1);
        shader_instruction(p + 4, LSHIFT, U32, tmp, 5);
        shader_source(p + 4, 0, TEMP, tmp, XYZW);
        shader_source(p + 4, 2, TEMP, shR, r31_sw);
        shader_instruction(p + 8, RSHIFT, U32, reg, 15);
        shader_source(p + 8, 0, TEMP, reg, XYZW);
        shader_source(p + 8, 2, TEMP, shR, r_sw);
        shader_instruction(p + 12, OR, U32, reg, 5);
        shader_source(p + 12, 0, TEMP, reg, XYZW);
        shader_source(p + 12, 2, TEMP, tmp, XYZW);
        p += 16;
    }
    if (input_zero) p = vector(p, XOR, U32, reg, reg, UNIFORM, stride_slot, Z);
    if (skip) skip[3] |= ((p - code) / 4) << 7;
    return p;
}

/* 5x5 signed depthwise convolution in three DP16 groups: rows (0,1),
 * (2,3) and (4,zeros). Unpadded inputs keep the direct fast path.
 * Padded inputs guard edge-capable rows vertically and clamp horizontal
 * 8-byte (or full-row when w < 8) in-bounds loads, aligning only edge spans. */
u32 shader_dw5(struct npu_dw_i8 s, int input_zero, int output_zero, u32 *code, u32 *state, int right_only)
{
    enum { DW5_STRIDE = 24, DW5_LANES = 25 };
    int pad_x = s.left != 0 || (s.ow - 1) * s.stride + 5 > s.w + s.left;
    int pad_y = s.top != 0 || (s.oh - 1) * s.stride + 5 > s.h + s.top;
    int padded = pad_x || pad_y;
    u32 program_bytes = dw5_program_bytes(s);
    u32 prod = s.stride == 1 ? 3 : 4, weight = prod + 1, addr = prod + 2, acc = prod + 3;
    u32 c_max = s.w > 8 ? s.w - 8 : 0;
    u32 bytes = pad_x ? (s.w < 8 ? s.w : 8) : (s.stride == 1 ? 8 : 7);

    int max_t0x = (int)((s.ow - 1) & ~3u);
    int max_d0 = pad_x ? max_t0x * (int)s.stride - (int)s.left - (int)c_max : 0;
    int max_d1 = (pad_x && s.stride == 2 && s.ow >= 3)
                 ? (int)((s.ow - 3) & ~3u) * 2 + 4 - (int)s.left - (int)c_max : 0;
    int need_left = pad_x && s.left != 0;
    int need_right_0 = pad_x && max_d0 > 0;
    int need_right_1 = pad_x && max_d1 > 0;
    int need_swap_0 = pad_x && max_d0 >= 4;
    int need_swap_1 = pad_x && max_d1 >= 4;

    u32 next_reg = acc + 1;
    u32 dreg = pad_x ? next_reg++ : 0;
    u32 shL = need_left ? next_reg++ : 0;
    u32 shR = (need_right_0 || need_right_1) ? next_reg++ : 0;

    memset(code, 0, program_bytes);
    /* Skip whole surplus threads before issuing any input loads. */
    u32 *p = skip_edge(code, 0, X, OUTPUT);
    plane(p, INPUT, addr);
    p += 4;
    if (!pad_x) {
        if (s.stride == 1) {
            shader_instruction(p, MOV, S32, addr, 3);
            shader_source(p, 2, TEMP, 0, XYZW);
            shader_instruction(p + 4, MOV, S32, 1, 2);
            shader_source(p + 4, 2, TEMP, 0, Z);
            p += 8;
        } else {
            shader_instruction(p, LSHIFT, S32, addr, 3);
            shader_source(p, 0, TEMP, 0, XYZW);
            immediate(p, 1);
            shader_instruction(p + 4, ADD, S32, addr, 4);
            shader_source(p + 4, 0, TEMP, addr, X);
            immediate(p + 4, 4);
            shader_instruction(p + 8, CLAMP, S32, addr, 4);
            p[9] |= 1u << 10;
            shader_source(p + 8, 0, TEMP, addr, Z);
            shader_source(p + 8, 1, UNIFORM, DW5_STRIDE, X);
            p += 12;
        }
        if (s.top) {
            shader_instruction(p, ADD, S32, addr, 2);
            shader_source(p, 0, TEMP, addr, Y);
            shader_source(p, 2, UNIFORM, STEP, W);
            p += 4;
        }
    } else {
        /* Form desired row y in addr.y and desired columns (x0, x1) in prod.xz. */
        if (s.stride == 1) {
            shader_instruction(p, MOV, S32, addr, 2);
            shader_source(p, 2, TEMP, 0, XYZW);
            shader_instruction(p + 4, MOV, S32, 1, 2);
            shader_source(p + 4, 2, TEMP, 0, Z);
            shader_instruction(p + 8, ADD, S32, prod, 1);
            shader_source(p + 8, 0, TEMP, 0, X);
            shader_source(p + 8, 2, UNIFORM, DW5_LANES, X);
            p += 12;
        } else {
            shader_instruction(p, LSHIFT, S32, addr, 3);
            shader_source(p, 0, TEMP, 0, XYZW);
            immediate(p, 1);
            shader_instruction(p + 4, ADD, S32, prod, 1);
            shader_source(p + 4, 0, TEMP, addr, X);
            shader_source(p + 4, 2, UNIFORM, DW5_LANES, X);
            shader_instruction(p + 8, ADD, S32, prod, 4);
            shader_source(p + 8, 0, TEMP, prod, X);
            immediate(p + 8, 4);
            p += 12;
        }
        if (s.top) {
            shader_instruction(p, ADD, S32, addr, 2);
            shader_source(p, 0, TEMP, addr, Y);
            shader_source(p, 2, UNIFORM, STEP, W);
            p += 4;
        }
        u32 xmask = s.stride == 1 ? 1 : 5;
        shader_instruction(p, CLAMP, S32, addr, xmask);
        p[1] |= 1u << 10;
        shader_source(p, 0, TEMP, prod, XYZW);
        shader_source(p, 1, UNIFORM, DW5_STRIDE, X);
        shader_instruction(p + 4, ADD, S32, dreg, xmask);
        shader_source(p + 4, 0, TEMP, prod, XYZW);
        shader_source(p + 4, 2, TEMP, addr, XYZW);
        p[7] |= 1u << 22;
        p += 8;
        if (need_swap_0 || need_swap_1) {
            shader_instruction(p, MOV, S32, dreg, 8);
            immediate(p, 4);
            p += 4;
        }
        if (need_left) {
            shader_instruction(p, ADD, S32, prod, 1);
            shader_source(p, 0, UNIFORM, STEP, Z);
            shader_source(p, 2, TEMP, dreg, X);
            p[3] |= 1u << 22;
            shader_instruction(p + 4, CLAMP, S32, prod, 1);
            p[5] |= 1u << 10;
            shader_source(p + 4, 0, TEMP, prod, X);
            shader_source(p + 4, 1, UNIFORM, STEP, X);
            shader_instruction(p + 8, LSHIFT, U32, shL, 1);
            shader_source(p + 8, 0, TEMP, prod, X);
            immediate(p + 8, 3);
            shader_instruction(p + 12, ADD, S32, shL, 2);
            shader_source(p + 12, 0, UNIFORM, STEP, X);
            shader_source(p + 12, 2, TEMP, shL, X);
            p[15] |= 1u << 22;
            p += 16;
        }
        if (need_right_0 || need_right_1) {
            u32 rmask = (need_right_0 ? 1u : 0u) | (need_right_1 ? 4u : 0u);
            shader_instruction(p, CLAMP, S32, prod, rmask);
            p[1] |= 1u << 10;
            shader_source(p, 0, TEMP, dreg, XYZW);
            shader_source(p, 1, UNIFORM, STEP, X);
            shader_instruction(p + 4, AND, U32, prod, rmask);
            shader_source(p + 4, 0, TEMP, prod, XYZW);
            immediate(p + 4, 3);
            shader_instruction(p + 8, LSHIFT, U32, shR, rmask);
            shader_source(p + 8, 0, TEMP, prod, XYZW);
            immediate(p + 8, 3);
            shader_instruction(p + 12, ADD, S32, shR, rmask << 1);
            shader_source(p + 12, 0, UNIFORM, STEP, X);
            shader_source(p + 12, 2, TEMP, shR, 0xa0); /* xxzz */
            p[15] |= 1u << 22;
            p += 16;
        }
    }

    for (u32 g = 0; g < 3; ++g) {
        u32 row_e = 2 * g;
        int e_pad = row_e < s.top || (s.oh - 1) * s.stride + row_e >= s.h + s.top;
        u32 *e_skip = NULL;
        if (e_pad) {
            shader_instruction(p, MOV, U32, 2, 3);
            shader_source(p, 2, UNIFORM, DW5_STRIDE, Z);
            p += 4;
            if (s.stride == 2) {
                shader_instruction(p, MOV, U32, 3, 3);
                shader_source(p, 2, UNIFORM, DW5_STRIDE, Z);
                p += 4;
            }
            e_skip = p;
            p = skip_edge(p, addr, Y, DW5_STRIDE);
        }
        /* Even row of the group (rows 0, 2, 4) into .xy. */
        dw_load(p, 2, addr, XYWW, bytes);
        p += 4;
        if (s.stride == 2) {
            dw_load(p, 3, addr, 0xf6, bytes);
            p += 4;
        }
        if (e_skip) e_skip[3] |= ((p - code) / 4) << 7;
        if (s.stride == 2) {
            shader_instruction(p, MOV, S32, 1, 2);
            shader_source(p, 2, TEMP, 0, Z);
            p += 4;
        }
        /* Issue the 16-byte weight fetch early to overlap with input loads. */
        shader_instruction(p, MOV, S32, 1, 4);
        immediate(p, 16 * g);
        dot_load(p + 4, weight, 4, 16);
        p += 8;

        if (g < 2) {
            u32 row_o = row_e + 1;
            int o_pad = row_o < s.top || (s.oh - 1) * s.stride + row_o >= s.h + s.top;
            shader_instruction(p, ADD, S32, addr, 2);
            shader_source(p, 0, TEMP, addr, Y);
            immediate(p, 1);
            p += 4;
            u32 *o_skip = NULL;
            if (o_pad) {
                shader_instruction(p, MOV, U32, 2, 12);
                shader_source(p, 2, UNIFORM, DW5_STRIDE, Z);
                p += 4;
                if (s.stride == 2) {
                    shader_instruction(p, MOV, U32, 3, 12);
                    shader_source(p, 2, UNIFORM, DW5_STRIDE, Z);
                    p += 4;
                }
                o_skip = p;
                p = skip_edge(p, addr, Y, DW5_STRIDE);
            }
            /* Odd row of the group (rows 1, 3), packed into .zw. */
            if (s.stride == 1) {
                dw_load(p, 3, addr, XYWW, bytes);
                shader_instruction(p + 4, MOV, U32, 2, 12);
                shader_source(p + 4, 2, TEMP, 3, 0x44); /* xyxy */
                p += 8;
            } else {
                dw_load(p, 4, addr, XYWW, bytes);
                dw_load(p + 4, 1, addr, 0xf6, bytes);
                shader_instruction(p + 8, MOV, U32, 2, 12);
                shader_source(p + 8, 2, TEMP, 4, 0x44);
                shader_instruction(p + 12, MOV, U32, 3, 12);
                shader_source(p + 12, 2, TEMP, 1, 0x44);
                p += 16;
            }
            if (o_skip) o_skip[3] |= ((p - code) / 4) << 7;
            shader_instruction(p, ADD, S32, addr, 2);
            shader_source(p, 0, TEMP, addr, Y);
            immediate(p, 1);
            p += 4;
        }

        if (pad_x) {
            p = dw5_align_span(p, code, 2, prod, dreg, X, shL, shR, X, Y,
                               DW5_STRIDE, s.w, input_zero, need_left, need_right_0, need_swap_0);
            if (s.stride == 2 && s.ow >= 3)
                p = dw5_align_span(p, code, 3, prod, dreg, Z, 0, shR, Z, W,
                                   DW5_STRIDE, s.w, input_zero, 0, need_right_1, need_swap_1);
        }

        u32 dst = g ? prod : acc;
        for (u32 i = 0; i < 4; ++i, p += 4)
            dot_lane(p, dst, weight, i, s.stride == 2 && i >= 2 ? 3 : 2, MAP + 4*i);
        if (g) p = vector(p, ADD, S32, acc, acc, TEMP, prod, XYZW);
    }

    shader_instruction(p, MOV, S32, 1, 4);
    immediate(p, 48);
    dot_load(p + 4, 1, 4, 16);
    p = dot_store(p + 8, acc, 1, right_only);

    u32 instructions = (p - code) / 4;
    if (instructions > program_bytes / 16) return 0;
    code[3] |= instructions << 7;

    p = dot_image(shader_prologue(state), INPUT, s.w, s.h, s.c);
    p = dot_image(p, TABLE, 64, s.c, 1);
    p = dot_image(p, OUTPUT, s.ow, s.oh, s.c);
    int low = s.unsigned_output ? 0 : -128;
    p = shader_uniform(p, 4 * LIMIT, (u32[]){low, 255, output_zero - low, 0xc840});
    p = shader_uniform(p, 4 * STEP, (u32[]){31, 1, 0, (u32)-s.top});
    for (u32 i = 0; i < 4; ++i) {
        u32 m[16] = {0};
        dot_mapping(m, s.stride == 1 ? i : (i & 1u) * 2);
        for (u32 j = 0; j < 16; j += 4)
            p = shader_uniform(p, 4 * (MAP + 4 * i) + j, m + j);
    }
    u32 pad_word = padded ? (uint8_t)input_zero * 0x01010101u : 0;
    u32 narrow_mask = (pad_x && s.w < 8 && s.w != 4)
                      ? (1u << (8 * (s.w < 4 ? s.w : s.w - 4))) - 1u : 0;
    p = shader_uniform(p, 4 * DW5_STRIDE, (u32[]){pad_x ? c_max : s.w - 1, s.h, pad_word, narrow_mask});
    p = shader_uniform(p, 4 * DW5_LANES,
                       (u32[]){(u32)-s.left, (u32)(s.stride - s.left),
                               (u32)(2 * s.stride - s.left), (u32)(3 * s.stride - s.left)});
    u32 y = shader_group(s.oh), z = shader_group(s.c);
    shader_dispatch_group(shader_setup(p), instructions, next_reg, 4, y, z,
                          (s.ow + 15) / 16, s.oh / y, s.c / z);
    return instructions * 16;
}
