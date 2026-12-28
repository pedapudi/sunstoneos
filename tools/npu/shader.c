#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* The 128-bit ALU layout, split opcode and operand fields follow Mesa
 * src/etnaviv/isa/etnaviv.xml. The lane converter and image mode fields
 * are inferred for this target's eight-half image operations only. */
enum { MAD = 2, FLOOR = 0x25, LANES = 0x45, CONVERT = 0x72,
       IMAGE_LOAD = 0x79, IMAGE_STORE = 0x7a };
enum { TEMP = 0, UNIFORM = 2, CONTROL = 4, IMMEDIATE = 7 };
enum { XYZW = 0xe4, XYYY = 0x54, F32 = 0, F16 = 4, I16 = 5 };
enum { INPUT = 0, OUTPUT = 2, UNPACK_LOW = 4, UNPACK_HIGH = 8,
       AFFINE = 12, PACK = 13, UNIFORMS = 17 };

void shader_instruction(u32 *p, u32 op, u32 type, u32 dst, u32 mask)
{
    p[0] = (op & 63) | mask << 23;
    if (dst != UINT32_MAX) p[0] |= 1u << 12 | dst << 16;
    p[1] = (op == CONVERT ? 2u : 4u) | (type >> 2) << 21; /* nearest-even conversion */
    p[2] = (op >> 6) << 16 | (type & 3) << 30;
    p[3] = 0;
}

void shader_source(u32 *p, unsigned slot, u32 group, u32 reg, u32 swizzle)
{
    if (slot == 0) {
        p[1] |= 1u << 11 | reg << 12 | swizzle << 22;
        p[2] |= group << 3;
    } else if (slot == 1) {
        p[2] |= 1u << 6 | reg << 7 | swizzle << 17;
        p[3] |= group;
    } else {
        p[3] |= 1u << 3 | reg << 4 | swizzle << 14 | group << 28;
    }
}

static void image(u32 *p, int store)
{
    shader_instruction(p, store ? IMAGE_STORE : IMAGE_LOAD, I16, store ? UINT32_MAX : 1, 0);
    p[0] |= 7u << 27 | (store ? 1u << 11 : 0);
    shader_source(p, 0, UNIFORM, store ? OUTPUT : INPUT, XYZW);
    shader_source(p, 1, TEMP, 0, XYYY); /* dispatch coordinates */
    if (store) shader_source(p, 2, TEMP, 1, XYZW);
    else {
        shader_source(p, 2, IMMEDIATE, 0, 0);
        p[3] |= 2u << 25; /* signed zero */
    }
}

static void lanes(u32 *p, u32 dst, u32 control)
{
    int pack = control == PACK;
    shader_instruction(p, LANES, pack ? F16 : F32, dst, 0);
    p[0] |= (pack ? 23u : 19u) << 27 | (pack ? 3u : 2u) << 13;
    if (pack) p[0] |= 1u << 11;
    p[1] |= 1u << 5;
    shader_source(p, 0, TEMP, pack ? 2 : 1, 0);
    shader_source(p, 1, TEMP, 1, XYZW);
    shader_source(p, 2, CONTROL, control, XYZW);
}

static void affine(u32 *p, u32 component)
{
    /* Replicate a uniform component over xyzw. Each pair holds scale
     * and offset, in input and output order. */
    for (u32 r = 2; r; --r, p += 4) {
        shader_instruction(p, MAD, F32, r, 15);
        shader_source(p, 0, TEMP, r, XYZW);
        shader_source(p, 1, UNIFORM, AFFINE, 0x55 * component);
        shader_source(p, 2, UNIFORM, AFFINE, 0x55 * (component + 1));
    }
}

static void program(u32 *p)
{
    /* Load eight half codes into t1. Extract the low four into t2
     * before reusing t1 for the high four. Interleave the independent
     * vectors at each stage to keep the ALU pipeline busy. */
    image(p, 0);
    lanes(p + 4, 2, UNPACK_LOW);
    lanes(p + 8, 1, UNPACK_HIGH);
    affine(p + 12, 0);
    p += 20;
    for (u32 r = 2; r; --r, p += 4) {
        shader_instruction(p, FLOOR, F32, r, 15);
        shader_source(p, 2, TEMP, r, XYZW);
    }
    affine(p, 2);
    p += 8;
    for (u32 r = 2; r; --r, p += 4) {
        shader_instruction(p, CONVERT, F16, r, 15);
        shader_source(p, 0, TEMP, r, XYZW);
        shader_source(p, 1, IMMEDIATE, 0, 0);
        p[2] |= 4u << 27; /* unsigned zero */
    }
    lanes(p, 1, PACK);
    image(p + 4, 1);
}

/* Each lane selects one half and multiplies it by binary16 one.
 * Widening uses alternating slots. Packing picks the low half of each
 * converted word, switching source vectors after four lanes. */
