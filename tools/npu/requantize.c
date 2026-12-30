#include "requantize.h"
#include "npucc.h"
#include <string.h>

typedef uint32_t u32;
enum { ADD = 1, MOV = 9, BRANCH = 0x16, DOT = 0x45, SWIZZLE = 0x2b, LOAD = 0x34, STORE = 0x35, CLAMP = 0x36,
       ADDSAT = 0x3b, MULLO = 0x3c, MULHI = 0x40, IMAD = 0x4c, ABS = 0x57,
       LSHIFT = 0x59, RSHIFT = 0x5a, XOR = 0x5e, TABLE_LOAD = 0x79 };
enum { TEMP = 0, UNIFORM = 2, CONTROL = 4, IMMEDIATE = 7, S32 = 1, S8 = 2, U32 = 6, U8 = 7 };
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

static u32 *scale_q31(u32 *p, u32 group, u32 slot)
{
    p = vector(p, LSHIFT, S32, 2, 2, group, slot, Y);

    /* For signed product P = 2^32 H + L with unsigned L, the rounded
     * high product is 2H + (((L >> 30) + 1) >> 1). Ties round up.
     * Integer multiplies are scalar. The remaining ALU work is vector. */
    for (u32 lane = 0; lane < 4; ++lane)
        for (u32 i = 0; i < 2; ++i, p += 4) {
            shader_instruction(p, i ? MULHI : MULLO, S32, 3+i, 1u << lane);
            shader_source(p, 0, TEMP, 2, lane * Y);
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
    shader_instruction(p, ABS, S32, 2, 15);
    shader_source(p, 2, TEMP, 4, XYZW);
    p = vector(p + 4, ADD, U32, 2, 2, group, slot, W);
    p = vector(p, RSHIFT, U32, 2, 2, group, slot, Z);
    p = vector(p, XOR, S32, 2, 2, TEMP, 3, XYZW);
    p = vector(p, ADD, S32, 2, 2, TEMP, 3, XYZW);
    p[-1] |= 1u << 22;
    return p;
}

static u32 *shader_scale_q31(u32 *p, u32 step)
{
    /* t1.yzw = left shift, right shift r, floor(2^r / 2). */
    shader_instruction(p, ADD, S32, 1, 4);
    shader_source(p, 0, UNIFORM, step, Z);
    shader_source(p, 2, TEMP, 1, Y);
    p[3] |= 1u << 22;
    shader_instruction(p + 4, CLAMP, S32, 1, 6);
    p[5] |= 1u << 10;
    shader_source(p + 4, 0, TEMP, 1, XYZW);
    shader_source(p + 4, 1, UNIFORM, step, X);
    shader_instruction(p + 8, LSHIFT, U32, 1, 8);
    shader_source(p + 8, 0, UNIFORM, step, Y);
    shader_source(p + 8, 2, TEMP, 1, Z);
    shader_instruction(p + 12, RSHIFT, U32, 1, 8);
    shader_source(p + 12, 0, TEMP, 1, W);
    immediate(p + 12, 1);
    return scale_q31(p + 16, TEMP, 1);
}

static u32 *shader_pack_i8(u32 *p, u32 limit)
{
    /* Shift the activation range to [0, high-low] for CLAMP. */
    p = vector(p, ADDSAT, S32, 2, 2, UNIFORM, limit, Z);
    shader_instruction(p, CLAMP, S32, 2, 15);
    p[1] |= 1u << 10;
    shader_source(p, 0, TEMP, 2, XYZW);
    shader_source(p, 1, UNIFORM, limit, Y);
    p += 4;
    p = vector(p, ADD, S32, 2, 2, UNIFORM, limit, X);
    shader_instruction(p, SWIZZLE, U8, 2, 15);
    shader_source(p, 0, TEMP, 2, XYZW);
    shader_source(p, 1, UNIFORM, limit, W);
    immediate(p, 15);
    return p + 4;
}

static u32 *store_i8(u32 *p)
{
    p = shader_pack_i8(p, LIMIT);
    shader_instruction(p, STORE, U8, UINT32_MAX, 0);
    p[0] |= 3u << 27 | 1u << 11;
    shader_source(p, 0, UNIFORM, OUTPUT, XYZW);
    shader_source(p, 1, TEMP, 0, XYWW);
    shader_source(p, 2, TEMP, 2, XYZW);
    return p + 4;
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
        p = scale_q31(p, UNIFORM, ALIGN);
        p = vector(p, ADD, S32, 2, 2, TEMP, 1, XYZW);
    } else {
        for (u32 lane = 0; lane < 4; ++lane, p += 4) {
            shader_instruction(p, MULLO, S32, 2, 1u << lane);
            shader_source(p, 0, TEMP, 2, lane * Y);
            shader_source(p, 1, TEMP, 1, lane * Y);
        }
    }
    plane(p, OUTPUT, 0);
    p = scale_q31(p + 4, UNIFORM, RESULT);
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
 * m selects the identity pairing of the sixteen byte lanes. */
static void dot_mapping(u32 m[16])
{
    for (u32 i = 0; i < 16; ++i) {
        m[0] |= 1u << (2*i);
        m[4] |= 1u << (2*i);
        m[2+i/8] |= i << (4*(i%8));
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

static void dot_lane(u32 *p, u32 dst, u32 weight, u32 i)
{
    shader_instruction(p, DOT, S32, dst, 0);
    p[0] |= (16u+i) << 27 | i << 23;
    p[1] = S8 << 3 | S8 << 6;
    shader_source(p, 0, TEMP, 2+i, X);
    shader_source(p, 1, TEMP, weight, XYZW);
    shader_source(p, 2, CONTROL, MAP, XYZW);
}

static u32 *dot_products(u32 *p, u32 dst, u32 weight)
{
    for (u32 i = 0; i < 4; ++i, p += 4) dot_lane(p, dst, weight, i);
    return p;
}

static u32 *dot_store(u32 *p, u32 sum)
{
    p = vector(p, ADD, S32, 2, sum, TEMP, 1, Z);
    p = shader_scale_q31(p, STEP);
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
    dot_mapping(m);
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
        dot_lane(p, 5, 3, 0);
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
                     int sign, int wz, int zero, u32 *code, u32 *state)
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
        p = dot_store(p, sum+j);
    }
    u32 instructions = (p-code)/4;

    p = shader_prologue(state);
    for (u32 slot = INPUT; slot <= OUTPUT; slot += 2) {
        u32 width = slot == TABLE ? padded+16 : slot == INPUT ? k : points;
        u32 height = slot == TABLE ? outputs : slot == INPUT ? points : rows;
        u32 depth = slot == TABLE ? 1 : slot == INPUT ? rows*groups : outputs;
        p = dot_image(p, slot, width, height, depth);
    }
    p = dot_params(p, sign, zero, tail ? k-tail : padded);
    p = shader_uniform(p, 4*STRIDE, (u32[]){groups == 1 ? 0 : points*rows*k, points-(partial ? 1 : 4),
                                            sign ? 0 : 0x80808080u, (uint8_t)wz * 0x01010101u});
    p = shader_uniform(p, 4*LANES, (u32[]){0, 1, 2, 3});
    u32 y = shader_group(rows), z = shader_group(outputs/filters);
    shader_dispatch_group(shader_setup(p), instructions, lanes+partial, 4, y, z,
                          (points+15)/16, rows/y, outputs/filters/z);
    return instructions*16;
}

static u32 *clamp_lanes(u32 *p, u32 dst, u32 src, u32 limit)
{
    shader_instruction(p, CLAMP, S32, dst, 15);
    p[1] |= 1u << 10;
    shader_source(p, 0, TEMP, src, XYZW);
    shader_source(p, 1, UNIFORM, STRIDE, limit);
    return p + 4;
}

/* One thread computes four neighboring 3x3 dots. The low three bytes of
 * each word in t2..t5 hold one row. The fourth byte and last word have
 * zero weights, so no filter tap crosses a packed word boundary. */
u32 shader_dw3(struct npu_dw_i8 s, int input_zero, int output_zero, u32 *code, u32 *state)
{
    enum { RIGHT = 7, LEFT, COL, ADDR, RAW };
    memset(code, 0, DW3_PROGRAM_BYTES);
    /* Skip whole surplus threads before loading any rows. */
    u32 *p = skip_edge(code, 0, X, OUTPUT);
    plane(p, INPUT, ADDR);
    shader_instruction(p+4, LSHIFT, S32, ADDR, 3);
    shader_source(p+4, 0, TEMP, 0, XYZW);
    immediate(p+4, s.stride-1);
    shader_instruction(p+8, ADD, S32, ADDR, 2);
    shader_source(p+8, 0, TEMP, ADDR, Y);
    shader_source(p+8, 2, UNIFORM, STEP, W);
    shader_instruction(p+12, ADD, S32, LEFT, 15);
    shader_source(p+12, 0, TEMP, ADDR, X);
    shader_source(p+12, 2, UNIFORM, LANES, XYZW);

    /* For desired column x, fetch four bytes at c = clamp(x,0,w-4).
     * Valid windows have -1 <= x-c <= 2. Bound both byte shifts even
     * for surplus lanes in the final masked store. */
    p = clamp_lanes(p+16, COL, LEFT, X);
    p = vector(p, ADD, S32, RIGHT, LEFT, TEMP, COL, XYZW);
    p[-1] |= 1u << 22;
    if (s.left) {
        p = vector(p, ADD, S32, LEFT, COL, TEMP, LEFT, XYZW);
        p[-1] |= 1u << 22;
    }
    for (u32 reg = RIGHT; reg <= RIGHT+s.left; ++reg) {
        p = clamp_lanes(p, reg, reg, W);
        p = vector(p, LSHIFT, U32, reg, reg, IMMEDIATE, 3, 0);
    }

    /* At stride one, two adjacent windows span four bytes. Hold the
     * starts for lanes 0 and 2 in ADDR.xz alongside y and the plane.
     * Stride two needs five bytes per pair, so keep separate reads. */
    u32 step = s.stride == 1 ? 2 : 1;
    if (step == 2) {
        shader_instruction(p, MOV, U32, ADDR, 5);
        shader_source(p, 2, TEMP, COL, XYZW);
        p += 4;
    }
    for (u32 row = 0; row < 3; ++row) {
        /* Only the first and last tap rows can see vertical padding. */
        u32 *skip = NULL;
        if (row < s.top || (s.oh-1)*s.stride + row >= s.h + s.top) {
            for (u32 i = 0; i < 4; i += step, p += 4) {
                shader_instruction(p, MOV, U32, 2+i, 1u << row);
                shader_source(p, 2, UNIFORM, STRIDE, Z);
            }
            skip = p;
            p = skip_edge(p, ADDR, Y, STRIDE);
        }
        for (u32 i = 0; i < 4; i += 2*step) {
            /* Load the first word in place. For later rows issue both
             * independent reads before consuming their results. */
            if (step == 1) {
                shader_instruction(p, MOV, U32, ADDR, 5);
                shader_source(p, 2, TEMP, COL, i ? 0xfe : 0x54); /* zw or xy into xz */
                p += 4;
            }
            for (u32 j = 0; j < 2; ++j, p += 4) {
                u32 dst = row ? (j ? RAW : 1) : 2+i+j*step;
                shader_instruction(p, LOAD, U8, dst, 0);
                p[0] |= 3u << 27;
                shader_source(p, 0, UNIFORM, INPUT, XYZW);
                shader_source(p, 1, TEMP, ADDR, j ? 0xf6 : XYWW); /* zyww or xyww */
                immediate(p, 0);
            }
            if (row) {
                for (u32 j = 0; j < 2; ++j, p += 4) {
                    shader_instruction(p, MOV, U32, 2+i+j*step, 1u << row);
                    shader_source(p, 2, TEMP, j ? RAW : 1, X);
                }
            }
        }
        if (skip) skip[3] |= ((p-code)/4) << 7;
        if (row < 2) {
            shader_instruction(p, ADD, S32, ADDR, 2);
            shader_source(p, 0, TEMP, ADDR, Y);
            immediate(p, 1);
            p += 4;
        }
    }

    shader_instruction(p, MOV, S32, 1, 2);
    shader_source(p, 2, TEMP, 0, Z);
    shader_instruction(p+4, MOV, S32, 1, 4);
    immediate(p+4, 0);
    dot_load(p+8, 6, 4, 16);
    shader_instruction(p+12, MOV, S32, 1, 4);
    immediate(p+12, 16);
    dot_load(p+16, 1, 4, 16);
    p += 20;

    /* XOR maps the raw padding code to zero. Shifts then insert that
     * code at the left or right edge when the XOR is undone. */
    for (u32 i = 0; i < 4; i += step) {
        if (input_zero) p = vector(p, XOR, U32, 2+i, 2+i, UNIFORM, STRIDE, Z);
        if (!i && s.left) p = vector(p, LSHIFT, U32, 2+i, 2+i, TEMP, LEFT, X);
        p = vector(p, RSHIFT, U32, 2+i, 2+i, TEMP, RIGHT, i*Y);
        if (input_zero) p = vector(p, XOR, U32, 2+i, 2+i, UNIFORM, STRIDE, Z);
        if (step == 2) p = vector(p, RSHIFT, U32, 3+i, 2+i, IMMEDIATE, 8, 0);
    }
    p = dot_products(p, RIGHT, 6);
    p = dot_store(p, RIGHT);
    u32 instructions = (p-code)/4;
    code[3] |= instructions << 7;
    p = dot_image(shader_prologue(state), INPUT, s.w, s.h, s.c);
    p = dot_image(p, TABLE, 32, s.c, 1);
    p = dot_image(p, OUTPUT, s.ow, s.oh, s.c);
    p = dot_params(p, 1, output_zero, -s.top);
    u32 pad = (uint8_t)input_zero * 0x01010101u;
    p = shader_uniform(p, 4*STRIDE, (u32[]){s.w-4, s.h, pad, 2});
    p = shader_uniform(p, 4*LANES, (u32[]){-s.left, s.stride-s.left, 2*s.stride-s.left, 3*s.stride-s.left});
    u32 y = shader_group(s.oh), z = shader_group(s.c);
    shader_dispatch_group(shader_setup(p), instructions, RAW+1, 4, y, z, (s.ow+15)/16, s.oh/y, s.c/z);
    return instructions*16;
}

static u32 *shift_lanes(u32 *p, u32 op, u32 dst, u32 mask, u32 rhs, u32 swizzle)
{
    shader_instruction(p, op, U32, dst, mask);
    shader_source(p, 0, TEMP, dst, XYZW);
    shader_source(p, 2, TEMP, rhs, swizzle);
    return p + 4;
}

/* One thread computes four neighboring 5x5 signed depthwise dots in three
 * DP16 groups: rows (0,1), (2,3) and (4,zeros). Each row is packed into
 * two words (taps 0..3 in .x/.z, tap 4 in byte 0 of .y/.w) via two clamped
 * 4-byte loads, using XOR-shift-XOR to fill out-of-bounds taps with
 * input_zero while keeping all loads in [0,w-4] and all shifts < 32. */
u32 shader_dw5(struct npu_dw_i8 s, int input_zero, int output_zero, u32 *code, u32 *state)
{
    enum { CMP = 0x31, ACC = 7, COL0, COL1, RIGHT0, RIGHT1, ADDR, RIGHT2 };
    memset(code, 0, DW5_PROGRAM_BYTES);
    /* Skip whole surplus threads before loading any rows. */
    u32 *p = skip_edge(code, 0, X, OUTPUT);
    plane(p, INPUT, ADDR);
    shader_instruction(p + 4, LSHIFT, S32, ADDR, 3);
    shader_source(p + 4, 0, TEMP, 0, XYZW);
    immediate(p + 4, s.stride - 1);
    shader_instruction(p + 8, ADD, S32, ADDR, 2);
    shader_source(p + 8, 0, TEMP, ADDR, Y);
    shader_source(p + 8, 2, UNIFORM, STEP, W);
    shader_instruction(p + 12, ADD, S32, 2, 15);
    shader_source(p + 12, 0, TEMP, ADDR, X);
    shader_source(p + 12, 2, UNIFORM, LANES, XYZW);
    p += 16;

    /* For desired start x = ox*stride - left (w >= 4, pads <= 2):
     *   c0 = clamp(x, 0, w-4)   fetches taps 0..3 (shifted by left0 / right0)
     *   c1 = clamp(x+4, 0, w-4) fetches tap 4 into byte 0 (shifted right by
     *   right1 <= 24, then right2 = 8 when x+4 >= w to zero for pad fill). */
    p = clamp_lanes(p, COL0, 2, X);
    p = vector(p, ADD, S32, RIGHT0, 2, TEMP, COL0, XYZW);
    p[-1] |= 1u << 22;
    p = clamp_lanes(p, RIGHT0, RIGHT0, W);
    p = vector(p, LSHIFT, U32, RIGHT0, RIGHT0, IMMEDIATE, 3, 0);

    p = vector(p, ADD, S32, 3, 2, IMMEDIATE, 4, 0);
    p = clamp_lanes(p, COL1, 3, X);
    p = vector(p, ADD, S32, RIGHT1, 3, TEMP, COL1, XYZW);
    p[-1] |= 1u << 22;
    p = vector(p, ADD, S32, RIGHT2, RIGHT1, UNIFORM, STRIDE, W);
    p[-1] |= 1u << 22;
    shader_instruction(p, CLAMP, S32, RIGHT2, 15);
    p[1] |= 1u << 10;
    shader_source(p, 0, TEMP, RIGHT2, XYZW);
    shader_source(p, 1, UNIFORM, STEP, Y); /* 1 */
    p = vector(p + 4, LSHIFT, U32, RIGHT2, RIGHT2, IMMEDIATE, 3, 0);
    p = clamp_lanes(p, RIGHT1, RIGHT1, W);
    p = vector(p, LSHIFT, U32, RIGHT1, RIGHT1, IMMEDIATE, 3, 0);

    /* Only t0.x == 0 can see left padding (lanes 0, and lane 1 if left=2, stride=1). */
    if (s.left) {
        shader_instruction(p, CMP, U32, 0, 8);
        p[0] |= 5u << 6; /* EQ */
        shader_source(p, 0, TEMP, 0, X);
        shader_source(p, 1, UNIFORM, STEP, Z); /* 0 */
        immediate(p, s.left == 2 && s.stride == 2 ? 16 : 8);
        p += 4;
    }

    for (u32 g = 0; g < 3; ++g) {
        u32 rows = g < 2 ? 2 : 1;
        for (u32 r = 0; r < rows; ++r) {
            u32 row = 2 * g + r;
            u32 *skip = NULL;
            if (row < s.top || (s.oh - 1) * s.stride + row >= s.h + s.top) {
                for (u32 i = 0; i < 4; ++i, p += 4) {
                    shader_instruction(p, MOV, U32, 2 + i, r ? 12 : 3);
                    shader_source(p, 2, UNIFORM, STRIDE, Z);
                }
                skip = p;
                p = skip_edge(p, ADDR, Y, STRIDE);
            }
            for (u32 i = 0; i < 4; ++i) {
                shader_instruction(p, MOV, U32, ADDR, 1);
                shader_source(p, 2, TEMP, COL0, i * Y);
                shader_instruction(p + 4, MOV, U32, ADDR, 4);
                shader_source(p + 4, 2, TEMP, COL1, i * Y);
                for (u32 j = 0; j < 2; ++j) {
                    u32 *q = p + 8 + 4 * j;
                    shader_instruction(q, LOAD, U8, j ? 6 : 1, 0);
                    q[0] |= 3u << 27;
                    shader_source(q, 0, UNIFORM, INPUT, XYZW);
                    shader_source(q, 1, TEMP, ADDR, j ? 0xf6 : XYWW);
                    immediate(q, 0);
                }
                shader_instruction(p + 16, MOV, U32, 2 + i, r ? 4 : 1);
                shader_source(p + 16, 2, TEMP, 1, X);
                shader_instruction(p + 20, MOV, U32, 2 + i, r ? 8 : 2);
                shader_source(p + 20, 2, TEMP, 6, X);
                p += 24;
            }
            if (skip) skip[3] |= ((p - code) / 4) << 7;
            if (row < 4) {
                shader_instruction(p, ADD, S32, ADDR, 2);
                shader_source(p, 0, TEMP, ADDR, Y);
                immediate(p, 1);
                p += 4;
            }
        }

        u32 m0 = rows == 2 ? 5 : 1, m1 = rows == 2 ? 10 : 2, mall = m0 | m1;
        for (u32 i = 0; i < 4; ++i) {
            if (input_zero) {
                shader_instruction(p, XOR, U32, 2 + i, mall);
                shader_source(p, 0, TEMP, 2 + i, XYZW);
                shader_source(p, 2, UNIFORM, STRIDE, Z);
                p += 4;
            }
            if (s.left && (!i || (i == 1 && s.left == 2 && s.stride == 1))) {
                p = shift_lanes(p, LSHIFT, 2 + i, m0, 0, W);
                if (!i && s.left == 2 && s.stride == 1)
                    p = shift_lanes(p, LSHIFT, 2 + i, m0, 0, W);
            }
            p = shift_lanes(p, RSHIFT, 2 + i, m0, RIGHT0, i * Y);
            p = shift_lanes(p, RSHIFT, 2 + i, m1, RIGHT1, i * Y);
            p = shift_lanes(p, RSHIFT, 2 + i, m1, RIGHT2, i * Y);
            if (input_zero) {
                shader_instruction(p, XOR, U32, 2 + i, mall);
                shader_source(p, 0, TEMP, 2 + i, XYZW);
                shader_source(p, 2, UNIFORM, STRIDE, Z);
                p += 4;
            }
        }

        shader_instruction(p, MOV, S32, 1, 2);
        shader_source(p, 2, TEMP, 0, Z);
        shader_instruction(p + 4, MOV, S32, 1, 4);
        immediate(p + 4, 16 * g);
        dot_load(p + 8, 6, 4, 16);
        p += 12;
        if (!g) p = dot_products(p, ACC, 6);
        else {
            p = dot_products(p, 1, 6);
            p = vector(p, ADD, S32, ACC, ACC, TEMP, 1, XYZW);
        }
    }

    shader_instruction(p, MOV, S32, 1, 2);
    shader_source(p, 2, TEMP, 0, Z);
    shader_instruction(p + 4, MOV, S32, 1, 4);
    immediate(p + 4, 48);
    dot_load(p + 8, 1, 4, 16);
    p = dot_store(p + 12, ACC);
    u32 instructions = (p - code) / 4;
    if (instructions > DW5_PROGRAM_BYTES / 16) return 0;
    code[3] |= instructions << 7;
    p = dot_image(shader_prologue(state), INPUT, s.w, s.h, s.c);
    p = dot_image(p, TABLE, 64, s.c, 1);
    p = dot_image(p, OUTPUT, s.ow, s.oh, s.c);
    p = dot_params(p, 1, output_zero, -s.top);
    u32 pad = (uint8_t)input_zero * 0x01010101u;
    p = shader_uniform(p, 4 * STRIDE, (u32[]){s.w - 4, s.h, pad, 3});
    p = shader_uniform(p, 4 * LANES, (u32[]){-s.left, s.stride - s.left,
                                             2 * s.stride - s.left, 3 * s.stride - s.left});
    u32 y = shader_group(s.oh), z = shader_group(s.c);
    shader_dispatch_group(shader_setup(p), instructions, RIGHT2 + 1, 4, y, z,
                          (s.ow + 15) / 16, s.oh / y, s.c / z);
    return instructions * 16;
}
