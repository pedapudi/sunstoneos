#include "glu.h"
#include "activation.h"
#include "sp.h"
#include "transpose.h"
#include <string.h>

typedef uint32_t u32;
enum { INPUT_FL = 13, INIT = 1, LOOP = 5,
       PREFIX_WORDS = 2 + 4 * (3 + INIT + LOOP) };

static int supported(u32 rows, u32 cols, u32 fraction)
{
    return rows && rows <= 8191 && cols && cols <= 8191 && cols % 16 == 0 &&
           rows * cols % 256 == 0 && 2 * rows * cols <= UINT16_MAX &&
           (fraction == 13 || fraction == 14);
}

/* The NT engine transposes a column of rows, treating a half row as
 * one element. Advancing by the full input pitch skips the other half.
 * Both slices use the same scratch window above the two SRAM rings. */
static void slice(u32 *d, u32 rows, u32 pitch, u32 scratch)
{
    u32 plane = rows * pitch;
    memset(d, 0, 48 * sizeof(*d));
    d[0] = 1u << 31;
    d[1] = rows << 19 | 1u << 6;
    d[3] = 1u << 19 | rows << 6 | 8u;
    d[4] = 1;
    d[5] = d[9] = pitch;
    d[8] = plane << 16;
    d[13] = scratch / 16;
    d[14] = (scratch + NPU_TRANSPOSE_SCRATCH) / 16;
    d[16] = (2 * plane) << 16 | 2 * pitch;
    d[17] = plane;
    d[18] = plane / 64;
    d[21] = 0x03ffffff;
    d[27] = 0x15000;
    d[31] = 2;
}

/* The stream processor interleaves B and A. One multiplier scales and
 * clamps B in Q13, then scales A into output units. The piecewise linear
 * unit supplies the two terms of sigmoid(B) for the next iterations. */
static void program(u32 *p, u32 fraction)
{
    enum { IO, SLOPE, ARG, SCALE, OFFSET, GAIN, PRODUCT = 8, GATE, V11 = 11, V12, PWL = 15 };
    enum { ADD = 1, SUB = 2, MUL = 1, CLAMP = 2, MOVE = 1, IMM = 4, SIGMOID = 2 };
    enum { DELAY = 3, FLUSH = LOOP * DELAY + 1 };
    p[0] = 0x08010e5b;
    p[1] = 0;
    sp_pair(p + 2, INIT | LOOP << 16, 1u << 17);
    /* Ignore the initial scalar and vector writes until the pipeline
     * fills, then drain V11 and V12 during the flush cycles. */
    sp_pair(p + 6, DELAY | FLUSH << 8 | 1u << 16 | 1u << 24,
            2 | 3u << 8 | 2u << 16 | 4u << 24);
    sp_pair(p + 10, 3u << 4 | 1u << 10, 1u << 16 | 1u << 24);

    /* Split a binary32 power of two across the immediate fields. */
    u32 gain = (127 + fraction - INPUT_FL) << 23;
    sp_pair(p + 14, (gain & 0xffffff) << 4, sp_unit(IMM, GAIN, 0, 0) | (gain >> 24));
    sp_pair(p + 18, sp_unit(CLAMP, ARG, SCALE, IO) << 16 | sp_unit(SUB, V12, OFFSET, ARG), 0);
    sp_pair(p + 22, sp_unit(MUL, SLOPE, PWL, PWL) << 16 | sp_unit(SUB, ARG, PWL, PWL),
            sp_unit(MOVE, V11, SLOPE, IO));
    sp_pair(p + 26, sp_unit(MUL, ARG, GAIN, IO) << 16 | sp_unit(ADD, GATE, PRODUCT, V11), 0);
    sp_pair(p + 30, sp_unit(MUL, IO, V12, GATE) << 16, SIGMOID << 16 | ARG);
    sp_pair(p + 34, sp_unit(MUL, PRODUCT, ARG, SLOPE) << 16, 0);
}

