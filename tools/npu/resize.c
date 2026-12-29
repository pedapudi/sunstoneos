#include "resize.h"
#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* ALU fields follow Mesa's etnaviv.xml. The image opcodes and the use
 * of the w component for plane addresses are inferred for this target. */
enum { ADD = 1, MOV = 9, SWIZZLE = 0x2b, LOAD = 0x34, STORE = 0x35,
       IMULHI = 0x40, IMAD = 0x4c, LSHIFT = 0x59 };
enum { TEMP = 0, UNIFORM = 2, IMMEDIATE = 7, S32 = 1, S16 = 5, U32 = 6, U8 = 7 };
enum { XYZW = 0xe4, XYYY = 0x54, XYWW = 0xf4, YYYY = 0x55, ZZZZ = 0xaa };
enum { INPUT = 0, OUTPUT = 2, STEP = 4, LANES = 8 };

static int supported(u32 w, u32 h, u32 c, u32 cell)
{
    return (cell == 1 || cell == 2) && w && h && c &&
           w <= UINT16_MAX && h <= UINT16_MAX && c <= UINT32_MAX / cell / w / h;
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
 * The load overwrites its address vector. The stores reuse theirs. */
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

int shader_resize(u32 w, u32 h, u32 c, u32 ow, u32 oh, u32 cell,
                  u32 code[SHADER_RESIZE_PROGRAM_WORDS],
                  u32 state[SHADER_RESIZE_STATE_BYTES / 4])
{
    if (!code || !state || !supported(w, h, c, cell) || !supported(ow, oh, c, cell)) return 0;
    memset(code, 0, SHADER_RESIZE_PROGRAM_WORDS * sizeof *code);
    u32 *p = shader_prologue(state);
    for (u32 i = 0; i < 2; ++i) {
        u32 width = i ? ow : w, height = i ? oh : h;
        /* Byte transfers use the unsigned image format for either sign.
         * The shader only moves codes, without conversion or arithmetic. */
        u32 pitch = cell * width;
        u32 d[] = {0,pitch,height << 16 | width,cell == 1 ? 0x444051f0 : 0x44405071,
                   pitch * height,c,cell == 1 ? 0x10da10b0 : 0x10dd10b0,0};
        p = shader_uniform(p, i * 8, d);
        p = shader_uniform(p, i * 8 + 4, d + 4);
    }

    u32 step[4] = {0}, lanes, bytes = shader_resize_bytes(w, h, ow, oh, cell);
    if (bytes == SHADER_DOUBLE_CODE_BYTES) {
        double_image(code);
        lanes = LANES;
        /* The first two components hold the step between output vectors.
         * Each remaining component selects eight lanes, four bits apiece. */
        step[0] = LANES;
        step[1] = UINT32_MAX;
        for (u32 lane = 0; lane < 2 * LANES; ++lane)
            step[2 + lane / LANES] |= (lane / 2) << (4 * (lane % LANES));
    } else {
        nearest(code, cell == 1 ? U8 : S16);
        lanes = 1;
        step[0] = fraction(w, ow);
        step[1] = fraction(h, oh);
        step[2] = w / ow;
        step[3] = h / oh;
        w = ow;
        h = oh;
    }
    p = shader_uniform(shader_setup(p), 4 * STEP, step);
    p[-1] = 0xdeadbeef; /* Late uniform padding. The loader writes a NOP. */
    /* The image width masks partial vectors in the last column group. */
    u32 y = shader_group(h), z = shader_group(c);
    shader_dispatch_group(p, bytes / 16, 3, lanes, y, z,
                          (w + 4 * lanes - 1) / (4 * lanes), h / y, c / z);
    return 1;
}

int shader_resize_evaluate(u32 w, u32 h, u32 c, u32 ow, u32 oh, u32 cell,
                           const void *input, void *output)
{
    if (!input || !output || !supported(w, h, c, cell) || !supported(ow, oh, c, cell)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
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
