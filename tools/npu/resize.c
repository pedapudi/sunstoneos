#include "resize.h"
#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* ALU fields follow Mesa's etnaviv.xml. The image opcodes and the use
 * of the w component for plane addresses are inferred for this target. */
enum { ADD = 1, MOV = 9, SWIZZLE = 0x2b, LOAD = 0x34, STORE = 0x35,
       IMULHI = 0x40, IMAD = 0x4c, LSHIFT = 0x59, RSHIFT = 0x5a, AND = 0x5d, CLAMP = 0x36 };
enum { TEMP = 0, UNIFORM = 2, IMMEDIATE = 7, S32 = 1, S16 = 5, U32 = 6, U8 = 7 };
enum { XYZW = 0xe4, XYYY = 0x54, XYWW = 0xf4, YYYY = 0x55, ZZZZ = 0xaa };
enum { INPUT = 0, OUTPUT = 2, STEP = 4, LANES = 8 };

static u32 cell_size(u32 w, u32 h, u32 c, u32 ow, u32 oh, enum resize_mode mode)
{
    if (!w || !h || !c || !ow || !oh || w > UINT16_MAX || h > UINT16_MAX ||
        ow > UINT16_MAX || oh > UINT16_MAX) return 0;
    if (mode < NEAREST_BYTE || mode > BILINEAR_I8) return 0;
    if ((mode == BILINEAR_U8 || mode == BILINEAR_I8) && (ow != 2*w || oh != 2*h)) return 0;
    u32 cell = mode == NEAREST_HALF ? 2 : 1;
    return c <= UINT32_MAX / cell / w / h && c <= UINT32_MAX / cell / ow / oh ? cell : 0;
}

/* Put base + channel * plane stride in the address vector's w lane. */
static void plane(u32 *p, u32 addr, u32 tensor)
{
    shader_instruction(p, IMAD, S32, addr, 8);
    shader_source(p, 0, TEMP, 0, ZZZZ);
    shader_source(p, 1, UNIFORM, tensor + 1, 0);
    shader_source(p, 2, UNIFORM, tensor, 0);
}

/* Small integers occupy nine register bits followed by the swizzle
 * field. A thread control bit separates those fields in source two. */
static void immediate(u32 *p, u32 value, int is_unsigned)
{
    shader_source(p, 2, IMMEDIATE, value & 0x1ff, value >> 9);
    p[3] |= (is_unsigned ? 4u : 2u) << 25;
}

/* Image mode with a per-plane address in w.
 * Loads address through t1, stores through t2. */
static void image(u32 *p, int store, u32 data, u32 type, u32 lanes)
{
    shader_instruction(p, store ? STORE : LOAD, type, store ? UINT32_MAX : data, 0);
    p[0] |= (lanes - 1u) << 27 | (store ? 1u << 11 : 0);
    shader_source(p, 0, UNIFORM, store ? OUTPUT : INPUT, XYZW);
    shader_source(p, 1, TEMP, store ? 2 : 1, XYWW);
    if (store) shader_source(p, 2, TEMP, data, XYZW);
    else immediate(p, 0, 0);
}

