#include "relative.h"
#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* ALU and branch fields follow Mesa's etnaviv.xml. FP32 image mode and
 * its uniform store flag are inferred for this target. */
enum { ADD = 1, MOV = 9, BRANCH = 0x16, LOAD = 0x34, STORE = 0x35,
       CLAMP = 0x36, IMAD = 0x4c, AND = 0x5d };
enum { TEMP = 0, UNIFORM = 2, IMMEDIATE = 7, F32 = 0, I32 = 1 };
enum { X = 1, Y = 2, Z = 4, W = 8, XXXX = 0, XYYY = 0x54, YYYY = 0x55,
       XYZZ = 0xa4, ZZZZ = 0xaa, XYZW = 0xe4, WWWW = 0xff };
enum { INPUT = 0, PADS = 2, FILL = 3, OUTPUT = 4, LIMIT = 6 };

static void move_xy(u32 *p, u32 dst, u32 src)
{
    shader_instruction(p, MOV, I32, dst, X | Y);
    shader_source(p, 2, TEMP, src, XYYY);
}

static void immediate(u32 *p, u32 value, int is_unsigned)
{
    shader_source(p, 2, IMMEDIATE, value & 511, (value >> 9) & 255);
    /* The low/high-half selector separates the sign from bits 17-18. */
    p[3] |= (value >> 17 & 3) << 22 | (value >> 19 & 1) << 25 | (is_unsigned ? 4u : 2u) << 25;
}

/* Compute the byte address for plane z, clamping the output head to
 * [0, depth-1]. The padded and copied paths use different temporaries. */
static u32 *destination(u32 *p, int fill)
{
    u32 tmp = fill ? 0 : 1, addr = fill ? 0 : 2;
    if (fill) {
        move_xy(p, addr, 1);
        p += 4;
    }
    shader_instruction(p, AND, I32, tmp, W);
    shader_source(p, 0, UNIFORM, OUTPUT + 1, YYYY);
    immediate(p, UINT16_MAX, 1);
    shader_instruction(p + 4, ADD, I32, tmp, W);
    shader_source(p + 4, 0, TEMP, tmp, WWWW);
    immediate(p + 4, UINT32_MAX, 0);
    shader_instruction(p + 8, CLAMP, I32, tmp, W);
    p[9] |= 1u << 10;
    shader_source(p + 8, 0, TEMP, 1, ZZZZ);
    shader_source(p + 8, 1, TEMP, tmp, WWWW);
    immediate(p + 8, 0, 0);
    shader_instruction(p + 12, IMAD, I32, addr, Z);
    shader_source(p + 12, 0, UNIFORM, OUTPUT + 1, XXXX);
    shader_source(p + 12, 1, TEMP, tmp, WWWW);
    shader_source(p + 12, 2, UNIFORM, OUTPUT, XXXX);
    p += 16;
    if (!fill) {
        move_xy(p, addr, 1);
        p += 4;
    }
    shader_instruction(p, STORE, F32, fill ? addr : UINT32_MAX, 15);
    p[1] = 1u << 10; /* Packed image transfer with denormals. */
    shader_source(p, 0, UNIFORM, OUTPUT, XYZW);
    shader_source(p, 1, TEMP, addr, XYZZ);
    if (fill) {
        p[0] |= 1u << 8;
        shader_source(p, 2, UNIFORM, FILL, WWWW);
    } else shader_source(p, 2, TEMP, 0, XYZW);
    return p + 4;
}

