#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* The 128-bit ALU layout, split opcode and operand fields follow Mesa
 * src/etnaviv/isa/etnaviv.xml. The lane converter and image mode fields
 * are inferred for this target's eight-half image operations only. */
enum { MAD = 2, MUL = 3, EXP2 = 0x11, SIN = 0x22, FLOOR = 0x25, LANES = 0x45, CONVERT = 0x72,
       IMAGE_LOAD = 0x79, IMAGE_STORE = 0x7a };
enum { TEMP = 0, UNIFORM = 2, CONTROL = 4, IMMEDIATE = 7 };
enum { XYZW = 0xe4, XYYY = 0x54, F32 = 0, F16 = 4, I16 = 5 };
/* Uniform vector indices. Exp inserts a scale before the lane maps. */
enum { INPUT = 0, OUTPUT = 2, SCALE = 4, UNPACK_LOW = 4, UNPACK_HIGH = 8,
       PACK = 13, UNIFORMS = 17 };
enum { LOG2_E = 0x3fb8aa3b, INV_PI = 0x3ea2f983 };

u32 shader_code_bytes(enum shader_op op)
{
    u32 count = op == SHADER_FLOOR ? 13 : op == SHADER_EXP ? 21 : op == SHADER_SIN ? 25 : 0;
    return count * 16;
}

u32 shader_program_words(enum shader_op op)
{
    return ((shader_code_bytes(op) + 255) / 256) * 64;
}

u32 shader_state_bytes(enum shader_op op)
{
    if (!shader_code_bytes(op)) return 0;
    /* An extra scalar uniform for log2(e) or 1/pi adds two words. */
    return (6 + 6 * UNIFORMS + 8 + 74 + 2 * (op != SHADER_FLOOR)) * 4;
}

u32 shader_patch_program(enum shader_op op)
{
    /* The program pointer follows the first five words of dispatch. */
    u32 bytes = shader_state_bytes(op);
    return bytes ? bytes - (74 - 5) * 4 : 0;
}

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

static void lanes(u32 *p, u32 dst, u32 control, u32 low, u32 high)
{
    int pack = low != high;
    shader_instruction(p, LANES, pack ? F16 : F32, dst, 0);
    p[0] |= (pack ? 23u : 19u) << 27 | (pack ? 3u : 2u) << 13;
    if (pack) p[0] |= 1u << 11;
    p[1] |= 1u << 5;
    shader_source(p, 0, TEMP, low, 0);
    shader_source(p, 1, TEMP, high, XYZW);
    shader_source(p, 2, CONTROL, control, XYZW);
}

static void scalar(u32 *p, unsigned slot, u32 word)
{
    shader_source(p, slot, UNIFORM, word / 4, 0x55 * (word % 4));
}

static void affine(u32 *p, u32 dst, u32 src, u32 scale, u32 offset)
{
    shader_instruction(p, MAD, F32, dst, 15);
    shader_source(p, 0, TEMP, src, XYZW);
    scalar(p, 1, scale);
    scalar(p, 2, offset);
}

/* Base-2 exponential takes x log2(e). The two-component SIN takes
 * x/pi and returns two factors per lane (Mesa etnaviv_nir.c).
 * Multiply even and odd components into each pair of output lanes. */
static u32 *transcendental(u32 *p, u32 src, int sine)
{
    shader_instruction(p, MUL, F32, src, 15);
    shader_source(p, 0, TEMP, src, XYZW);
    scalar(p, 1, sine ? UNIFORMS * 4 + 2 : SCALE * 4);
    p += 4;
    for (u32 i = 0; i < 4; ++i) {
        u32 tmp = sine && i >= 2 ? 4 : src + 1;
        shader_instruction(p, sine ? SIN : EXP2, F32, tmp, sine ? 3u << (2 * (i % 2)) : 1u << i);
        if (sine) p[1] |= 1; /* round toward zero */
        shader_source(p, 2, TEMP, src, i * 0x55);
        p += 4;
        if (sine && i % 2) {
            shader_instruction(p, MUL, F32, src + 1, 3u << (i - 1));
            shader_source(p, 0, TEMP, tmp, i == 1 ? 0xa8 : 0x80);
            shader_source(p, 1, TEMP, tmp, i == 1 ? 0xfd : 0xd5);
            p += 4;
        }
    }
    return p;
}

void shader_convert_half(u32 *p, u32 r)
{
    shader_instruction(p, CONVERT, F16, r, 15);
    shader_source(p, 0, TEMP, r, XYZW);
    shader_source(p, 1, IMMEDIATE, 0, 0);
    p[2] |= 4u << 27; /* unsigned zero */
}