static void mapping(u32 *m, u32 start, int pack)
{
    m[7] = 1u << 8;
    for (u32 lane = 0; lane < (pack ? 8u : 4u); ++lane) {
        u32 slot = pack ? lane : 2 * lane;
        m[0] |= 1u << (4 * slot);
        if (pack && lane >= 4) m[1] |= 1u << (4 * slot);
        m[2 + slot / 4] |= (pack ? 2 * (lane % 4) : start + lane) << (8 * (slot % 4));
        m[4] |= 2u << (4 * slot);
        m[8 + slot] = 0x3c00;
    }
}

int shader_floor(u32 elements, u32 code[SHADER_FLOOR_PROGRAM_WORDS],
                 u32 state[SHADER_FLOOR_STATE_BYTES / 4])
{
    if (!code || !state || !elements || elements >= 65536 || elements % 32) return 0;
    memset(code, 0, SHADER_FLOOR_PROGRAM_WORDS * sizeof *code);
    program(code);

    u32 uniform[UNIFORMS * 4] = {0};
    for (u32 i = INPUT; i <= OUTPUT; i += 2) {
        u32 *d = uniform + 4 * i;
        d[1] = d[4] = elements * 2;
        d[2] = (1u << 16) | elements;
        d[3] = 0x44404071; /* single row of half codes */
        d[5] = 1;
        d[6] = 0x10dd10b0;
    }
    mapping(uniform + 4 * UNPACK_LOW, 0, 0);
    mapping(uniform + 4 * UNPACK_HIGH, 4, 0);
    uniform[4 * AFFINE] = uniform[4 * AFFINE + 2] = 0x3f800000; /* unit scales */
    mapping(uniform + 4 * PACK, 0, 1);

    u32 *p = shader_prologue(state);
    for (u32 i = 0; i < UNIFORMS; ++i) p = shader_uniform(p, i * 4, uniform + i * 4);
    shader_dispatch(shader_setup(p), SHADER_FLOOR_CODE_BYTES / 16, 3, 1, elements / 32, 1, 1);
    return 1;
}

/* Register order and pinned sync values follow the loader's shader
 * grammar. Each vec4 uniform packet ends with one alignment word. */
enum { NOP = 0x18000000, STALL = 0x48000000, TOKEN = 0x701 };

u32 *shader_prologue(u32 *p)
{
    const u32 prologue[] = {0x08015580,2,0x08010e02,TOKEN,STALL,TOKEN};
    memcpy(p, prologue, sizeof prologue);
    return p + sizeof prologue / 4;
}

u32 *shader_uniform(u32 *p, u32 offset, const u32 data[4])
{
    p[0] = 0x0804d800 + offset;
    memcpy(p + 1, data, 16);
    p[5] = NOP;
    return p + 6;
}

u32 *shader_setup(u32 *p)
{
    const u32 setup[] = {0x080102a4,0, 0x08010420,0, 0x08010416,0, 0x08010409,0};
    memcpy(p, setup, sizeof setup);
    return p + sizeof setup / 4;
}

void shader_dispatch(u32 *p, u32 count, u32 temps, u32 dimensions, u32 gx, u32 gy, u32 gz)
{
    u32 y = dimensions > 1 ? 4 : 1, z = dimensions > 2 ? 4 : 1;
    const u32 setup[] = {
        0x0801021f,0,
        0x08010424,count, 0x0801040a,0, 0x08015580,2, 0x0801021a,1,
        0x08010425,count-1, 0x08010427,0, 0x08030402,0x1f01,temps,0xf00,
        0x08010228,0, 0x0801028c,0x100, 0x08010e07,0, 0x0801040c,0,
        0x0801020c,0x0f3f0000, 0x08010201,1, 0x080102aa,0, 0x08010e22,0x007f0000,
        0x08010412,0, 0x08010e27,0, 0x08010240,0x03000003, 0x08010249,0,
        0x0801022e,0x80, 0x08010247,y * z, 0x0801024b,0, 0x0801024d,0, 0x0801024f,0,
        0x08010256,8, 0x08010257,1, 0x08010258,1,
        0x08060250,gx - 1,gy - 1,gz - 1,3,y - 1,z - 1,NOP,
        0x08010248,0xbadabeeb, 0x08010e03,0x24, 0x08010e02,TOKEN, STALL,TOKEN
    };
    _Static_assert(sizeof setup == 74 * sizeof *p, "shader dispatch size");
    memcpy(p, setup, sizeof setup);
}

int shader_floor_evaluate(uint16_t input, int16_t *out)
{
    unsigned exponent = (input >> 10) & 31, negative = input >> 15;
    if (!out || exponent == 31) return 0;
    /* The lane converter flushes subnormals, and the zero offsets
     * normalize both signed zeros. Above 2^10 every half is integral. */
    if (exponent < 15) input = exponent && negative ? 0xbc00 : 0;
    else if (exponent < 25) {
        unsigned unit = 1u << (25 - exponent);
        input = (input + (negative ? unit - 1 : 0)) & ~(unit - 1);
    }
    *out = (int16_t)input;
    return 1;
}
