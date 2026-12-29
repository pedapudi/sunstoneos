#include "shader.h"
#include <string.h>

typedef uint32_t u32;

/* The 128-bit ALU layout, split opcode and operand fields follow Mesa
 * src/etnaviv/isa/etnaviv.xml. The lane converter and image mode fields
 * are inferred for this target's eight-half image operations only. */
enum { ADD = 1, MAD = 2, MUL = 3, MOV = 9, SELECT = 15, OR = 0x5c, EXP2 = 0x11, SIN = 0x22, FLOOR = 0x25, LANES = 0x45, CONVERT = 0x72,
       IMAGE_LOAD = 0x79, IMAGE_STORE = 0x7a };
enum { TEMP = 0, UNIFORM = 2, CONTROL = 4, IMMEDIATE = 7 };
enum { XYZW = 0xe4, XYYY = 0x54, F32 = 0, I32 = 1, F16 = 4, I16 = 5 };
/* Uniform vector indices. Exp inserts a scale before the lane maps. */
enum { INPUT = 0, OUTPUT = 2, SCALE = 4, UNPACK_LOW = 4, UNPACK_HIGH = 8,
       PACK = 13, UNIFORMS = 17 };
enum { LOG2_E = 0x3fb8aa3b, INV_PI = 0x3ea2f983 };

u32 shader_code_bytes(enum shader_op op)
{
    u32 count = op == SHADER_FLOOR ? 13 : op == SHADER_REFERENCE_EXP ? 21 : op == SHADER_REFERENCE_SIN ? 25 :
                op == SHADER_EXP ? 45 : op == SHADER_SIN ? 53 : 0;
    return count * 16;
}

u32 shader_program_words(enum shader_op op)
{
    return ((shader_code_bytes(op) + 255) / 256) * 64;
}