static void program(enum shader_op op, u32 *p, u32 scale)
{
    /* Load eight half codes into t1. Extract the low four into t2
     * before reusing t1 for the high four. The in-place Floor keeps
     * that order. The scalar instructions instead write t3 and t2,
     * so we can reclaim t1 for the low result at the output scale. */
    u32 extra = op == SHADER_EXP;
    image(p, 0);
    lanes(p + 4, 2, UNPACK_LOW + extra, 1, 1);
    lanes(p + 8, 1, UNPACK_HIGH + extra, 1, 1);
    affine(p + 12, 2, 2, scale, scale + 1);
    affine(p + 16, 1, 1, scale, scale + 1);
    p += 20;
    for (u32 r = 2; r; --r) {
        if (op == SHADER_FLOOR) {
            shader_instruction(p, FLOOR, F32, r, 15);
            shader_source(p, 2, TEMP, r, XYZW);
            p += 4;
        } else p = transcendental(p, r, op == SHADER_SIN);
    }
    u32 low = op == SHADER_FLOOR ? 2 : 1, high = 3 - low;
    u32 offset = extra ? PACK * 4 : scale + 3;
    affine(p, low, op == SHADER_FLOOR ? 2 : 3, scale + 2, offset);
    affine(p + 4, high, op == SHADER_FLOOR ? 1 : 2, scale + 2, offset);
    p += 8;
    for (u32 i = 0; i < 2; ++i, p += 4) {
        u32 r = i ? high : low;
        shader_convert_half(p, r);
    }
    lanes(p, 1, PACK + extra, low, high);
    image(p + 4, 1);
}

/* Each lane selects one half and multiplies it by binary16 one.
 * Widening uses alternating slots. Packing picks the low half of each
 * converted word, switching source vectors after four lanes. */
void shader_half_mapping(u32 *m, u32 start, int pack)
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

int shader_elementwise(enum shader_op op, u32 width, u32 rows, u32 *code, u32 *state)
{
    u32 bytes = shader_code_bytes(op);
    if (!bytes || !code || !state || !width || !rows || width > UINT16_MAX ||
        rows > UINT16_MAX || width * rows > UINT32_MAX / 2) return 0;
    /* Exp places log2(e) beside the input scale, so the fourth
     * affine constant travels in a separate scalar packet. */
    u32 extra = op == SHADER_EXP;
    u32 scale = extra ? SCALE * 4 + 1 : (PACK - 1) * 4;
    memset(code, 0, shader_program_words(op) * sizeof *code);
    program(op, code, scale);

    u32 uniform[(UNIFORMS + 1) * 4] = {0};
    for (u32 i = INPUT; i <= OUTPUT; i += 2) {
        u32 *d = uniform + 4 * i;
        d[1] = width * 2;
        d[2] = rows << 16 | width;
        d[3] = 0x44404071 | (rows > 1 ? 1u << 12 : 0);
        d[4] = d[1] * rows;
        d[5] = 1;
        d[6] = 0x10dd10b0;
    }
    if (extra) uniform[SCALE * 4] = LOG2_E;
    shader_half_mapping(uniform + 4 * (UNPACK_LOW + extra), 0, 0);
    shader_half_mapping(uniform + 4 * (UNPACK_HIGH + extra), 4, 0);
    uniform[scale] = uniform[scale + 2] = 0x3f800000;
    shader_half_mapping(uniform + 4 * (PACK + extra), 0, 1);

    u32 *p = shader_prologue(state);
    for (u32 i = 0; i < UNIFORMS + extra; ++i) {
        if (extra && i == PACK) {
            *p++ = 0x0801d800 + i * 4;
            *p++ = 0;
        } else p = shader_uniform(p, i * 4, uniform + i * 4);
    }
    p = shader_setup(p);
    if (op == SHADER_SIN) {
        *p++ = 0x0801d800 + UNIFORMS * 4 + 2;
        *p++ = INV_PI;
    }
    u32 temps = op == SHADER_FLOOR ? 3 : op == SHADER_EXP ? 4 : 5;
    /* The image width masks a partial vector. Issue only complete row groups. */
    u32 y = rows % 4 == 0 ? 4 : rows % 2 == 0 ? 2 : 1;
    shader_dispatch_group(p, bytes / 16, temps, 8, y, 1, (width + 31) / 32, rows / y, 1);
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
    shader_dispatch_group(p, count, temps, 8, dimensions > 1 ? 4 : 1, dimensions > 2 ? 4 : 1,
                          gx, gy, gz);
}

