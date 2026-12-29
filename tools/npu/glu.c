#include "glu.h"
#include "activation.h"
#include "slice.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;
enum { INIT = 1, LOOP = 5,
       PREFIX_WORDS = NPU_GLU_PREFIX_WORDS };
_Static_assert(PREFIX_WORDS == 2 + 4 * (3 + INIT + LOOP), "GLU program length");

static int supported(u32 rows, u32 cols, unsigned input_fl, unsigned output_fl)
{
    return rows && rows <= 8191 && cols && cols <= 8191 && cols % 2 == 0 &&
           input_fl <= 15 && output_fl <= 15;
}

int npu_glu_sliced(u32 rows, u32 cols)
{
    return cols % 16 == 0 && rows * cols % 256 == 0 && (uint64_t)rows * cols <= UINT16_MAX / 2;
}

/* The stream processor interleaves B and A. One multiplier scales and
 * clamps B, then scales A into output units. The piecewise linear
 * unit supplies the two terms of sigmoid(B) for the next iterations. */
static void program(u32 *p, u32 slot, u32 input_fl, u32 output_fl)
{
    enum { IO, SLOPE, ARG, SCALE, OFFSET, GAIN, PRODUCT = 8, GATE, V11 = 11, V12, PWL = 15 };
    enum { ADD = 1, SUB = 2, MUL = 1, CLAMP = 2, MOVE = 1, IMM = 4, SIGMOID = 2 };
    enum { DELAY = 3, FLUSH = LOOP * DELAY + 1 };
    p[0] = 0x08010e5b;
    p[1] = slot;
    sp_pair(p + 2, INIT | LOOP << 16, 1u << 17);
    /* Ignore the initial scalar and vector writes until the pipeline
     * fills, then drain V11 and V12 during the flush cycles. */
    sp_pair(p + 6, DELAY | FLUSH << 8 | 1u << 16 | 1u << 24,
            2 | 3u << 8 | 2u << 16 | 4u << 24);
    sp_pair(p + 10, 3u << 4 | 1u << 10, 1u << 16 | 1u << 24);

    /* Split a binary32 power of two across the immediate fields. */
    u32 gain = (127 + output_fl - input_fl) << 23;
    sp_pair(p + 14, (gain & 0xffffff) << 4, sp_unit(IMM, GAIN, 0, 0) | (gain >> 24));
    sp_pair(p + 18, sp_unit(CLAMP, ARG, SCALE, IO) << 16 | sp_unit(SUB, V12, OFFSET, ARG), 0);
    sp_pair(p + 22, sp_unit(MUL, SLOPE, PWL, PWL) << 16 | sp_unit(SUB, ARG, PWL, PWL),
            sp_unit(MOVE, V11, SLOPE, IO));
    sp_pair(p + 26, sp_unit(MUL, ARG, GAIN, IO) << 16 | sp_unit(ADD, GATE, PRODUCT, V11), 0);
    sp_pair(p + 30, sp_unit(MUL, IO, V12, GATE) << 16, SIGMOID << 16 | ARG);
    sp_pair(p + 34, sp_unit(MUL, PRODUCT, ARG, SLOPE) << 16, 0);
}

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

/* Two views into a projection or the external input keep the full
 * row pitch. Only a pair of packed SRAM slices has half the pitch. */
enum source { SLICED, PROJECTED, EXTERNAL };
static int descriptor(u32 rows, u32 cols, u32 input_fl, u32 slot, enum source src, u32 *d)
{
    if (!sp_descriptor(SP_MUL, rows, cols / 2, d, NULL)) return 0;
    u32 pitch = src == SLICED ? cols : 2 * cols, plane = rows * pitch;
    /* Exponents 112..127 share SP_MUL's upper exponent bits. */
    u32 scale = 127 - input_fl;
    d[2] = (scale & 31) << 27;
    d[16] = d[32] = plane << 16 | pitch;
    d[26] = (d[26] & 0xffff0000) | (plane >> 16);
    d[27] |= slot << 4;
    d[28] = 3u << 26;
    d[29] = bits((float)INT16_MAX / (1u << input_fl));
    d[30] = bits((float)INT16_MIN / (1u << input_fl));
    d[36] = plane & 0xffff0000;
    if (src == EXTERNAL) {
        d[20] = 0;
    } else {
        d[8] &= ~1u;
        d[13] = d[14] = 0;
        d[19] &= ~(1u << 26);
        d[20] = plane / 64;
        d[21] = 0;
        d[31] |= (src == PROJECTED ? 15u : 2u) << 11;
        d[33] = plane / 32;
        d[35] = 17u << 26;
    }
    return 1;
}

int npu_glu_projection(u32 rows, u32 cols, unsigned input_fl, unsigned output_fl,
                       u32 slot, u32 d[48], u32 prefix[NPU_GLU_PREFIX_WORDS])
{
    if (!prefix || slot > 255 || !supported(rows, cols, input_fl, output_fl) ||
        cols % 16 || rows * cols % 256 || 2 * rows * cols > (512 - 96) * 1024 ||
        !descriptor(rows, cols, input_fl, slot, PROJECTED, d)) return 0;
    program(prefix, slot, input_fl, output_fl);
    return 1;
}