u32 shader_state_bytes(enum shader_op op)
{
    if (!shader_code_bytes(op)) return 0;
    /* A scalar packet adds two words. Each polynomial adds three vec4 packets. */
    return (6 + 6 * UNIFORMS + 8 + 74 + 2 * (op != SHADER_FLOOR) +
            3 * 6 * (op == SHADER_EXP || op == SHADER_SIN)) * 4;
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

static void image(u32 *p, int store, u32 port, u32 reg)
{
    shader_instruction(p, store ? IMAGE_STORE : IMAGE_LOAD, I16, store ? UINT32_MAX : reg, 0);
    p[0] |= 7u << 27 | (store ? 1u << 11 : 0);
    shader_source(p, 0, UNIFORM, port, XYZW);
    shader_source(p, 1, TEMP, 0, XYYY); /* dispatch coordinates */
    if (store) shader_source(p, 2, TEMP, reg, XYZW);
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

/* Bias removal, biased constant term, binary32 1/k! for k=1..8,
 * and ln(2) split after 20 bits so n times its head is exact for
 * every n contributing a normal half result (-14 through 16). */
enum { COEFF = (UNIFORMS + 1) * 4 };
static const u32 exp_coeff[12] = {
    0x45fff800, 0x46000000, 0x3f800000, 0x3f000000,
    0x3e2aaaab, 0x3d2aaaab, 0x3c088889, 0x3ab60b61,
    0x39500d01, 0x37d00d01, 0x3f317210, 0x34fefa3a
};

/* Split pi by rounding each successive remainder to nine significant
 * bits, then the last to binary32. The middle six words are the odd
 * Taylor coefficients -1/3!, ... 1/13! in radians. */
static const u32 sin_coeff[12] = {
    0x40490000, 0x3a7d8000, 0x3f000000, 0xc0000000,
    0xbe2aaaab, 0x3c088889, 0xb9500d01, 0x3638ef1d,
    0xb2d7322b, 0x2f309231, 0x35288000, 0x2f05a309
};

/* Vector arithmetic for both polynomials. Operands are temporaries,
 * broadcast coefficient words or zero for an unused slot. */
static u32 *vector(u32 *p, u32 op, u32 dst, int a, int b, int c)
{
    const int arg[] = {a, b, c};
    const unsigned neg[] = {30, 25, 22};
    shader_instruction(p, op & 63, F32, dst, 15);
    p[0] |= op & ~63u; /* Optional condition in the opcode word. */
    for (unsigned i = 0; i < 3; ++i) {
        int x = arg[i];
        if (!x) continue;
        if (x < 0) { x = -x; p[1+i] |= 1u << neg[i]; }
        if (x >= COEFF) scalar(p, i, x);
        else shader_source(p, i, TEMP, x, XYZW);
    }
    return p + 4;
}

static u32 *horner(u32 *p, int dst, int x, int first)
{
    int acc = COEFF + 9;
    for (int k = COEFF + 8; k >= first; --k) {
        p = vector(p, MAD, dst, x, acc, k);
        acc = dst;
    }
    return p;
}

static u32 *sin_poly(u32 *p, int r)
{
    enum { half = COEFF + 2, minus_two, nz = 11u << 6, n = 4, odd = 5 };
    const int dst = r + 1;
    /* Only use x/pi to choose n. For a finite half |n| <= 20851,
     * so each of the first three products is exact in binary32.
     * Subtract from x itself to retain small distances to n*pi. */
    shader_instruction(p, MUL, F32, n, 15);
    shader_source(p, 0, TEMP, r, XYZW);
    scalar(p, 1, UNIFORMS * 4 + 2);
    p = vector(p + 4, ADD, n, n, 0, half);
    p = vector(p, FLOOR, n, 0, 0, n);
    p = vector(p, MAD, r, -n, COEFF, r);
    p = vector(p, MAD, r, -n, COEFF + 1, r);
    p = vector(p, MAD, r, -n, COEFF + 10, r);
    p = vector(p, MAD, r, -n, COEFF + 11, r);
    p = vector(p, MUL, odd, n, half, 0);
    p = vector(p, FLOOR, odd, 0, 0, odd);
    p = vector(p, MAD, odd, odd, minus_two, n);
    /* sin(r) = r + r^3 P(r^2). Allowing 0.006 radians for
     * quotient rounding, the Taylor error is below 1.58^15/15!. */
    p = vector(p, MUL, n, r, r, 0);
    p = horner(p, dst, n, COEFF + 4);
    p = vector(p, MUL, n, n, r, 0);
    p = vector(p, MUL, dst, n, dst, 0);
    /* Round to odd before narrowing. A nonzero binary input cannot
     * have an exact binary sine. Truncate and set the sticky bit to
     * keep the result on its side of a binary16 midpoint. At zero
     * the low bit disappears when the output flushes subnormals. */
    p = vector(p, ADD, dst, r, 0, dst);
    p[-3] |= 1;
    shader_instruction(p, OR, I32, dst, 15);
    shader_source(p, 0, TEMP, dst, XYZW);
    shader_source(p, 2, IMMEDIATE, 1, 0);
    p[3] |= 2u << 25;
    return vector(p + 4, SELECT | nz, dst, odd, -dst, dst);
}

/* Use x log2(e) only to choose n. Reduce the original input by
 * n ln(2) so bits lost in scaling cannot alter the residual. */
static u32 *exp_poly(u32 *p, int src)
{
    int n = src + 1;
    affine(p, n, src, SCALE * 4, SCALE * 4 + 2);
    p = vector(p + 4, FLOOR, n, 0, 0, n);
    p = vector(p, MAD, src, -n, COEFF + 10, src);
    p = vector(p, MAD, src, -n, COEFF + 11, src);
    for (u32 i = 0; i < 4; ++i, p += 4) {
        shader_instruction(p, EXP2, F32, n, 1u << i);
        shader_source(p, 2, TEMP, n, i * 0x55);
    }
    /* Round exp(d) directly to half precision. Around 8192 the two
     * binary32 spacings equal the half spacings around 1. Subtract
     * the bias exactly, then scale by an integer power of two. */
    p = horner(p, 4, src, COEFF + 1);
    p = vector(p, ADD, 4, 4, 0, -COEFF);
    return vector(p, MUL, n, n, 4, 0);
}

/* Base-2 exponential takes x log2(e). The two-component SIN takes
 * x/pi and returns two factors per lane (Mesa etnaviv_nir.c).
 * Multiply even and odd components into each pair of output lanes. */
static u32 *transcendental(u32 *p, u32 src, enum shader_op op)
{
    if (op == SHADER_SIN) return sin_poly(p, src);
    int sine = op == SHADER_REFERENCE_SIN;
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
    u32 extra = op == SHADER_REFERENCE_EXP || op == SHADER_EXP;
    image(p, 0, INPUT, 1);
    lanes(p + 4, 2, UNPACK_LOW + extra, 1, 1);
    lanes(p + 8, 1, UNPACK_HIGH + extra, 1, 1);
    p += 12;
    if (op != SHADER_EXP) {
        affine(p, 2, 2, scale, scale + 1);
        affine(p + 4, 1, 1, scale, scale + 1);
        p += 8;
    }
    for (u32 r = 2; r; --r) {
        if (op == SHADER_FLOOR) {
            shader_instruction(p, FLOOR, F32, r, 15);
            shader_source(p, 2, TEMP, r, XYZW);
            p += 4;
        } else if (op == SHADER_EXP) p = exp_poly(p, r);
        else p = transcendental(p, r, op);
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
    image(p + 4, 1, OUTPUT, 1);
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

/* t0 holds coordinates, t1..t3 hold the operands. The largest
 * temporary count observed in A733 binaries is 14 (state 0x0403). */
enum { FIRST_VALUE = 4, TEMPS = 14 };

static unsigned expression_length(int binary)
{
    /* For each half, unpack, compute and convert. Pack both halves once. */
    return 2 * (3 + binary) + 1;
}

/* Keep each value in one packed register. Unpack both sources into
 * t1/t2 or t3, then round and pack before the next operation. This
 * preserves the binary16 boundaries even when a branch reuses a value. */
static void alu(u32 *p, unsigned op, u32 r)
{
    if (op == EX_MUL) vector(p, MUL, r, r, 3, 0);
    else if (op == EX_ADD || op == EX_SUB) vector(p, ADD, r, r, 0, op == EX_ADD ? 3 : -3);
    else if (op == EX_MIN || op == EX_MAX)
        vector(p, SELECT | (op == EX_MIN ? 1 : 2) << 6, r, r, 3, r);
    else if (op == EX_RELU) {
        vector(p, SELECT | 2 << 6, r, r, 0, r);
        shader_source(p, 1, IMMEDIATE, 0, 0);
    } else {
        vector(p, op == EX_FLOOR ? FLOOR : MOV, r, 0, 0, op == EX_NEG ? -(int)r : (int)r);
        if (op == EX_ABS) p[3] |= 1u << 23;
    }
}

u32 shader_expression_bytes(unsigned inputs, unsigned count, const struct shader_node *nodes)
{
    if (!inputs || inputs > 8 || !count || count > 256 - inputs || !nodes) return 0;
    u32 instructions = inputs + 1;
    for (unsigned i = 0; i < count; ++i) {
        struct shader_node n = nodes[i];
        if (n.op > EX_RELU || n.a >= inputs + i || n.b >= inputs + i ||
            (n.op > EX_MAX && n.b != n.a)) return 0;
        instructions += expression_length(n.op <= EX_MAX);
    }
    return instructions * 16;
}

int shader_expression(unsigned inputs, unsigned count, const struct shader_node *nodes,
                      u32 width, u32 rows, u32 *code, u32 *state)
{
    /* Recycle packed registers after their last read. */
    uint8_t last[256] = {0}, reg[256];
    for (unsigned i = 0; i < count; ++i) {
        last[nodes[i].a] = inputs + i;
        last[nodes[i].b] = inputs + i;
    }
    u32 *p = code, used = 0, temps = FIRST_VALUE;
    u32 low = 2 * (inputs + 1);
    for (unsigned i = 0; i < inputs + count; ++i) {
        if (!last[i] && i + 1 != inputs + count) return 0;
        if (i >= inputs) {
            struct shader_node n = nodes[i - inputs];
            for (u32 r = 1; r <= 2; ++r) {
                lanes(p, r, low + 4*(r-1), reg[n.a], reg[n.a]);
                p += 4;
                if (n.op <= EX_MAX) {
                    lanes(p, 3, low + 4*(r-1), reg[n.b], reg[n.b]);
                    p += 4;
                }
                alu(p, n.op, r);
                shader_convert_half(p + 4, r);
                p += 8;
            }
            if (last[n.a] == i) used &= ~(1u << reg[n.a]);
            if (last[n.b] == i) used &= ~(1u << reg[n.b]);
        }
        unsigned dst = FIRST_VALUE;
        while (used & (1u << dst)) ++dst;
        if (dst == TEMPS) return 0;
        used |= 1u << dst;
        reg[i] = dst;
        if (temps <= dst) temps = dst + 1;
        if (i < inputs) image(p, 0, 2*i, dst);
        else lanes(p, dst, low + 8, 1, 2);
        p += 4;
    }
    image(p, 1, 2*inputs, reg[inputs+count-1]);
    u32 instructions = (p - code) / 4 + 1;
    memset(p + 4, 0, (-instructions & 15) * 16);

    p = shader_prologue(state);
    const u32 d[] = {0, 2*width, rows << 16 | width, 0x44404071 | (rows > 1 ? 0x1000 : 0),
                     2*width*rows, 1, 0x10dd10b0, 0};
    for (u32 i = 0; i < low; ++i) p = shader_uniform(p, 4*i, d + 4*(i%2));
    for (u32 i = 0; i < 3; ++i) {
        u32 m[16] = {0};
        shader_half_mapping(m, 4*i, i == 2);
        for (u32 j = 0; j < 16; j += 4) p = shader_uniform(p, 4*low + 16*i + j, m + j);
    }
    u32 y = shader_group(rows);
    shader_dispatch_group(shader_setup(p), instructions, temps, 8, y, 1, (width+31)/32, rows/y, 1);
    return 1;
}

/* Recover only the operands and operation for a canonical rebuild.
 * Each low half starts with one or two unpacks and ends at the ALU.
 * The final pack names the register that holds this result. */
unsigned shader_decode_expression(unsigned inputs, const uint8_t *program, size_t bytes,
                                  struct shader_node nodes[256])
{
    if (inputs > 8 || bytes < 16*(inputs+1)) return 0;
    uint8_t value[16] = {0};
    for (unsigned i = 0; i < inputs; ++i) value[FIRST_VALUE+i] = i;
    program += 16*inputs;
    bytes -= 16*(inputs+1);
    unsigned count = 0;
    while (bytes) {
        if (bytes < expression_length(0)*16 || count == 256-inputs) return 0;
        u32 p[12], pack;
        memcpy(p, program, sizeof p);
        int binary = (p[4] & 63) == (LANES & 63);
        unsigned length = expression_length(binary)*16;
        if (bytes < length) return 0;
        u32 *a = p + (binary ? 8 : 4);
        unsigned kind;
        switch (a[0] & 63) {
        case MUL: kind = EX_MUL; break;
        case ADD: kind = a[3] >> 22 & 1 ? EX_SUB : EX_ADD; break;
        case SELECT: kind = !binary ? EX_RELU : a[0] >> 6 & 1 ? EX_MIN : EX_MAX; break;
        case FLOOR: kind = EX_FLOOR; break;
        case MOV: kind = a[3] >> 22 & 1 ? EX_NEG : EX_ABS; break;
        default: return 0;
        }
        unsigned x = value[p[1] >> 12 & 15], y = binary ? value[p[5] >> 12 & 15] : x;
        nodes[count] = (struct shader_node){kind,x,y};
        bytes -= length;
        program += length;
        memcpy(&pack, program - 16, sizeof pack);
        value[pack >> 16 & 15] = inputs + count++;
    }
    return count;
}

int shader_elementwise(enum shader_op op, u32 width, u32 rows, u32 *code, u32 *state)
{
    u32 bytes = shader_code_bytes(op);
    if (!bytes || !code || !state || !width || !rows || width > UINT16_MAX ||
        rows > UINT16_MAX || width * rows > UINT32_MAX / 2) return 0;
    /* Exp places log2(e) beside the input scale, so the fourth
     * affine constant travels in a separate scalar packet. */
    u32 extra = op == SHADER_REFERENCE_EXP || op == SHADER_EXP;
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
    if (op == SHADER_EXP) uniform[SCALE * 4 + 2] = 0x3f000000; /* round n */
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
    if (op == SHADER_EXP || op == SHADER_SIN) {
        const u32 *coeff = op == SHADER_EXP ? exp_coeff : sin_coeff;
        for (u32 i = 0; i < 12; i += 4) p = shader_uniform(p, COEFF + i, coeff + i);
    }
    p = shader_setup(p);
    if (op == SHADER_REFERENCE_SIN || op == SHADER_SIN) {
        *p++ = 0x0801d800 + UNIFORMS * 4 + 2;
        *p++ = INV_PI;
    }
    u32 temps = op == SHADER_FLOOR ? 3 : op == SHADER_REFERENCE_EXP ? 4 : op == SHADER_SIN ? 6 : 5;
    /* The image width masks a partial vector. Issue only complete row groups. */
    u32 y = shader_group(rows);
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

static float round_to_zero(double result)
{
    float rounded = (float)result;
    if (result < 0 ? rounded < result : rounded > result) {
        u32 bits;
        memcpy(&bits, &rounded, 4);
        rounded = from_bits(bits - 1);
    }
    return rounded;
}

static int floor_i(float x)
{
    return (int)x - (x < (int)x);
}

static float horner_value(float x, const u32 coeff[12], int first)
{
    float p = from_bits(coeff[9]);
    for (int k = 8; k >= first; --k) p = x * p + from_bits(coeff[k]);
    return p;
}

static float sin_poly_value(float r)
{
    int n = floor_i(r * from_bits(INV_PI) + 0.5f);
    r -= n * from_bits(sin_coeff[0]);
    r -= n * from_bits(sin_coeff[1]);
    r -= n * from_bits(sin_coeff[10]);
    r -= n * from_bits(sin_coeff[11]);
    float correction = r * r * r * horner_value(r * r, sin_coeff, 4);
    float y = round_to_zero((double)r + correction);
    u32 bits;
    memcpy(&bits, &y, 4);
    y = from_bits(bits | 1);
    return n % 2 ? -y : y;
}

/* For the SDK instructions, use longer series with remainders below 1e-12. */
static float transcendental_value(enum shader_op op, float input, enum npu_sin_mode mode)
{
    if (op == SHADER_SIN) return sin_poly_value(input);
    int sine = op == SHADER_REFERENCE_SIN;
    float scaled = input * from_bits(sine ? INV_PI : LOG2_E);
    if (!sine) {
        if (scaled >= 16) return 65504;
        if (scaled < -14) return 0;
    }
    if (op == SHADER_EXP) {
        int n = floor_i(scaled + 0.5f);
        float d = input - n * from_bits(exp_coeff[10]);
        d -= n * from_bits(exp_coeff[11]);
        float y = horner_value(d, exp_coeff, 1) - 8191;
        return y * from_bits((u32)(n + 127) << 23);
    }
    int n = (int)(scaled + (scaled < 0 ? -0.5 : 0.5));
    double fraction = (double)scaled - n;
    double y = 1;
    if (op == SHADER_REFERENCE_EXP) {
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
    return round_to_zero(result);
}

int16_t shader_narrow(float value)
{
    /* Narrow to half, ties to even. The lane converter saturates
     * overflow and flushes both input and output subnormals. */
    u32 bits;
    memcpy(&bits, &value, 4);
    u32 mag = bits & 0x7fffffff;
    /* The last half subnormal is one 2^-24 step below 2^-14.
     * The midpoint rounds up to the even smallest normal. */
    if (mag < (113u << 23) - (1u << 13)) return 0;
    if (mag < (113u << 23)) mag = 113u << 23;
    mag = (mag + 4095 + ((mag >> 13) & 1)) >> 13;
    mag = mag >= (143u << 10) ? 0x7bff : mag - (112u << 10);
    return (int16_t)(mag | ((bits >> 31) << 15));
}

int shader_evaluate(enum shader_op op, uint16_t input, int16_t *out, enum npu_sin_mode mode)
{
    unsigned exponent = (input >> 10) & 31, negative = input >> 15;
    if (!out || exponent == 31) return 0;
    if (op == SHADER_REFERENCE_EXP || op == SHADER_EXP || op == SHADER_REFERENCE_SIN || op == SHADER_SIN) {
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