static void program(u32 *p)
{
    enum { GE = 3, NEGATIVE = 15, END = RELATIVE_CODE_BYTES / 16, ZERO = END - 6 };
    /* Preserve output coordinates in t1 and subtract left/top pads
     * into t2. Any source coordinate out of bounds selects the fill. */
    shader_instruction(p, MOV, I32, 1, X | Y | Z);
    shader_source(p, 2, TEMP, 0, XYZZ);
    p += 4;
    for (u32 axis = 0; axis < 2; ++axis, p += 4) {
        shader_instruction(p, ADD, I32, 2, 1u << axis);
        shader_source(p, 0, TEMP, 0, axis ? YYYY : XXXX);
        shader_source(p, 2, UNIFORM, axis ? FILL : PADS, axis ? XXXX : WWWW);
        p[3] |= 1u << 22; /* negate source two */
    }
    for (u32 axis = 0; axis < 2; ++axis) {
        u32 swizzle = axis ? YYYY : XXXX;
        for (u32 upper = 0; upper < 2; ++upper, p += 4) {
            shader_instruction(p, BRANCH, I32, UINT32_MAX, 0);
            p[0] |= (upper ? GE : NEGATIVE) << 6;
            shader_source(p, 0, TEMP, 2, swizzle);
            if (upper) shader_source(p, 1, UNIFORM, LIMIT, swizzle);
            p[3] |= ZERO << 7;
        }
    }
    shader_instruction(p, IMAD, I32, 0, Z);
    shader_source(p, 0, UNIFORM, INPUT + 1, XXXX);
    shader_source(p, 1, TEMP, 0, ZZZZ);
    shader_source(p, 2, UNIFORM, INPUT, XXXX);
    move_xy(p + 4, 0, 2);
    shader_instruction(p + 8, LOAD, F32, 0, 15);
    p[9] = 1u << 10; /* Packed image transfer with denormals. */
    shader_source(p + 8, 0, UNIFORM, INPUT, XYZW);
    shader_source(p + 8, 1, TEMP, 0, XYZZ);
    immediate(p + 8, 0, 1);
    p = destination(p + 12, 0);
    shader_instruction(p, BRANCH, F32, UINT32_MAX, 0);
    p[3] = END << 7;
    destination(p + 4, 1);
}

static u32 *image(u32 *p, u32 slot, u32 width, u32 height, u32 heads)
{
    u32 data[] = {0, 4 * width, height << 16 | width, 0x44405032,
                  4 * width * height, heads, 0, 0};
    p = shader_uniform(p, slot * 4, data);
    return shader_uniform(p, slot * 4 + 4, data + 4);
}

static int supported(u32 heads, u32 frames)
{
    /* The shader writes four columns by two rows per group. NT double
     * buffers a T by T tile in each half of the 416 KiB working SRAM.
     * The pool holds 256 bytes of prefix, two planes per head and a
     * 1 KiB tail. Limit the plane count to the NT field. */
    if (!heads || heads > 8191 || !frames || frames % 2 || frames > 8191 ||
        4 * frames * frames > (512 - 96) * 1024 / 4) return 0;
    return heads <= (UINT32_MAX - 1280) / (4 * frames * (4 * frames - 1));
}

int relative_lower(u32 heads, u32 frames, u32 code[RELATIVE_PROGRAM_WORDS],
                   u32 state[RELATIVE_STATE_BYTES / 4], u32 descriptors[3 * 48])
{
    if (!code || !state || !descriptors || !supported(heads, frames)) return 0;
    memset(code, 0, RELATIVE_PROGRAM_WORDS * sizeof *code);
    program(code);
    u32 width = 2 * frames - 1;
    u32 *p = image(shader_prologue(state), INPUT, width, frames, heads);
    p = shader_uniform(p, 4 * PADS, (u32[]){4,4,1,1});
    p = shader_uniform(p, 4 * FILL, (u32[]){0,0,0,0});
    p = image(p, OUTPUT, width + 1, frames, heads);
    *p++ = 0x0801d800 + 4 * LIMIT;
    *p++ = width;
    *p++ = 0x0801d800 + 4 * LIMIT + 1;
    *p++ = frames;
    shader_dispatch_group(shader_setup(p), RELATIVE_CODE_BYTES / 16, 3, 1, 2, 1,
                          (width + 1) / 4, frames / 2, heads);
    relative_slices(heads, frames, descriptors);
    return 1;
}

int relative_run(u32 heads, u32 frames, const void *input, void *output)
{
    if (!input || !output || !supported(heads, frames)) return 0;
    const uint8_t *src = input;
    uint8_t *dst = output;
    /* Skip T padded elements and then advance 2T-1 per query. Relative
     * to the original row this is column T-1-r, never a padding cell. */
    for (u32 h = 0; h < heads; ++h)
        for (u32 r = 0; r < frames; ++r) {
            memcpy(dst, src + 4 * (frames - 1 - r), 4 * frames);
            dst += 4 * frames;
            src += 4 * (2 * frames - 1);
        }
    return 1;
}