int npu_glu_lower(u32 rows, u32 cols, u32 fraction, u32 d[144], u32 operations[32],
                  u32 patches[105], u32 ranges[8], u32 states[72], u32 *sram)
{
    if (!supported(rows, cols, fraction) || !d || !operations || !patches ||
        !ranges || !states || !sram) return 0;

    /* Two bytes per value make the half-row pitch equal to cols. */
    const u32 plane = rows * cols, a = 96 * 1024, b = a + plane, end = b + plane;
    slice(d, rows, cols, end);
    memcpy(d + 48, d, 48 * sizeof(*d));
    *sram = end + NPU_TRANSPOSE_SCRATCH;

    /* Reuse pointwise multiplication's Q13 first-operand scale and
     * clamp. Both operands now come from SRAM, bypassing the image cache. */
    u32 *sp = d + 96;
    if (!sp_descriptor(SP_MUL, rows, cols / 2, sp, NULL)) return 0;
    sp[8] &= ~1u;
    sp[13] = sp[14] = 0;
    sp[19] &= ~(1u << 26);
    sp[20] = plane / 64;
    sp[21] = 0;
    sp[28] = 3u << 26;
    sp[31] |= 2u << 11; /* Dependency mode after the two NT passes. */
    sp[33] = plane / 32;
    sp[35] = 17u << 26;

    const u32 last = UINT32_MAX;
    const u32 ops[][8] = {
        {0xffff,0xffff,last,0,0,1,0,last},
        {8,0,0,1,1,4,0,0},{8,1,1,2,5,4,0,1},{6,2,2,3,9,6,0,2}
    };
    const u32 patch[][7] = {
        {1,20,8,last},
        {0,20,0,0,0,1},{1,24,1},{1,28,8,last,a},{1,76,8,last,b,1},
        {0,20,0,0,0,1},{1,24,1,0,cols},{1,28,8,last,b},{1,76,8,last,end,1},
        {0,20 + 4 * PREFIX_WORDS,0,0,0,1},{1,136,8,last,a},{1,140,8,last,b,1},
        {1,24,8,last,b},{1,84,8,last,end,1},{1,28,2}
    };
    memcpy(operations, ops, sizeof ops);
    memcpy(patches, patch, sizeof patch);

    const u32 init[] = {0x0801028a,0x11,0x08010e13,2,0x08010e4e,0,0x08010e4f,0,0x08010e50,0};
    const u32 execute[] = {0x08010e4c,0x04b3e040,0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
    memcpy(states, init, sizeof init);
    ranges[0] = 0;
    ranges[1] = sizeof init;
    u32 off = sizeof init;
    for (u32 i = 1; i <= 3; ++i) {
        ranges[2 * i] = off;
        if (i == 3) {
            program(states + off / 4, fraction);
            off += 4 * PREFIX_WORDS;
        }
        memcpy(states + off / 4, execute, sizeof execute);
        if (i == 3) states[off / 4 + 1] |= 1u << 12; /* Second input. */
        off += sizeof execute;
        ranges[2 * i + 1] = off - ranges[2 * i];
    }
    return 1;
}

static float knot(int mag, int negative)
{
    double e = activation_decay(mag * 0x1p-13);
    return activation_unpack(activation_pack((negative ? e : 1) / (1 + e)));
}

/* Use the sigmoid grid's five fraction bits directly on the Q13 codes.
 * Below 2^-7 the linear segment has slope 1/4. The fused instruction
 * multiplies by the interpolated value before rounding the output. */
static float sigmoid(int code)
{
    int mag = code < 0 ? -code : code;
    if (mag < 64) return 0.5f + code * 0x1p-15f;
    int step = 1;
    while (mag >= 64 * step) step *= 2;
    int rem = mag % step;
    float a = knot(mag - rem, code < 0);
    if (!rem) return a;
    float b = knot(mag - rem + step, code < 0);
    return a + (b - a) * ((float)rem / step);
}

int npu_glu_evaluate(u32 rows, u32 cols, u32 fraction, const void *input, void *output)
{
    if (!supported(rows, cols, fraction) || !input || !output) return 0;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (u32 r = 0; r < rows; ++r) {
        for (u32 c = 0; c < cols; c += 2) {
            int16_t a, b;
            memcpy(&a, src + c, 2);
            memcpy(&b, src + cols + c, 2);
            int16_t y = npu_output_code(a * (1 << (fraction - INPUT_FL)) * sigmoid(b));
            memcpy(dst + c, &y, 2);
        }
        src += 2 * cols;
        dst += cols;
    }
    return 1;
}
