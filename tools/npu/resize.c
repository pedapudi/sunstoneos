#include "resize.h"
#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* ALU fields follow Mesa's etnaviv.xml. The image opcodes and the use
 * of the w component for plane addresses are inferred for this target. */
enum { ADD = 1, MOV = 9, SWIZZLE = 0x2b, LOAD = 0x34, STORE = 0x35,
       IMAD = 0x4c, LSHIFT = 0x59 };
enum { TEMP = 0, UNIFORM = 2, IMMEDIATE = 7, S32 = 1, S16 = 5, U32 = 6 };
enum { XYZW = 0xe4, XYYY = 0x54, XYWW = 0xf4, YYYY = 0x55, ZZZZ = 0xaa };
enum { INPUT = 0, OUTPUT = 2, STEP = 4, LANES = 8 };

static int supported(u32 w, u32 h, u32 c)
{
    /* Each thread handles eight columns. Dispatch complete groups
     * along the row and channel axes to avoid excess plane accesses. */
    return w && h && c && w % LANES == 0 && h % 4 == 0 && c % 4 == 0 &&
           w <= UINT16_MAX / 2 && h <= UINT16_MAX / 2 && c <= UINT32_MAX / 8 / w / h;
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

/* Image mode with a per-plane address in w and eight 16-bit lanes.
 * The load overwrites its address vector. The stores reuse theirs. */
static void image(u32 *p, int store, u32 data)
{
    shader_instruction(p, store ? STORE : LOAD, S16, store ? UINT32_MAX : data, 0);
    p[0] |= (LANES - 1u) << 27 | (store ? 1u << 11 : 0);
    shader_source(p, 0, UNIFORM, store ? OUTPUT : INPUT, XYZW);
    shader_source(p, 1, TEMP, store ? 2 : 1, XYWW);
    if (store) shader_source(p, 2, TEMP, data, XYZW);
    else immediate(p, 0, 0);
}

static void program(u32 *p)
{
    /* t0 starts at (x,y,channel). Load t1 at (x,y), then form the
     * destination address (2x,2y) in t2 before recycling t0. */
    shader_instruction(p, MOV, U32, 1, 3);
    shader_source(p, 2, TEMP, 0, XYYY);
    plane(p + 4, 1, INPUT);
    image(p + 8, 0, 1);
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
        image(p, 1, half);
        shader_instruction(p + 4, ADD, S32, 2, 2);
        shader_source(p + 4, 0, TEMP, 2, YYYY);
        immediate(p + 4, 1, 0);
        image(p + 8, 1, half);
        p += 12;
    }
}

int shader_resize(u32 w, u32 h, u32 c, u32 code[SHADER_RESIZE_PROGRAM_WORDS],
                  u32 state[SHADER_RESIZE_STATE_BYTES / 4])
{
    if (!code || !state || !supported(w, h, c)) return 0;
    memset(code, 0, SHADER_RESIZE_PROGRAM_WORDS * sizeof *code);
    program(code);

    u32 *p = shader_prologue(state);
    for (u32 scale = 1; scale <= 2; ++scale) {
        u32 width = scale * w, height = scale * h;
        u32 d[] = {0,2 * width,height << 16 | width,0x44405071,
                   2 * width * height,c,0x10dd10b0,0};
        u32 base = (scale - 1) * 8;
        p = shader_uniform(p, base, d);
        p = shader_uniform(p, base + 4, d + 4);
    }

    /* The first two components hold the step between output vectors.
     * Each remaining component selects eight lanes, four bits apiece. */
    u32 step[] = {LANES,UINT32_MAX,0,0};
    for (u32 lane = 0; lane < 2 * LANES; ++lane)
        step[2 + lane / LANES] |= (lane / 2) << (4 * (lane % LANES));
    p = shader_uniform(shader_setup(p), 4 * STEP, step);
    p[-1] = 0xdeadbeef; /* Late uniform padding. The loader writes a NOP. */
    shader_dispatch(p, SHADER_RESIZE_CODE_BYTES / 16, 3, 3, (w + 31) / 32, h / 4, c / 4);
    return 1;
}

int shader_resize_evaluate(u32 w, u32 h, u32 c, const void *input, void *output)
{
    if (!input || !output || !supported(w, h, c)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (u32 row = 0; row < h * c; ++row) {
        for (u32 x = 0; x < w; ++x) {
            memcpy(dst + 4 * x, src + 2 * x, 2);
            memcpy(dst + 4 * x + 2, src + 2 * x, 2);
        }
        memcpy(dst + 4 * w, dst, 4 * w);
        dst += 8 * w;
        src += 2 * w;
    }
    return 1;
}