static void double_image(u32 *p)
{
    /* t0 starts at (x,y,channel). Load t1 at (x,y), then form the
     * destination address (2x,2y) in t2 before recycling t0. */
    shader_instruction(p, MOV, U32, 1, 3);
    shader_source(p, 2, TEMP, 0, XYYY);
    plane(p + 4, 1, INPUT);
    image(p + 8, 0, 1, S16, LANES);
    shader_instruction(p + 12, LSHIFT, S32, 2, 3);
    shader_source(p + 12, 0, TEMP, 0, XYYY);
    immediate(p + 12, 1, 0);
    plane(p + 16, 2, OUTPUT);
    p += 20;

    /* Duplicate the low four input lanes into t0 and the high four
     * into t1. Enable all 16 bytes of each vector. */
    for (u32 half = 0; half < 2; ++half, p += 4) {
        shader_instruction(p, SWIZZLE, S16, half, 15);
        shader_source(p, 0, TEMP, 1, XYZW);
        shader_source(p, 1, UNIFORM, STEP, 0x55 * (2 + half));
        immediate(p, UINT16_MAX, 1);
    }
    /* For each horizontal half write two rows. Between halves step
     * right by one vector and back up by one row. */
    for (u32 half = 0; half < 2; ++half) {
        if (half) {
            shader_instruction(p, ADD, S32, 2, 3);
            shader_source(p, 0, TEMP, 2, XYYY);
            shader_source(p, 2, UNIFORM, STEP, XYYY);
            p += 4;
        }
        image(p, 1, half, S16, LANES);
        shader_instruction(p + 4, ADD, S32, 2, 2);
        shader_source(p + 4, 0, TEMP, 2, YYYY);
        immediate(p + 4, 1, 0);
        image(p + 8, 1, half, S16, LANES);
        p += 12;
    }
}

/* Round the fractional part of input/output up to Q32. For x < output
 * this adds less than output/2^32 < 1/output to the product. The gap to
 * the next integer is at least 1/output, so the floor is exact. */
static u32 fraction(u32 input, u32 output)
{
    return (u32)((((uint64_t)(input % output) << 32) + output - 1) / output);
}

static void nearest(u32 *p, u32 type)
{
    /* One output pixel per thread. Integer products are scalar. Compute
     * each coordinate as high(x * fraction) + x * whole. */
    for (u32 axis = 0; axis < 2; ++axis, p += 8) {
        u32 coord = axis * YYYY;
        shader_instruction(p, IMULHI, U32, 1, 1u << axis);
        shader_source(p, 0, TEMP, 0, coord);
        shader_source(p, 1, UNIFORM, STEP, coord);
        shader_instruction(p + 4, IMAD, U32, 1, 1u << axis);
        shader_source(p + 4, 0, TEMP, 0, coord);
        shader_source(p + 4, 1, UNIFORM, STEP, coord + ZZZZ);
        shader_source(p + 4, 2, TEMP, 1, coord);
    }
    plane(p, 1, INPUT);
    image(p + 4, 0, 1, type, 1);
    shader_instruction(p + 8, MOV, U32, 2, 3);
    shader_source(p + 8, 2, TEMP, 0, XYYY);
    plane(p + 12, 2, OUTPUT);
    image(p + 16, 1, 1, type, 1);
}

/* At 2x, the half-pixel source coordinate (x+.5)/2-.5 lies a quarter
 * pixel to the left (even x) or right (odd x) of floor(x/2). Each
 * axis therefore weights the center and its neighbor by 3:1. */