void shader_dispatch_group(u32 *p, u32 count, u32 temps, u32 lanes, u32 y, u32 z,
                           u32 gx, u32 gy, u32 gz)
{
    const u32 setup[] = {
        0x0801021f,0,
        0x08010424,count, 0x0801040a,0, 0x08015580,2, 0x0801021a,1,
        0x08010425,count-1, 0x08010427,0, 0x08030402,0x1f01,temps,0xf00,
        0x08010228,0, 0x0801028c,0x100, 0x08010e07,0, 0x0801040c,0,
        0x0801020c,0x0f3f0000, 0x08010201,1, 0x080102aa,0, 0x08010e22,0x007f0000,
        0x08010412,0, 0x08010e27,0, 0x08010240,0x03000003, 0x08010249,0,
        0x0801022e,0x80, 0x08010247,y * z, 0x0801024b,0, 0x0801024d,0, 0x0801024f,0,
        0x08010256,lanes, 0x08010257,1, 0x08010258,1,
        0x08060250,gx - 1,gy - 1,gz - 1,3,y - 1,z - 1,NOP,
        0x08010248,0xbadabeeb, 0x08010e03,0x24, 0x08010e02,TOKEN, STALL,TOKEN
    };
    _Static_assert(sizeof setup == 74 * sizeof *p, "shader dispatch size");
    memcpy(p, setup, sizeof setup);
}

static float from_bits(u32 bits)
{
    float x;
    memcpy(&x, &bits, 4);
    return x;
}

/* Model the mathematical scalar operations after the shader's binary32
 * scale. No native approximation coefficients are assumed. Reduce to
 * +/- half a unit so the tail of each Taylor series is below 1e-12. */
static float transcendental_value(enum shader_op op, float input, enum npu_sin_mode mode)
{
    float scaled = input * from_bits(op == SHADER_EXP ? LOG2_E : INV_PI);
    if (op == SHADER_EXP) {
        if (scaled >= 16) return 65504;
        if (scaled < -14) return 0;
    }
    int n = (int)(scaled + (scaled < 0 ? -0.5 : 0.5));
    double fraction = (double)scaled - n;
    double y = 1;
    if (op == SHADER_EXP) {
        double x = fraction * 0.69314718055994530942;
        for (int i = 12; i; --i) y = 1 + x * y / i;
        return (float)(y * from_bits((u32)(n + 127) << 23));
    }
    const double pi = 3.14159265358979323846;
    double x = fraction * pi;
    for (int i = 17; i > 1; i -= 2) y = 1 - x * x * y / (i * (i - 1));
    if (mode == NPU_SIN_DEVICE) {
        /* The paired SIN returns a signed gain and twice the distance
         * to the nearest integer. For r = |fraction|, the gain magnitude
         * is sin(pi*r)/(2*r) = pi/2 times the sinc series above.
         * Keep the sign of the fraction on the second operand.
         * The gain can differ in its low bit before half conversion. */
        float gain = (float)((pi / 2) * y);
        float twice = (float)(2 * fraction);
        return (n % 2 ? -gain : gain) * twice;
    }
    /* SDK SIN encodes round-toward-zero. A cast can round away from
     * zero at a half-way boundary for the later binary16 conversion. */
    double result = n % 2 ? -x * y : x * y;
    float rounded = (float)result;
    if (result < 0 ? rounded < result : rounded > result) {
        u32 bits;
        memcpy(&bits, &rounded, 4);
        rounded = from_bits(bits - 1);
    }
    return rounded;
}

int16_t shader_narrow(float value)
{
    /* Narrow to half, ties to even. The lane converter saturates
     * overflow and flushes both input and output subnormals. */
    u32 bits;
    memcpy(&bits, &value, 4);
    u32 mag = bits & 0x7fffffff;
    mag = (mag + 4095 + ((mag >> 13) & 1)) >> 13;
    return mag < (113u << 10) ? 0 : mag >= (143u << 10) ? 0x7bff :
           (int16_t)((mag - (112u << 10)) | ((bits >> 31) << 15));
}

int shader_evaluate(enum shader_op op, uint16_t input, int16_t *out, enum npu_sin_mode mode)
{
    unsigned exponent = (input >> 10) & 31, negative = input >> 15;
    if (!out || exponent == 31) return 0;
    if (op == SHADER_EXP || op == SHADER_SIN) {
        u32 mag = exponent ? ((input & 0x7fff) + (112u << 10)) << 13 : 0;
        float x = from_bits(mag | negative << 31);
        float value = transcendental_value(op, x, mode);
        *out = shader_narrow(value);
        return 1;
    }
    if (op != SHADER_FLOOR) return 0;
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
