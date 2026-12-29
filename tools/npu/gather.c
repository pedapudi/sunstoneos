#include "gather.h"
#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* ALU opcodes and swizzles follow the same etnaviv.xml fields as
 * shader.c. Scalar and eight-lane image modes are specific to the A733. */
enum { ADD = 1, MOV = 9, IMADLO = 0x4c, LOAD = 0x79, STORE = 0x7a };
enum { TEMP = 0, UNIFORM = 2, IMMEDIATE = 7, I32 = 1, I16 = 5 };
enum { X = 1, Y = 2, Z = 4, W = 8 };
enum { XXXX = 0, YYXX = 5, XYYY = 0x54, YYYY = 0x55, ZZZZ = 0xaa,
       XYZW = 0xe4, ZWWW = 0xfe, WWWW = 0xff };
enum { INPUT = 0, INDICES = 2, OUTPUT = 4, HEIGHTS = 6 };

static void move(u32 *p, u32 dst, u32 mask, u32 src, u32 swizzle)
{
    shader_instruction(p, MOV, I32, dst, mask);
    shader_source(p, 2, TEMP, src, swizzle);
}

/* The dispatch Z coordinate selects the batch plane. Its height is
 * uniform 6.x for input and 6.y for output. */
static void row(u32 *p, u32 dst, u32 mask, u32 height, u32 index)
{
    shader_instruction(p, IMADLO, I32, dst, mask);
    shader_source(p, 0, TEMP, 0, ZZZZ);
    shader_source(p, 1, UNIFORM, HEIGHTS, height);
    shader_source(p, 2, TEMP, 0, index);
}

static void program(u32 *p)
{
    /* Each thread starts at (column, output row) in t0.xy. Read the
     * index at (output row, 0), saving column in t1.z for the data load. */
    move(p, 1, X | Z, 0, YYXX);
    shader_instruction(p + 4, MOV, I32, 1, Y);
    shader_source(p + 4, 2, IMMEDIATE, 0, 0);
    p[7] |= 2u << 25; /* signed zero */
    shader_instruction(p + 8, LOAD, I32, 2, X);
    p[9] = 1u << 10; /* A733 scalar INT32 image mode */
    shader_source(p + 8, 0, UNIFORM, INDICES, XYZW);
    shader_source(p + 8, 1, TEMP, 1, XYYY);
    shader_source(p + 8, 2, IMMEDIATE, 0, 0);
    p[11] |= 4u << 25; /* unsigned zero */
    p += 12;

    /* A negative index selects a row relative to the end. Keep the raw
     * index in t0.w unless the signed comparison enables the second move. */
    move(p, 0, W, 2, XXXX);
    shader_instruction(p + 4, ADD, I32, 3, X);
    shader_source(p + 4, 0, TEMP, 2, XXXX);
    shader_source(p + 4, 2, UNIFORM, HEIGHTS, XXXX);
    move(p + 8, 0, W, 3, XXXX);
    p[8] |= 15u << 6; /* less than zero */
    shader_source(p + 8, 0, TEMP, 2, XXXX);
    shader_source(p + 8, 1, IMMEDIATE, 0, 0);
    p[10] |= 4u << 27;
    p += 12;

    /* Load eight half codes using t1.zw and store them unchanged at t2.xy. */
    row(p, 1, W, XXXX, WWWW);
    shader_instruction(p + 4, LOAD, I16, 1, 0);
    p[4] |= 7u << 27;
    shader_source(p + 4, 0, UNIFORM, INPUT, XYZW);
    shader_source(p + 4, 1, TEMP, 1, ZWWW);
    shader_source(p + 4, 2, IMMEDIATE, 0, 0);
    p[7] |= 2u << 25;
    move(p + 8, 2, X, 0, XXXX);
    row(p + 12, 2, Y, YYYY, YYYY);
    shader_instruction(p + 16, STORE, I16, UINT32_MAX, 0);
    p[16] |= 7u << 27 | 1u << 11;
    shader_source(p + 16, 0, UNIFORM, OUTPUT, XYZW);
    shader_source(p + 16, 1, TEMP, 2, XYYY);
    shader_source(p + 16, 2, TEMP, 1, XYZW);
}

static u32 *tensor(u32 *p, u32 slot, u32 width, u32 height)
{
    int index = slot == INDICES;
    u32 stride = width * (index ? 4 : 2);
    u32 format = index ? 0x321000b2 : 0x44404071 | (height > 1 ? 1u << 12 : 0);
    const u32 image[] = {0, stride, height << 16 | width, format,
                         stride * height, 1, index ? 0x10d910b0 : 0x10dd10b0, 0};
    p = shader_uniform(p, slot * 4, image);
    return shader_uniform(p, slot * 4 + 4, image + 4);
}

static u32 selected(const void *indices, u32 i, u32 rows)
{
    int32_t index;
    memcpy(&index, (const unsigned char *)indices + 4 * i, 4);
    if (index < 0) index += (int32_t)rows;
    return (u32)index;
}

static int valid(u32 batch, u32 rows, u32 cols, u32 count, const void *indices)
{
    /* Dimensions are 16-bit fields and plane strides count bytes in 32 bits. */
    if (!indices || !batch || !rows || !cols || !count ||
        cols > UINT16_MAX || rows > UINT16_MAX / batch || count > UINT16_MAX / batch ||
        rows * batch > UINT32_MAX / (2 * cols) || count * batch > UINT32_MAX / (2 * cols)) return 0;
    for (u32 i = 0; i < count; ++i)
        if (selected(indices, i, rows) >= rows) return 0;
    return 1;
}

int shader_gather(u32 batch, u32 rows, u32 cols, u32 count, const void *indices,
                  u32 code[SHADER_GATHER_PROGRAM_WORDS], u32 state[SHADER_GATHER_STATE_BYTES / 4])
{
    if (!code || !state || !valid(batch, rows, cols, count, indices)) return 0;
    memset(code, 0, SHADER_GATHER_PROGRAM_WORDS * sizeof *code);
    program(code);
    u32 *p = shader_prologue(state);
    p = tensor(p, INPUT, cols, rows * batch);
    p = tensor(p, INDICES, count, 1);
    p = tensor(p, OUTPUT, cols, count * batch);
    *p++ = 0x0801d800 + 4 * HEIGHTS;
    *p++ = rows;
    *p++ = 0x0801d800 + 4 * HEIGHTS + 1;
    *p++ = count;
    /* The image width clips the last group of four eight-lane threads.
     * Each thread reads an index, so dispatch exactly count rows. */
    u32 y = shader_group(count), z = shader_group(batch);
    shader_dispatch_group(shader_setup(p), SHADER_GATHER_CODE_BYTES / 16, 4, 8, y, z,
                          (cols + 31) / 32, count / y, batch / z);
    return 1;
}

int shader_gather_run(u32 batch, u32 rows, u32 cols, u32 count, const void *indices,
                      const void *input, void *output)
{
    if (!input || !output || !valid(batch, rows, cols, count, indices)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    u32 stride = 2 * cols;
    for (u32 b = 0; b < batch; ++b)
        for (u32 i = 0; i < count; ++i)
            memcpy(dst + (b * count + i) * stride,
                   src + (b * rows + selected(indices, i, rows)) * stride, stride);
    return 1;
}