static void bilinear(u32 *p, int sign)
{
    enum { XYXY = 0x44, ZWZW = 0xee };
    /* Save both plane addresses and the destination before reusing
     * t0.xy for the center and t0.zw for the neighbor. */
    plane(p, 1, INPUT);
    plane(p + 4, 2, OUTPUT);
    shader_instruction(p + 8, MOV, U32, 2, 3);
    shader_source(p + 8, 2, TEMP, 0, XYYY);
    p += 12;
    shader_instruction(p, AND, U32, 0, 12);
    shader_source(p, 0, TEMP, 0, XYXY);
    immediate(p, 1, 1);
    shader_instruction(p + 4, RSHIFT, U32, 0, 3);
    shader_source(p + 4, 0, TEMP, 0, XYXY);
    immediate(p + 4, 1, 1);
    shader_instruction(p + 8, LSHIFT, S32, 0, 12);
    shader_source(p + 8, 0, TEMP, 0, ZWZW);
    immediate(p + 8, 1, 0);
    shader_instruction(p + 12, ADD, S32, 0, 12);
    shader_source(p + 12, 0, TEMP, 0, XYXY);
    shader_source(p + 12, 2, TEMP, 0, ZWZW);
    shader_instruction(p + 16, ADD, S32, 0, 12);
    shader_source(p + 16, 0, TEMP, 0, ZWZW);
    shader_source(p + 16, 2, UNIFORM, STEP, ZZZZ); /* -1 */
    shader_instruction(p + 20, CLAMP, S32, 0, 15);
    p[21] |= 1u << 10;
    shader_source(p + 20, 0, TEMP, 0, XYZW);
    shader_source(p + 20, 1, UNIFORM, STEP, XYXY);
    p += 24;

    /* Place the center, horizontal, vertical and diagonal codes in t3.
     * Shift each low byte through bit 31 for sign or zero extension. */
    const u32 coords[] = {0x04, 0x06, 0x0c, 0x0e}; /* xy, zy, xw, zw */
    for (u32 i = 0; i < 4; ++i) {
        shader_instruction(p, MOV, U32, 1, 3);
        shader_source(p, 2, TEMP, 0, coords[i]);
        image(p + 4, 0, i ? 4 : 3, U8, 1);
        p += 8;
        if (i) {
            shader_instruction(p, MOV, U32, 3, 1u << i);
            shader_source(p, 2, TEMP, 4, 0);
            p += 4;
        }
    }
    shader_instruction(p, LSHIFT, U32, 3, 15);
    shader_source(p, 0, TEMP, 3, XYZW);
    immediate(p, 24, 1);
    shader_instruction(p + 4, RSHIFT, sign ? S32 : U32, 3, 15);
    shader_source(p + 4, 0, TEMP, 3, XYZW);
    immediate(p + 4, 24, 1);
    p += 8;

    /* Form two horizontal sums then the vertical sum. The result fits
     * 13 signed bits. Arithmetic shift floors, so adding 7 for negative
     * sums and 8 otherwise rounds ties away from zero. */
    const u32 left[] = {0, ZZZZ, 0}, right[] = {YYYY, 0xff, ZZZZ};
    for (u32 i = 0; i < 3; ++i, p += 4) {
        shader_instruction(p, IMAD, S32, 3, i == 1 ? 4 : 1);
        shader_source(p, 0, TEMP, 3, left[i]);
        shader_source(p, 1, UNIFORM, STEP, 0xff); /* 3 */
        shader_source(p, 2, TEMP, 3, right[i]);
    }
    shader_instruction(p, RSHIFT, S32, 4, 1);
    shader_source(p, 0, TEMP, 3, 0);
    immediate(p, 31, 1);
    shader_instruction(p + 4, ADD, S32, 3, 1);
    shader_source(p + 4, 0, TEMP, 3, 0);
    shader_source(p + 4, 2, TEMP, 4, 0);
    shader_instruction(p + 8, ADD, S32, 3, 1);
    shader_source(p + 8, 0, TEMP, 3, 0);
    immediate(p + 8, 8, 0);
    shader_instruction(p + 12, RSHIFT, S32, 3, 1);
    shader_source(p + 12, 0, TEMP, 3, 0);
    immediate(p + 12, 4, 1);
    image(p + 16, 1, 3, U8, 1);
}