int npu_glu_projection_fl(const u32 d[48])
{
    unsigned exponent = d[2] >> 27 | ((d[15] >> 28) & 3) << 5 | ((d[27] >> 30) & 1) << 7;
    return 127 - (int)exponent;
}

int npu_glu_lower(u32 rows, u32 cols, unsigned input_fl, unsigned output_fl, u32 *d,
                  u32 *operations, u32 *patches, u32 *ranges, u32 *states, u32 *sram)
{
    if (!supported(rows, cols, input_fl, output_fl) ||
        !d || !operations || !patches || !ranges || !states || !sram) return 0;

    const u32 last = UINT32_MAX, command = 20 + 4 * PREFIX_WORDS;
    const u32 steps = npu_glu_sliced(rows, cols) ? 3 : 1;
    if (steps == 3) {
        const u32 plane = rows * cols, a = 96 * 1024, b = a + plane, end = b + plane;
        *sram = npu_slice_half(d, rows, cols, end);
        memcpy(d + 48, d, 48 * sizeof(*d));
        if (!descriptor(rows, cols, input_fl, 0, SLICED, d + 96)) return 0;
        const u32 ops[][8] = {
            {8,0,0,1,1,4,0,0},{8,1,1,2,5,4,0,1},{6,2,2,3,9,6,0,2}
        };
        const u32 patch[][7] = {
            {1,20,8,last},
            {0,20,0,0,0,1},{1,24,1},{1,28,8,last,a},{1,76,8,last,b,1},
            {0,20,0,0,0,1},{1,24,1,0,cols},{1,28,8,last,b},{1,76,8,last,end,1},
            {0,command,0,0,0,1},{1,136,8,last,a},{1,140,8,last,b,1},
            {1,24,8,last,b},{1,84,8,last,end,1},{1,28,2}
        };
        memcpy(operations + 8, ops, sizeof ops);
        memcpy(patches, patch, sizeof patch);
    } else {
        /* Each half-row of INT16 values spans cols bytes. The gate
         * reads B first and A second, both from the same input. */
        if (!descriptor(rows, cols, input_fl, 0, EXTERNAL, d)) return 0;
        *sram = d[14];
        const u32 op[] = {6,0,0,1,1,4,0,0};
        const u32 patch[][7] = {
            {1,20,8,last},{0,command,0,0,0,1},{1,136,1},{1,24,1,0,cols},{1,28,2}
        };
        memcpy(operations + 8, op, sizeof op);
        memcpy(patches, patch, sizeof patch);
    }

    const u32 init[] = {0x0801028a,0x11,0x08010e13,2,0x08010e4e,0,0x08010e4f,0,0x08010e50,0};
    const u32 execute[] = {0x08010e4c,0x04b3e040,0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
    memcpy(states, init, sizeof init);
    ranges[0] = 0;
    ranges[1] = sizeof init;
    u32 off = sizeof init;
    for (u32 i = 1; i <= steps; ++i) {
        ranges[2 * i] = off;
        if (i == steps) {
            program(states + off / 4, 0, input_fl, output_fl);
            off += 4 * PREFIX_WORDS;
        }
        memcpy(states + off / 4, execute, sizeof execute);
        if (i == steps) states[off / 4 + 1] |= 1u << 12; /* Second input. */
        off += sizeof execute;
        ranges[2 * i + 1] = off - ranges[2 * i];
    }
    return 1;
}

static float knot(int mag, int negative)
{
    double e = activation_decay(mag * 0x1p-15);
    return activation_unpack(activation_pack((negative ? e : 1) / (1 + e)));
}

/* Use the sigmoid grid's five fraction bits directly on a Q15 grid.
 * Below 2^-7 the linear segment has slope 1/4. The fused instruction
 * multiplies by the interpolated value before rounding the output. */
static float sigmoid(int code)
{
    int mag = code < 0 ? -code : code;
    if (mag < 256) return 0.5f + code * 0x1p-17f;
    int step = 1;
    while (step <= mag / 64) step *= 2;
    int rem = mag % step;
    float a = knot(mag - rem, code < 0);
    if (!rem) return a;
    float b = knot(mag - rem + step, code < 0);
    return a + (b - a) * ((float)rem / step);
}

int npu_glu_evaluate(u32 rows, u32 cols, unsigned input_fl, unsigned output_fl,
                     const void *input, void *output)
{
    if (!supported(rows, cols, input_fl, output_fl) || !input || !output) return 0;
    float gain = (float)(1u << output_fl) / (1u << input_fl);
    int grid = 1 << (15 - input_fl);
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (u32 r = 0; r < rows; ++r) {
        for (u32 c = 0; c < cols; c += 2) {
            int16_t a, b;
            memcpy(&a, src + c, 2);
            memcpy(&b, src + cols + c, 2);
            int16_t y = npu_output_code(a * gain * sigmoid(b * grid));
            memcpy(dst + c, &y, 2);
        }
        src += 2 * cols;
        dst += cols;
    }
    return 1;
}
