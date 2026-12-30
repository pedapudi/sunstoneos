#include "gather.h"
#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* ALU opcodes and swizzles follow the same etnaviv.xml fields as
 * shader.c. Scalar and eight-lane image modes are specific to the A733. */
enum { ADD = 1, MOV = 9, CMP = 0x31, IMADLO = 0x4c, RSHIFT = 0x5a, AND = 0x5d,
       LOAD = 0x79, STORE = 0x7a };
enum { TEMP = 0, UNIFORM = 2, IMMEDIATE = 7, F32 = 0, I32 = 1, I16 = 5, U32 = 6 };
enum { X = 1, Y = 2, Z = 4, W = 8 };
enum { XXXX = 0, YYXX = 5, YXXX = 1, XYYY = 0x54, YYYY = 0x55, ZZZZ = 0xaa,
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

/* Use scalar FLOAT32 image transfers for either 32-bit payload.
 * Only integer masks touch the loaded bits. Index reads select X alone. */
static void image(u32 *p, u32 slot, u32 data, u32 coord, u32 swizzle, u32 cell)
{
    int store = slot == OUTPUT;
    u32 type = slot == INDICES ? I32 : cell == 4 ? F32 : I16;
    shader_instruction(p, store ? STORE : LOAD, type,
                       store ? UINT32_MAX : data, type == I32 ? X : type == F32 ? 15 : 0);
    if (cell == 4) p[1] = 1u << 10;
    else p[0] |= 7u << 27 | (store ? 1u << 11 : 0);
    shader_source(p, 0, UNIFORM, slot, XYZW);
    shader_source(p, 1, TEMP, coord, swizzle);
    if (store) shader_source(p, 2, TEMP, data, XYZW);
    else {
        shader_source(p, 2, IMMEDIATE, 0, 0);
        p[3] |= (slot == INDICES ? 4u : 2u) << 25;
    }
}

static void program(u32 *p, enum gather_indices format, u32 cell)
{
    /* Save column in t1.z. Read index i at (i,0), or the two little-endian
     * words of a wide index at (0,i) and (1,i). Keep the high word in t1.x. */
    int wide = format == GATHER_I64;
    move(p, 1, X | Z, 0, YYXX);
    p += 4;
    for (int i = 0; i <= wide; ++i, p += 8) {
        shader_instruction(p, MOV, I32, 1, Y);
        shader_source(p, 2, IMMEDIATE, i, 0);
        p[3] |= 2u << 25;
        image(p + 4, INDICES, i ? 1 : 2, 1, wide ? YXXX : XYYY, 4);
    }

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

    u32 data = format ? 3 : 1;
    if (format) {
        if (wide) {
            shader_instruction(p, RSHIFT, I32, 2, Y);
            shader_source(p, 0, TEMP, 2, XXXX);
            shader_source(p, 2, IMMEDIATE, 31, 0);
            p[3] |= 4u << 25;
            p += 4;
        }

        /* CMP returns its third operand when true and zero otherwise.
         * The unsigned test also rejects still-negative normalized rows. */
        shader_instruction(p, CMP, U32, 2, X);
        p[0] |= 2u << 6; /* < */
        shader_source(p, 0, TEMP, 0, WWWW);
        shader_source(p, 1, UNIFORM, HEIGHTS, XXXX);
        shader_source(p, 2, IMMEDIATE, 511, 255);
        p[3] |= 3u << 25 | 3u << 22; /* signed 20-bit -1 */
        p += 4;
        if (wide) {
            /* Every valid index fits INT32. Require exact sign extension. */
            shader_instruction(p, CMP, I32, 2, X);
            p[0] |= 5u << 6; /* == */
            shader_source(p, 0, TEMP, 1, XXXX);
            shader_source(p, 1, TEMP, 2, YYYY);
            shader_source(p, 2, TEMP, 2, XXXX);
            p += 4;
        }
        /* Form the row address only after selecting row zero for an
         * invalid index. Reuse the same mask to clear its loaded data. */
        shader_instruction(p, AND, U32, 0, W);
        shader_source(p, 0, TEMP, 0, WWWW);
        shader_source(p, 2, TEMP, 2, XXXX);
        p += 4;
    }

    row(p, 1, W, XXXX, WWWW);
    image(p + 4, INPUT, data, 1, ZWWW, cell);
    if (format) {
        shader_instruction(p + 8, AND, U32, data, 15);
        shader_source(p + 8, 0, TEMP, data, XYZW);
        shader_source(p + 8, 2, TEMP, 2, XXXX);
        p += 4;
    }
    move(p + 8, 2, X, 0, XXXX);
    row(p + 12, 2, Y, YYYY, YYYY);
    image(p + 16, OUTPUT, data, 2, XYYY, cell);
}

static u32 *tensor(u32 *p, u32 slot, u32 width, u32 height, u32 cell)
{
    u32 stride = width * cell;
    /* The index descriptor is read-only here. Using its four-component
     * mapping for a scalar store would overwrite the next three words. */
    u32 format = slot == INDICES ? 0x321000b2 : cell == 4 ? 0x44404032 : 0x44404071;
    u32 control = slot == INDICES ? 0x10d910b0 : cell == 4 ? 0 : 0x10dd10b0;
    if (height > 1) format |= 1u << 12;
    const u32 image[] = {0, stride, height << 16 | width, format,
                         stride * height, 1, control, 0};
    p = shader_uniform(p, slot * 4, image);
    return shader_uniform(p, slot * 4 + 4, image + 4);
}

static u32 selected(const void *indices, u32 i, u32 rows, enum gather_indices format)
{
    int64_t index;
    if (format == GATHER_I64) memcpy(&index, (const uint8_t *)indices + 8*i, 8);
    else {
        int32_t narrow;
        memcpy(&narrow, (const uint8_t *)indices + 4*i, 4);
        index = narrow;
    }
    if (index < 0) index += rows;
    return (uint64_t)index < rows ? (u32)index : rows;
}

static int valid(u32 batch, u32 rows, u32 cols, u32 count, u32 cell)
{
    /* Dimensions are 16-bit fields and plane strides count bytes in 32 bits. */
    if (!batch || !rows || !cols || !count || (cell != 2 && cell != 4) ||
        cols > UINT16_MAX || rows > UINT16_MAX / batch || count > UINT16_MAX / batch ||
        rows * batch > UINT32_MAX / (cell * cols) || count * batch > UINT32_MAX / (cell * cols)) return 0;
    return 1;
}

int shader_gather(u32 batch, u32 rows, u32 cols, u32 count, u32 cell, enum gather_indices format,
                  const void *table, u32 *code, u32 state[SHADER_GATHER_STATE_BYTES / 4])
{
    u32 bytes = shader_gather_bytes(format);
    if (!bytes || !code || !state || !valid(batch, rows, cols, count, cell)) return 0;
    if (!format) {
        if (!table) return 0;
        for (u32 i = 0; i < count; ++i)
            if (selected(table, i, rows, format) >= rows) return 0;
    }
    memset(code, 0, (bytes + 255) & ~255u);
    program(code, format, cell);
    u32 *p = shader_prologue(state);
    p = tensor(p, INPUT, cols, rows * batch, cell);
    p = format == GATHER_I64 ? tensor(p, INDICES, 2, count, 4) : tensor(p, INDICES, count, 1, 4);
    p = tensor(p, OUTPUT, cols, count * batch, cell);
    *p++ = 0x0801d800 + 4 * HEIGHTS;
    *p++ = rows;
    *p++ = 0x0801d800 + 4 * HEIGHTS + 1;
    *p++ = count;
    /* The image width clips the last group of four threads.
     * Each thread reads an index, so dispatch exactly count rows. */
    u32 y = shader_group(count), z = shader_group(batch);
    u32 lanes = cell == 4 ? 1 : 8;
    shader_dispatch_group(shader_setup(p), bytes / 16, 4, lanes, y, z,
                          (cols - 1) / (4 * lanes) + 1, count / y, batch / z);
    return 1;
}

int shader_gather_run(u32 batch, u32 rows, u32 cols, u32 count, u32 cell, enum gather_indices format,
                      const void *indices, const void *input, void *output)
{
    if (!indices || !input || !output || !valid(batch, rows, cols, count, cell)) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    u32 stride = cell * cols;
    for (u32 b = 0; b < batch; ++b)
        for (u32 i = 0; i < count; ++i, dst += stride) {
            u32 index = selected(indices, i, rows, format);
            if (index < rows) memcpy(dst, src + (b * rows + index) * stride, stride);
            else if (format) memset(dst, 0, stride);
            else return 0;
        }
    return 1;
}