int shader_resize(u32 w, u32 h, u32 c, u32 ow, u32 oh, enum resize_mode mode,
                  u32 *code, u32 state[SHADER_RESIZE_STATE_BYTES / 4])
{
    u32 cell = cell_size(w, h, c, ow, oh, mode);
    if (!code || !state || !cell) return 0;
    u32 bytes = shader_resize_bytes(w, h, ow, oh, mode);
    memset(code, 0, (bytes + 255) & ~255u);
    u32 *p = shader_prologue(state);
    for (u32 i = 0; i < 2; ++i) {
        u32 width = i ? ow : w, height = i ? oh : h;
        /* Byte transfers use the unsigned image format for either sign.
         * Bilinear extends each code after the load. */
        u32 pitch = cell * width;
        u32 d[] = {0,pitch,height << 16 | width,cell == 1 ? 0x444051f0 : 0x44405071,
                   pitch * height,c,cell == 1 ? 0x10da10b0 : 0x10dd10b0,0};
        p = shader_uniform(p, i * 8, d);
        p = shader_uniform(p, i * 8 + 4, d + 4);
    }

    u32 step[4] = {0}, lanes = 1, temps = 3;
    if (bytes == SHADER_DOUBLE_CODE_BYTES) {
        double_image(code);
        lanes = LANES;
        /* The first two components hold the step between output vectors.
         * Each remaining component selects eight lanes, four bits apiece. */
        step[0] = LANES;
        step[1] = UINT32_MAX;
        for (u32 lane = 0; lane < 2 * LANES; ++lane)
            step[2 + lane / LANES] |= (lane / 2) << (4 * (lane % LANES));
    } else if (bytes == SHADER_BILINEAR_CODE_BYTES) {
        bilinear(code, mode == BILINEAR_I8);
        temps = 5;
        step[0] = w - 1;
        step[1] = h - 1;
        step[2] = UINT32_MAX;
        step[3] = 3;
    } else {
        nearest(code, cell == 1 ? U8 : S16);
        step[0] = fraction(w, ow);
        step[1] = fraction(h, oh);
        step[2] = w / ow;
        step[3] = h / oh;
    }
    if (lanes == 1) {
        w = ow;
        h = oh;
    }
    p = shader_uniform(shader_setup(p), 4 * STEP, step);
    p[-1] = 0xdeadbeef; /* Late uniform padding. The loader writes a NOP. */
    /* The image width masks partial vectors in the last column group. */
    u32 y = shader_group(h), z = shader_group(c);
    shader_dispatch_group(p, bytes / 16, temps, lanes, y, z,
                          (w + 4 * lanes - 1) / (4 * lanes), h / y, c / z);
    return 1;
}

/* Shared affine parameters cancel because the four weights sum to 16. */
static int sample(const unsigned char *src, u32 i, int sign)
{
    return sign ? (int8_t)src[i] : src[i];
}

static u32 neighbor(u32 x, u32 extent)
{
    u32 center = x / 2;
    if (x & 1) return center + (center + 1 < extent);
    return center - (center != 0);
}

static void interpolate(const unsigned char *src, unsigned char *dst, u32 w, u32 h, int sign)
{
    for (u32 y = 0; y < 2*h; ++y) {
        const unsigned char *a = src + y/2*w, *b = src + neighbor(y, h)*w;
        for (u32 x = 0; x < 2*w; ++x) {
            u32 i = x/2, j = neighbor(x, w);
            int sum = 9*sample(a, i, sign) + 3*sample(a, j, sign) +
                      3*sample(b, i, sign) + sample(b, j, sign);
            *dst++ = (sum + (sum < 0 ? -8 : 8)) / 16;
        }
    }
}

int shader_resize_evaluate(u32 w, u32 h, u32 c, u32 ow, u32 oh, enum resize_mode mode,
                           const void *input, void *output)
{
    u32 cell = cell_size(w, h, c, ow, oh, mode);
    if (!input || !output || !cell) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    if (mode == BILINEAR_U8 || mode == BILINEAR_I8) {
        for (u32 plane = 0; plane < c; ++plane)
            interpolate(src + plane*w*h, dst + plane*ow*oh, w, h, mode == BILINEAR_I8);
        return 1;
    }
    for (u32 plane = 0; plane < c; ++plane) {
        for (u32 y = 0; y < oh; ++y) {
            const unsigned char *row = src + cell * w * (y * h / oh);
            for (u32 x = 0; x < ow; ++x) {
                memcpy(dst, row + cell * (x * w / ow), cell);
                dst += cell;
            }
        }
        src += cell * w * h;
    }
    return 1;
}
