#include "sh_eval.h"
#include <math.h>
#include <string.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "SH byte lanes require a little-endian host"
#endif

typedef uint32_t u32;
typedef u32 vec[4];
enum { F32 = 0, S32 = 1, S8 = 2, F16 = 4, S16 = 5, U32 = 6, U8 = 7 };
enum { ADD = 1, MAD = 2, MUL = 3, DP4 = 6, MOV = 9, RCP = 12, RSQ = 13, SELECT = 15,
       SET = 16, EXP2 = 17, LOG2 = 0x12, BRANCH = 0x16, SQRT = 0x21, SIGN = 0x27, SIN = 0x22, FLOOR = 0x25, CEIL = 0x26,
       SWIZZLE = 0x2b, I2F = 0x2d, F2I = 0x2e, F2IRND = 0x2f, CMP = 0x31,
       MEM_LOAD = 0x32, LOAD = 0x34, STORE = 0x35, CLAMP = 0x36, ADDSAT = 0x3b,
       MULLO = 0x3c, MULHI = 0x40, DOT = 0x45, IMAD = 0x4c, ABS = 0x57,
       SHL = 0x59, SHR = 0x5a, OR = 0x5c, AND = 0x5d, XOR = 0x5e, NOT = 0x5f,
       DIV = 0x64, CONVERT = 0x72, TABLE = 0x79, WRITE = 0x7a };

/* Interpreter storage bounds only. */
enum { REGISTERS = 16, UNIFORMS = 64 };
struct kernel {
    vec uniform[UNIFORMS];
    uint8_t present[UNIFORMS];
    unsigned temps, group_width, group_height;
    const struct sh_view *image[UNIFORMS];
    /* Direct branches have a 15-bit target. Collect them once per dispatch. */
    uint32_t targets[(1u << 15) / 32];
};

/* Mesa etnaviv.xml splits each source into register, swizzle, negate,
 * absolute and addressing mode. An immediate reuses those 22 bits. */
static int read_vec(const struct kernel *k, vec *t, vec out, u32 group, u32 reg, u32 sw, u32 type)
{
    if (group == 7) {
        u32 value = reg | (sw & 2047) << 9;
        switch (sw >> 11) {
        case 0: value <<= 12; break;
        case 1: value = (u32)((int32_t)(value << 12) >> 12); break;
        case 2: break;
        default: return 0;
        }
        for (unsigned i = 0; i < 4; ++i) out[i] = value;
        return 1;
    }
    const u32 *v;
    if (group == 0 && reg < k->temps) v = t[reg];
    else if (group == 2 && reg < UNIFORMS) v = k->uniform[reg];
    else return 0;
    if (sw >> 10 || ((sw & 512) && type != F32)) return 0;
    for (unsigned i = 0; i < 4; ++i) {
        u32 lane = sw >> (2*i) & 3;
        if (group == 2 && !(k->present[reg] & (1u << lane))) return 0;
        u32 value = v[lane];
        if (sw & 512) value &= 0x7fffffff;
        if (sw & 256) value = type == F32 ? value ^ 0x80000000 : -value;
        out[i] = value;
    }
    return 1;
}

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, 4);
    return word;
}

/* Finite binary16 widening for the EVIS lane converter and R16F image loads:
 * flush subnormals to signed zero, reject infinities and NaNs. */
static int half_to_f32(uint16_t h, float *out)
{
    if ((h & 0x7c00u) == 0x7c00u) return 0;
    u32 mag = (h & 0x7c00u) ? (((u32)(h & 0x7fffu) + (112u << 10)) << 13) : 0;
    u32 word = ((u32)(h & 0x8000u) << 16) | mag;
    memcpy(out, &word, 4);
    return 1;
}

enum clipping { ACTIVE, REQUIRE_CLIP, CLIPPED };
static int transfer(const struct kernel *k, u32 slot, u32 op, u32 type, u32 cells,
                    u32 y_off, const vec desc, const vec coord, vec data, enum clipping *clip)
{
    const struct sh_view *v = k->image[slot];
    int store = op == STORE || op == WRITE, explicit_base = op == LOAD || op == STORE;
    u32 raw_format = desc[3] & ~0x1000u;
    int widen16 = !store && !explicit_base && type == F32 && raw_format == 0x44404071u && !y_off;
    u32 cell = widen16 ? 2 : type == F32 || type == S32 ? 4 : type == S16 ? 2 : 1;
    u32 format = widen16 ? 0x44404071u : type == S32 ? 0x321000b2 :
                 cell == 4 ? 0x44404032 : cell == 2 ? 0x44404071 : 0x444041f0;
    if (!v || store != v->writable || cells * cell > sizeof(vec)) return 0;
    u32 x = coord[0], width = desc[2] & 65535, height = desc[2] >> 16;
    uint64_t y = (uint64_t)coord[1] + y_off;
    int signed16 = type == S16 && raw_format == 0x444040f1u &&
                   slot + 1 < UNIFORMS && k->present[slot + 1] == 0xf &&
                   k->uniform[slot + 1][2] == 0x10d810b0u;
    /* A scalar FP32 image has a single word per texel. A packed
     * RGBA32F image can end with a partial texel (e.g. bias length 2).
     * Scalar S32 images use R32I (0x444040b2) alongside gather's RGBA32I. */
    if (type == F32 && raw_format == 0x44404002 && explicit_base) format = raw_format;
    if (type == S32 && raw_format == 0x444040b2u) format = raw_format;
    if (type == F32 && raw_format == 0x32100034 && !explicit_base) {
        if (!width || !height || desc[1] % 4 || desc[1] <= (width-1)*16 ||
            desc[1] > width*16 || (height != 1 && !(desc[3] & 0x1000)) ||
            (uint64_t)desc[1]*height > v->bytes) return 0;
        if (!store) memset(data, 0, sizeof(vec));
        if (x >= width || y >= height) {
            /* One thread computes several rows. Its last tile can
             * read zero-padded filter rows and still store other rows.
             * Past the last bias column, or when a padded lane reads
             * past height on a transposed axis, require a clipped store. */
            if (y / k->group_height > (height-1) / k->group_height) {
                if (store) return 0;
                *clip = REQUIRE_CLIP;
                return 1;
            }
            if (!store && x >= width) *clip = REQUIRE_CLIP;
            if (store && *clip == REQUIRE_CLIP) *clip = CLIPPED;
            return 1;
        }
        if (store && *clip != ACTIVE) return 0;
        uint64_t off = y*desc[1] + x*16;
        size_t bytes = x+1 == width ? desc[1]-x*16 : 16;
        if (store) memcpy(v->data + off, data, bytes);
        else memcpy(data, v->data + off, bytes);
        return 1;
    }
    if ((raw_format != format && !signed16) || (!(desc[3] & 0x1000) && height != 1)) return 0;
    int clamp16 = !store && explicit_base && type == S16 && !y_off &&
                  slot + 1 < UNIFORMS && k->present[slot + 1] == 0xf &&
                  k->uniform[slot + 1][2] == (signed16 ? 0x10d810b0u : 0x10dd10b0u);
    if (clamp16 && height == 1) y = 0;
    /* Pitch counts bytes. Explicit pointers can name one word within
     * a wider row, in which case the descriptor has width one. */
    u32 pitch = desc[1], base = explicit_base ? coord[2] : desc[0];
    if (!width || !height || pitch < width*cell || pitch % cell || base % cell ||
        base < v->base || base - v->base >= v->bytes || (explicit_base && coord[2] != coord[3])) return 0;
    if (pitch != width*cell && !(explicit_base && cell == 4 && desc[2] == 0x10001)) return 0;
    /* 64-bit gather indices/values access two adjacent words per logical
     * column, and 2x F16 resize doubles each input group width. */
    int doubled = raw_format == 0x321000b2u ||
                  (!(width & 1u) &&
                   ((!explicit_base && raw_format == 0x44404032u) ||
                    (explicit_base && store && type == S16 &&
                     raw_format == 0x44404071u && cells == 8)));
    u32 group = k->group_width * (doubled ? 2u : 1u);
    if (!store) memset(data, 0, sizeof(vec));
    if (y >= height) {
        /* Padded workgroup rows clip image transfers when the full image fits.
         * Read-only image loads beyond the final row group may come from a
         * transposed out-of-bounds lane and require a clipped store. */
        if ((uint64_t)pitch * height > v->bytes - (base - v->base)) return 0;
        if (pitch == width * cell &&
            y / k->group_height == (height - 1) / k->group_height &&
            (x < width || x / group == (width - 1) / group)) {
            if (store && *clip == REQUIRE_CLIP) *clip = CLIPPED;
            return 1;
        }
        if (store || explicit_base) return 0;
        *clip = REQUIRE_CLIP;
        return 1;
    }
    /* Explicit 16-bit sampler loads clamp singleton axes and padded tail
     * lanes to the valid row edge, matching division.c broadcasts. */
    if (clamp16) {
        uint64_t row_off = (base - v->base) + y * pitch;
        if (row_off + (uint64_t)width * cell > v->bytes) return 0;
        if (width > 1 && x >= width && x / k->group_width != (width - 1) / k->group_width) {
            /* Resize launches the output grid. An inactive column can sample
             * beyond the last input group. Its store must also be clipped. */
            if (signed16) return 0;
            *clip = REQUIRE_CLIP;
            return 1;
        }
        uint8_t *dst_bytes = (uint8_t *)data;
        for (u32 i = 0; i < cells; ++i) {
            u32 xi = x < width && i < width - x ? x + i : width - 1;
            memcpy(dst_bytes + i * cell, v->data + row_off + (uint64_t)xi * cell, cell);
        }
        return 1;
    }
    /* Padded threads may clip explicit word accesses only when the
     * complete row fits. A pointer into a wider row is not an image. */
    if (x >= width) {
        if ((!explicit_base || cell < 4 ||
             (pitch == width * cell && (base - v->base) + y * pitch + (uint64_t)width * cell <= v->bytes)) &&
            x / group == (width-1) / group) {
            if (store && *clip == REQUIRE_CLIP) *clip = CLIPPED;
            return 1;
        }
        /* Resize launches the output grid. An inactive column can sample
         * beyond the last input group. Its store must also be clipped. */
        if (op != LOAD || cell != 1 || slot + 1 >= UNIFORMS ||
            k->present[slot + 1] != 15 || k->uniform[slot + 1][2] != 0x10da10b0 ||
            base - v->base + y * pitch + width > v->bytes) return 0;
        *clip = REQUIRE_CLIP;
        return 1;
    }
    if (store && *clip != ACTIVE) return 0;
    if (cells > width - x) cells = width - x;
    uint64_t offset = (base - v->base) + y * pitch + x * cell;
    u32 bytes = cells * cell;
    if (offset + bytes > v->bytes) return 0;
    if (widen16) {
        uint16_t h;
        float f;
        memcpy(&h, v->data + offset, 2);
        if (!half_to_f32(h, &f)) return 0;
        data[0] = bits(f);
        return 1;
    }
    if (store) memcpy(v->data + offset, data, bytes);
    else memcpy(data, v->data + offset, bytes);
    return 1;
}

/* A733 arithmetic and comparisons treat subnormals as signed zero. */
static u32 flush(u32 word)
{
    return (word & 0x7f800000) ? word : word & 0x80000000;
}

static float operand(u32 word)
{
    float x;
    word = flush(word);
    memcpy(&x, &word, 4);
    return x;
}

/* Binary64 represents every signed and unsigned 32-bit integer. */
static double number(u32 type, u32 word)
{
    if (type == F32) return operand(word);
    if (type == S32) return (int32_t)word;
    return word;
}

static int predicate(u32 cond, u32 type, u32 x, u32 y)
{
    /* Mesa etnaviv.xml cond 22 (.selmsb) tests bit 31 of the raw source word. */
    if (cond == 22) return x >> 31;
    double a = number(type, x), b = number(type, y);
    switch (cond) {
    case 1: return a > b;
    case 2: return a < b;
    case 3: return a >= b;
    case 4: return a <= b;
    case 5: return a == b;
    case 6: return a != b;
    case 10: return a == 0;
    case 11: return a != 0;
    case 12: return a >= 0;
    case 13: return a > 0;
    case 14: return a <= 0;
    case 15: return a < 0;
    default: return 0;
    }
}

/* Narrow binary32 to binary16, ties to even, flushing subnormals to +0
 * and saturating overflow (including +-inf) to +-65504. Reject NaNs. */
static int f32_to_half(u32 word, uint16_t *out)
{
    u32 mag = word & 0x7fffffffu;
    if (mag > 0x7f800000u) return 0;
    if (mag < (113u << 23) - (1u << 13)) { *out = 0; return 1; }
    if (mag < (113u << 23)) mag = 113u << 23;
    mag = (mag + 4095u + ((mag >> 13) & 1u)) >> 13;
    mag = mag >= (143u << 10) ? 0x7bffu : mag - (112u << 10);
    *out = (uint16_t)(mag | ((word >> 31) << 15));
    return 1;
}

static u32 arithmetic_rtz(float a, float b, int multiply)
{
    if (!isfinite(a) || !isfinite(b)) return flush(bits(multiply ? a * b : a + b));
    /* A binary32 product fits exactly in binary64. For an addition a
     * small operand can disappear even at the wider precision. */
    double exact = multiply ? (double)a * b : (double)a + b;
    float s = (float)exact;
    if (!isfinite(s)) return bits(s) - 1u;
    double diff = exact - s;
    if (!multiply && !diff) {
        if (a == exact) diff = b;
        else if (b == exact) diff = a;
    }
    u32 w = bits(s);
    if (s > 0.f ? diff < 0.0 : s < 0.f ? diff > 0.0 : 0) --w;
    return flush(w);
}

/* EVIS opcode 0x45 lane converter:
 * - Packed F16 unpack (type=F32, mode=0x24) and pack (type=F16, mode=0x24/0x224).
 * - Centered unpack (type=F32, mode=0x164/0x16c/0x1fc) subtracting zero point in r[0].
 * - Saturating integer pack (type=S16/U8, mode=0x248) from 8 signed 32-bit lanes.
 * Decodes the 16-word uniform control table directly and rejects unknown encodings. */
static int lanes_op(const struct kernel *k, u32 a, u32 type, u32 mode, u32 d, u32 group,
                    u32 sw0, u32 sw1, const vec l, const vec r, vec dst)
{
    int pack = type != F32;
    if (((a >> 11) & 1u) != (u32)pack || ((a >> 13) & 7u) != (pack ? 3u : 2u) ||
        (a >> 23 & 15u) || (a >> 27) != (pack ? 23u : 19u) ||
        group || sw0 || (d & 7u) ||
        (d >> 28) != 4u || ((d >> 14) & 0x3fffu) != 0xe4) return 0;
    u32 control = d >> 4 & 511u;
    if (control > UNIFORMS - 4) return 0;
    u32 m[16];
    for (unsigned i = 0; i < 4; ++i) {
        if (k->present[control + i] != 0xf) return 0;
        memcpy(m + 4*i, k->uniform[control + i], sizeof(vec));
    }
    if (type == S16 || type == U8) {
        if (mode != 0x248u || sw1 != 0xe4 || m[4] || m[5] || m[6] || m[7] != 0x2400u) return 0;
        for (unsigned i = 8; i < 16; ++i)
            if (m[i]) return 0;
        int16_t out16[8] = {0};
        uint8_t out8[16] = {0};
        for (unsigned slot = 0; slot < 8; ++slot) {
            u32 active = m[0] >> (4 * slot) & 15u;
            u32 sel = m[1] >> (4 * slot) & 15u;
            u32 idx = m[2 + slot / 4] >> (8 * (slot % 4)) & 255u;
            if (active != 3u || sel > 1u || idx >= 4u) return 0;
            int32_t v = (int32_t)(sel ? r[idx] : l[idx]);
            if (type == S16) out16[slot] = (int16_t)(v < INT16_MIN ? INT16_MIN : v > INT16_MAX ? INT16_MAX : v);
            else out8[slot] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        if (type == S16) memcpy(dst, out16, sizeof out16);
        else memcpy(dst, out8, sizeof out8);
        return 1;
    }
    if (m[5] || m[6] || m[7] != (1u << 8)) return 0;
    if (type == F32 && mode != 0x24u) {
        if ((mode != 0x1fcU && mode != 0x16cu && mode != 0x164u) || sw1) return 0;
        u32 src0_type = mode >> 3 & 7u, src1_type = mode >> 6 & 7u;
        u32 limit0 = src0_type == U8 ? 16u : 8u;
        uint8_t b0[16], b1[4];
        int16_t s0[8], s1[2];
        uint16_t h0[8];
        memcpy(b0, l, sizeof b0);
        memcpy(b1, r, sizeof b1);
        memcpy(s0, l, sizeof s0);
        memcpy(s1, r, sizeof s1);
        memcpy(h0, l, sizeof h0);
        u32 unpacked[4] = {0};
        for (unsigned lane = 0; lane < 4; ++lane) {
            if ((m[0] >> (8 * lane) & 255u) != 9u || (m[1] >> (8 * lane) & 255u) != 4u ||
                (m[4] >> (8 * lane) & 255u) != 10u || m[8 + 2*lane + 1]) return 0;
            u32 pair = m[2 + lane / 2] >> (16 * (lane % 2)) & 0xffffu;
            u32 idx0 = pair & 255u, idx1 = pair >> 8;
            if (idx0 >= limit0 || idx1) return 0;
            float av, bv, w0, w1;
            if (!half_to_f32((uint16_t)(m[8 + 2*lane] & 0xffffu), &w0) ||
                !half_to_f32((uint16_t)(m[8 + 2*lane] >> 16), &w1)) return 0;
            if (src0_type == U8) av = (float)b0[idx0];
            else if (src0_type == S16) av = (float)s0[idx0];
            else if (!half_to_f32(h0[idx0], &av)) return 0;
            bv = src1_type == U8 ? (float)b1[0] : (float)s1[0];
            unpacked[lane] = flush(bits(av * w0 - bv * w1));
        }
        memcpy(dst, unpacked, sizeof unpacked);
        return 1;
    }
    if ((type == F32 ? mode != 0x24u : (mode != 0x24u && mode != 0x224u)) || sw1 != 0xe4) return 0;
    uint16_t src0[8], src1[8];
    memcpy(src0, l, sizeof src0);
    memcpy(src1, r, sizeof src1);
    u32 unpacked[4] = {0};
    uint16_t packed[8] = {0};
    for (unsigned slot = 0; slot < 8; ++slot) {
        u32 active = m[0] >> (4 * slot) & 15u;
        u32 sel = m[1] >> (4 * slot) & 15u;
        u32 idx = m[2 + slot / 4] >> (8 * (slot % 4)) & 255u;
        u32 fmt = m[4] >> (4 * slot) & 15u;
        u32 coeff = m[8 + slot];
        int want = pack || !(slot & 1u);
        if (!want) {
            if (active || sel || idx || fmt || coeff) return 0;
            continue;
        }
        if (active != 1u || sel > 1u || idx >= 8u || fmt != 2u || coeff > 0xffffu) return 0;
        float av, wv;
        if (!half_to_f32((sel ? src1 : src0)[idx], &av) || !half_to_f32((uint16_t)coeff, &wv)) return 0;
        u32 prod = flush(bits(av * wv));
        if (pack) {
            if (!f32_to_half(prod, packed + slot)) return 0;
        } else {
            unpacked[slot / 2] = prod;
        }
    }
    if (pack) memcpy(dst, packed, sizeof packed);
    else memcpy(dst, unpacked, sizeof unpacked);
    return 1;
}

static int floating(u32 op, u32 l, u32 m, u32 r, int test, int rtz, u32 *out)
{
    float x = operand(l), y = operand(m), z = operand(r), value;
    switch (op) {
    case MOV: *out = r; return 1;
    case SELECT: *out = test ? m : r; return 1;
    case SET: value = test; break;
    case ADD:
        if (rtz) { *out = arithmetic_rtz(x, z, 0); return 1; }
        value = x + z;
        break;
    case MUL:
        if (rtz) { *out = arithmetic_rtz(x, y, 1); return 1; }
        value = x * y;
        break;
    case MAD: value = fmaf(x, y, z); break;
    case RCP: value = 1.f/z; break;
    case RSQ: value = 1.f/sqrtf(z); break;
    case SQRT: value = sqrtf(z); break;
    case EXP2: value = exp2f(z); break;
    case SIGN: value = z > 0.f ? 1.f : z < 0.f ? -1.f : 0.f; break;
    case FLOOR: value = floorf(z); break;
    case CEIL: value = ceilf(z); break;
    default: return 0;
    }
    *out = flush(bits(value));
    return 1;
}

enum { X = 1, Y = 2, Z = 4 };
static unsigned sources(u32 op, u32 cond)
{
    switch (op) {
    case I2F: case F2I: case F2IRND: return X;
    case BRANCH: return cond >= 10 ? X : cond ? X | Y : 0;
    case SET: case MUL: case DP4: case MULLO: case MULHI: case CLAMP: case CONVERT:
    case MEM_LOAD: return X | Y;
    case MOV: return cond ? X | Y | Z : Z;
    case SIGN: case ABS: case NOT: case RCP: case RSQ: case SQRT: case SIN: case EXP2: case LOG2:
    case FLOOR: case CEIL: return Z;
    case DIV: return Y | Z;
    case ADD: case ADDSAT: case SHL: case SHR: case AND: case OR: case XOR: return X | Z;
    case MAD: case IMAD: case SELECT: case CMP: case DOT: case SWIZZLE:
    case LOAD: case STORE: case TABLE: case WRITE: return X | Y | Z;
    default: return 0;
    }
}

static int pair_op(const u32 *p)
{
    u32 op = (p[0] & 63) | ((p[2] >> 16 & 1) << 6);
    return op == DIV || op == LOG2 || op == SIN;
}

/* Ideal host sin(pi * z) for folded two-factor SIN (z in half-turns).
 * Reduce z to [-0.5, 0.5] before scaling by pi so integer multiples
 * stay exact without modeling device-specific factor rounding. */
static float sin_pi(float z)
{
    if (!isfinite(z)) return NAN;
    double d = (double)z, n = floor(d + 0.5);
    double frac = d - n;
    if (frac == 0.0) return copysignf(0.f, z);
    double v = sin(frac * 3.14159265358979323846);
    if (fmod(fabs(n), 2.0) == 1.0) v = -v;
    return (float)v;
}

static u32 pair_value(u32 op, u32 lhs, u32 rhs)
{
    float v = op == DIV ? operand(lhs) / operand(rhs) :
              op == LOG2 ? log2f(operand(rhs)) : sin_pi(operand(rhs));
    return flush(bits(v));
}

/* math_alu emits DIV or LOG2 as one .xy factor pair followed by a scalar
 * MUL. divide4 and SHADER_REFERENCE_SIN interleave two lanes (.xy then .zw)
 * before one two-lane MUL. Fold either form as ideal host arithmetic
 * without fabricating device-specific factors. */
static int fold_pair(const struct kernel *k, const u32 *code, u32 count, u32 *pc, uint64_t *budget,
                     u32 op, u32 type, u32 dst, u32 mask, u32 mode,
                     u32 g1, u32 sw1, u32 g2, u32 sw2, u32 lhs0, u32 rhs0, vec *t)
{
    if (type != F32 || mask != 3 || (mode & ~1024u) != 5 || *pc >= count) return 0;
    if ((op == DIV && g1 != 7 && (sw1 & 3) != (sw1 >> 2 & 3)) ||
        (g2 != 7 && (sw2 & 3) != (sw2 >> 2 & 3))) return 0;
    const u32 *q = code + 4*(*pc);
    u32 op_q = (q[0] & 63) | ((q[2] >> 16 & 1) << 6);
    int two_lane = op_q == op;
    u32 lhs1 = 0, rhs1 = 0;
    if (two_lane) {
        if (*pc + 1 >= count || *budget < 2) return 0;
        *budget -= 2;
        (*pc)++;
        u32 a1 = q[0], b1 = q[1], c1 = q[2], d1 = q[3];
        u32 type1 = (b1 >> 19 & 4) | (c1 >> 30), dst1 = a1 >> 16 & 63;
        u32 mask1 = a1 >> 23 & 15, cond1 = a1 >> 6 & 31, mode1 = b1 & 2047;
        u32 en1 = (b1 >> 11 & X) | (c1 >> 5 & Y) | (d1 >> 1 & Z);
        u32 sw0_1 = (b1 >> 22) | ((c1 & 7) << 10), sw1_1 = c1 >> 17 & 8191;
        u32 sw2_1 = (d1 >> 14 & 1023) | (d1 >> 15 & 7168);
        if (type1 != F32 || !(a1 >> 12 & 1) || dst1 != dst || mask1 != 12 || cond1 ||
            (a1 & 0xf840e800u) || mode1 != mode || (d1 & 0x81002000u) || en1 != sources(op, 0) ||
            (c1 >> 3 & 7) || (b1 >> 12 & 511) || sw0_1) return 0;
        t[dst][0] = t[dst][1] = 0x7fc00000u; /* q0 clobbers .xy before q1 reads. */
        vec y1 = {0}, z1 = {0};
        if (op == DIV) {
            if (!read_vec(k, t, y1, d1 & 7, c1 >> 7 & 511, sw1_1, F32)) return 0;
            if ((d1 & 7) != 7 && (sw1_1 >> 4 & 3) != (sw1_1 >> 6 & 3)) return 0;
        } else if ((d1 & 7) || (c1 & 0x3ffeff80u)) return 0;
        if (!read_vec(k, t, z1, d1 >> 28, d1 >> 4 & 511, sw2_1, F32)) return 0;
        if ((d1 >> 28) != 7 && (sw2_1 >> 4 & 3) != (sw2_1 >> 6 & 3)) return 0;
        lhs1 = y1[2];
        rhs1 = z1[2];
        q = code + 4*(*pc)++;
    } else {
        if (!*budget) return 0;
        --*budget;
        (*pc)++;
    }
    u32 a = q[0], b = q[1], c = q[2], d = q[3];
    u32 op2 = (a & 63) | ((c >> 16 & 1) << 6), type2 = (b >> 19 & 4) | (c >> 30);
    u32 dst2 = a >> 16 & 63, mask2 = a >> 23 & 15, cond2 = a >> 6 & 31;
    u32 sw0 = (b >> 22) | ((c & 7) << 10), swy = c >> 17 & 8191;
    if (op2 != MUL || type2 != F32 || !(a >> 12 & 1) || dst2 >= k->temps || cond2 ||
        (a & 0xf840e800u) || (b & 2047) != mode - 1 || ((b >> 11 & X) | (c >> 5 & Y) | (d >> 1 & Z)) != (X | Y) ||
        (c >> 3 & 7) || (b >> 12 & 511) != dst || (d & 7) || (c >> 7 & 511) != dst || (d >> 3)) return 0;
    if (!two_lane) {
        if (!mask2 || !((sw0 == 0 && swy == 0x55) || (sw0 == 0x55 && swy == 0)))
            return 0;
        u32 v0 = pair_value(op, lhs0, rhs0);
        t[dst][0] = t[dst][1] = 0x7fc00000u; /* Clobbered factor lanes are unspecified. */
        for (unsigned i = 0; i < 4; ++i)
            if (mask2 & (1u << i)) t[dst2][i] = v0;
        return 1;
    }
    unsigned base;
    if (mask2 == 3 && ((sw0 == 0xa8 && swy == 0xfd) || (sw0 == 0xfd && swy == 0xa8))) base = 0;
    else if (mask2 == 12 && ((sw0 == 0x80 && swy == 0xd5) || (sw0 == 0xd5 && swy == 0x80))) base = 2;
    else return 0;
    u32 v0 = pair_value(op, lhs0, rhs0), v1 = pair_value(op, lhs1, rhs1);
    for (unsigned i = 0; i < 4; ++i) t[dst][i] = 0x7fc00000u;
    t[dst2][base] = v0;
    t[dst2][base + 1] = v1;
    return 1;
}

static float round_even(float x)
{
    if (!isfinite(x) || fabsf(x) >= 0x1p23f) return x;
    float lo = floorf(x), rem = x - lo;
    if (rem > 0.5f) return lo + 1.f;
    if (rem < 0.5f) return lo;
    return fmodf(lo, 2.f) != 0.f ? lo + 1.f : lo;
}

static int thread_run(const struct kernel *k, const u32 *code, u32 count, vec *t, uint64_t *budget)
{
    enum clipping clip = ACTIVE;
    for (u32 pc = 0; pc < count;) {
        if (!*budget) return 0;
        --*budget;
        const u32 *p = code + 4*pc++;
        u32 a = p[0], b = p[1], c = p[2], d = p[3];
        u32 op = (a & 63) | ((c >> 16 & 1) << 6), type = (b >> 19 & 4) | (c >> 30);
        u32 dst = a >> 16 & 63, mask = a >> 23 & 15, cond = a >> 6 & 31;
        u32 first = b >> 12 & 511, group = c >> 3 & 7;
        u32 write = op != BRANCH && op != STORE && op != WRITE;
        int compare = op == BRANCH || op == CMP || op == SELECT || op == SET;
        int imm_store = (op == STORE || op == WRITE) && type == F32 && (d >> 28) == 7;
        int unif_store = op == STORE && type == F32 && (d >> 28) == 2 && cond == 4;
        /* SDK shaders can set bit 8 just before the start of a basic
         * block. Preserve the predicate on instructions that use it. */
        if (cond == 4 && !compare && op != MOV && op != DOT && !unif_store && pc < (1u << 15) &&
            (k->targets[pc / 32] & (1u << (pc % 32))))
            cond = 0;
        unsigned use = sources(op, cond);
        int non_temp_store = imm_store || unif_store;
        if ((!use && op != BRANCH) || dst >= k->temps ||
            (!non_temp_store && ((a >> 12 & 1) != write || (!write && dst))) ||
            (non_temp_store && !(a & 4096) && dst) ||
            (a & (op == DOT ? 0x00400000u : 0x0040e000u)) || (op != BRANCH && (d & 0x81002000))) return 0;
        if ((compare && !cond && op != BRANCH) || (cond && !compare && op != MOV && !unif_store) ||
            (cond > 6 && !((op == BRANCH || op == MOV || op == SELECT) && cond >= 10 && cond <= 15) &&
             !(op == SELECT && cond == 22))) return 0;
        /* Snapshot all operands before any masked writeback. The branch
         * target and the DP16 control map occupy the third source. */
        vec x = {0}, y = {0}, z = {0};
        u32 sw0 = (b >> 22) | ((c & 7) << 10), sw1 = c >> 17 & 8191, sw2 = 0;
        u32 enabled = (b >> 11 & X) | (c >> 5 & Y) | (d >> 1 & Z);
        if (op == CLAMP && d == 0x74000008) use |= Z;
        if (enabled != use) return 0;
        if (use & X) {
            if (!read_vec(k, t, x, group, first, sw0, type)) return 0;
        } else if (group || first || sw0) return 0;
        if (use & Y) {
            if (!read_vec(k, t, y, d & 7, c >> 7 & 511, sw1, type)) return 0;
        } else if ((d & 7) || (c & 0x3ffeff80)) return 0;
        u32 mode = b & 2047;
        if (op == BRANCH) {
            u32 target = d >> 7;
            if (a >> 11 || mode != 4 || (d & 0xffc00078) || target > count ||
                (cond ? type != U32 && type != S32 : type != F32)) return 0;
            if (!cond || predicate(cond, type, x[0], y[0])) pc = target;
            continue;
        }
        if (op == DOT) {
            if (group || first >= k->temps) return 0;
            if (type == S32) {
                /* Signed DP16 with identity weight lanes and per-product
                 * input-0 byte selector in m[2..3]. Operand 0 names a
                 * whole register even though its swizzle field is zero. */
                u32 control = d >> 4 & 511u;
                if ((a & 0xe800u) || sw0 || sw1 != 0xe4 || mode != 0x90 ||
                    mask >= 4 || a >> 27 != 16 + mask || (d & ~0x1ff0u) != 0x40390008u ||
                    control > UNIFORMS - 2 ||
                    k->present[control] != 0xf || k->present[control + 1] != 0xf) return 0;
                const u32 *m0 = k->uniform[control], *m1 = k->uniform[control + 1];
                if (m0[0] != 0x55555555u || m0[1] != 0u ||
                    m1[0] != 0x55555555u || m1[1] != 0x76543210u ||
                    m1[2] != 0xfedcba98u || m1[3] != 0x300u) return 0;
                const int8_t *l = (const int8_t *)t[first], *r = (const int8_t *)y;
                int sum = 0;
                for (unsigned i = 0; i < 16; ++i) {
                    unsigned idx = (m0[2 + i / 8] >> (4 * (i % 8))) & 15u;
                    sum += l[idx] * r[i];
                }
                t[dst][mask] = (u32)sum;
                continue;
            }
            if ((type != F32 && type != F16 && type != S16 && type != U8) ||
                !lanes_op(k, a, type, mode, d, group, sw0, sw1, t[first], y, t[dst]))
                return 0;
            continue;
        }
        if (use & Z) {
            sw2 = (d >> 14 & 1023) | (d >> 15 & 7168);
            if (!read_vec(k, t, z, d >> 28, d >> 4 & 511, sw2, type)) return 0;
        } else if (d >> 3) return 0;
        if (op == LOAD || op == TABLE || op == STORE || op == WRITE) {
            /* Scalar word transfers carry mask xyzw. Narrow transfers
             * encode the element count minus one above the mask.
             * Narrow byte reads can encode a small row offset (0..3) in
             * bits 6:5 of the unsigned immediate (bits 10:9 of word d). */
            if (type == S32) {
                /* Direct gather indices use RGBA32I (0x321000b2) with sampler 0x10d910b0;
                 * scalar S32 images use R32I (0x444040b2) with zero sampler state. */
                u32 rf = x[3] & ~0x1000u;
                int ok_s32 = first + 1 < UNIFORMS && k->present[first + 1] == 0xf &&
                             ((op == TABLE && rf == 0x321000b2u &&
                               k->uniform[first + 1][2] == 0x10d910b0u && mask == 1) ||
                              ((op == TABLE || op == LOAD) && rf == 0x444040b2u &&
                               !k->uniform[first + 1][2] && (mask == 1 || mask == 15)));
                if (mode != 1024 || a >> 27 || (a & 2048) || !ok_s32) return 0;
            } else if (type == F32) {
                if (mode != 1024 || (mask != 15 && !(write && mask == 1)) || a >> 27 || (a & 2048)) return 0;
            } else if ((type != U8 && type != S8 && type != S16) || mode != 4 ||
                       mask || (a >> 11 & 1) == write) return 0;
            u32 y_off = 0;
            if (write) {
                if ((d & ~0x600u) == 0x78000008u) {
                    y_off = d >> 9 & 3u;
                    if (y_off && type != S8 && type != U8) return 0;
                } else if (d != 0x74000008u) return 0;
            } else if (!imm_store && (d & (unif_store ? 0x0fc00000u : 0xffc00000u))) return 0;
            /* Single-lane F32/S32 loads write X only, preserving other lanes
             * (e.g. wide Gather keeps the column in Z across high-word load). */
            int scalar = (type == F32 || type == S32) && mask == 1;
            if (group != 2 || sw0 != 0xe4 || (d & 7) || sw1 > 255 ||
                (scalar && type == F32 && (x[3] & ~0x1000u) == 0x32100034u) ||
                !transfer(k, first, op, type, (a >> 27)+1, y_off, x, y,
                          write && !scalar ? t[dst] : z, &clip)) return 0;
            if (scalar) t[dst][0] = z[0];
            continue;
        }
        if ((a & 2048) || !mask || a >> 27) return 0;
        if (op == MEM_LOAD) {
            if (type != F32 || mode != 1028 || cond || group != 2 || sw0 ||
                first >= UNIFORMS || !k->image[first] || k->image[first]->writable) return 0;
            const struct sh_view *v = k->image[first];
            uint64_t addr = (uint64_t)x[0] + y[0];
            if (addr < v->base || addr - v->base > v->bytes || (addr - v->base) % 4 ||
                v->bytes - (addr - v->base) < 4) return 0;
            u32 word;
            memcpy(&word, v->data + (addr - v->base), 4);
            for (unsigned i = 0; i < 4; ++i)
                if (mask & (1u << i)) t[dst][i] = word;
            continue;
        }
        if (op == CONVERT) {
            if (type != F16 || mode != 2 || sw0 >= 256 ||
                (d & 7u) != 7u || sw1 != (2u << 11) || (c >> 7 & 511u)) return 0;
            for (unsigned i = 0; i < 4; ++i) {
                if (!(mask & 1u << i)) continue;
                uint16_t h;
                if (!f32_to_half(x[i], &h)) return 0;
                t[dst][i] = h;
            }
            continue;
        }
        if (op == DIV || op == LOG2 || op == SIN) {
            if (!fold_pair(k, code, count, &pc, budget, op, type, dst, mask, mode,
                           d & 7, sw1, d >> 28, sw2, y[0], z[0], t)) return 0;
            continue;
        }
        if (op == MOV && (mode == 0x44 || mode == 6)) mode = 4;
        if (op == SELECT && mode == 0x444) mode = 1028;
        if ((type == F32 || op == SELECT || op == CMP) && mode == 1028) mode = 4; /* Denormal/select bit. */
        int rtz = type == F32 && (op == ADD || op == MUL) && mode == 5;
        if (rtz) mode = 4;
        if ((op == F2IRND || op == I2F) && (type == S32 || type == U32) && mode == 6) mode = 4;
        if (op == F2I && (type == S32 || type == U32) && mode == 5) mode = 4;
        if (mode != (op == CLAMP ? 1028u : 4u)) return 0;
        if (op == SWIZZLE) {
            if (mask != 15 || sw0 != 0xe4u || sw1 != (sw1 & 3u) * 0x55u ||
                (d >> 28) != 7u || (sw2 >> 11) != 2u) return 0;
            if (type == U8) {
                if (z[0] != 0x000fu || (y[0] >> 16)) return 0;
                for (unsigned i = 0; i < 4; ++i) {
                    unsigned index = y[0] >> (4*i) & 15u;
                    ((uint8_t *)t[dst])[i] = ((const uint8_t *)x)[index];
                }
                continue;
            }
            if (type == S16) {
                if (z[0] != 0xffffu) return 0;
                uint16_t in[8], out[8];
                memcpy(in, x, sizeof in);
                for (unsigned i = 0; i < 8; ++i) {
                    unsigned index = y[0] >> (4*i) & 15u;
                    if (index >= 8u) return 0;
                    out[i] = in[index];
                }
                memcpy(t[dst], out, sizeof out);
                continue;
            }
            return 0;
        }
        if (op == DP4) {
            if (type != F32) return 0;
            float p0 = operand(flush(bits(operand(x[0]) * operand(y[0]))));
            float p1 = operand(flush(bits(operand(x[1]) * operand(y[1]))));
            float p2 = operand(flush(bits(operand(x[2]) * operand(y[2]))));
            float p3 = operand(flush(bits(operand(x[3]) * operand(y[3]))));
            float s0 = operand(flush(bits(p0 + p1)));
            float s1 = operand(flush(bits(p2 + p3)));
            u32 value = flush(bits(s0 + s1));
            for (unsigned i = 0; i < 4; ++i)
                if (mask & (1u << i)) t[dst][i] = value;
            continue;
        }
        if (type != S32 && type != U32 && type != F32) return 0;
        for (unsigned i = 0; i < 4; ++i) {
            if (!(mask & 1u << i)) continue;
            u32 l = x[i], m = y[i], r = z[i], value;
            int test = cond && predicate(cond, type, l, m);
            if (type == F32) {
                if (op == MOV && cond && !test) continue;
                if (!floating(op, l, m, r, test, rtz, &t[dst][i])) return 0;
                continue;
            }
            int32_t s = l;
            switch (op) {
            case MOV:
                if (cond && !test) continue;
                value = r;
                break;
            case SELECT: value = test ? m : r; break;
            case CMP: value = test ? r : 0; break;
            case I2F: value = bits((float)number(type, l)); break;
            case F2I: case F2IRND: {
                float f = op == F2I ? truncf(operand(l)) : round_even(operand(l));
                if (isnan(f)) value = 0;
                else if (type == S32)
                    value = f >= 0x1p31f ? (u32)INT32_MAX :
                            f <= -0x1p31f ? (u32)INT32_MIN : (u32)(int32_t)f;
                else
                    value = f <= 0.f ? 0u : f >= 0x1p32f ? UINT32_MAX : (u32)f;
                break;
            }
            case ADD: value = l + r; break;
            case MULLO: value = l * m; break;
            case MULHI: value = type == S32 ? (u32)(((int64_t)s * (int32_t)m) >> 32)
                                            : (u32)(((uint64_t)l * m) >> 32); break;
            case IMAD: value = l * m + r; break;
            case SHL: value = l << (r & 31); break;
            case SHR: value = type == S32 ? (u32)(s >> (r & 31)) : l >> (r & 31); break;
            case AND: value = l & r; break;
            case OR: value = l | r; break;
            case NOT: value = ~r; break;
            case XOR: value = l ^ r; break;
            case SIGN: value = type == S32 && (int32_t)r < 0 ? UINT32_MAX : r != 0; break;
            case ABS: value = type == S32 && (int32_t)r < 0 ? -r : r; break;
            case CLAMP:
                if (type != S32 || m > INT32_MAX) return 0;
                value = s < 0 ? 0 : l > m ? m : l;
                break;
            case ADDSAT: {
                if (type != S32) return 0;
                int64_t sum = (int64_t)s + (int32_t)r;
                value = sum < INT32_MIN ? INT32_MIN : sum > INT32_MAX ? INT32_MAX : sum;
                break;
            }
            default: return 0;
            }
            t[dst][i] = value;
        }
    }
    return clip != REQUIRE_CLIP;
}

int sh_run(const u32 *code, size_t instructions, const u32 *state, size_t words,
           const struct sh_view *views, size_t count, uint64_t *budget)
{
    struct kernel k = {0};
    if (!state || !code || (count && !views) || !instructions || instructions > UINT32_MAX / 4 ||
        !budget || words < 8+74 || count > UNIFORMS) return 0;
    const u32 *d = state + words - 74;
    k.temps = d[16];
    unsigned dim = d[39] & 255;
    if (d[3] != instructions || d[11] != instructions - 1 || !k.temps || k.temps > REGISTERS ||
        (d[53] != 1 && d[53] != 4 && d[53] != 8) || (d[55] != 1 && d[55] != 4) ||
        (dim != 2 && dim != 3) || (dim == 3 ? d[57] != 1 :
         (d[57] || d[61] != UINT32_MAX || d[64] != 1023))) return 0;
    k.group_width = (d[62]+1)*d[53];
    k.group_height = (d[63]+1)*d[55];
    static const u32 setup[8] = {0x080102a4,0, 0x08010420,0, 0x08010416,0, 0x08010409,0};
    int seen_setup = 0;
    const u32 *first = state;
    if (*state == 0x08015580) {
        if (words < 6+8+74) return 0;
        first += 6;
    }
    for (const u32 *p = first; p < d;) {
        if (!seen_setup && d - p >= 8 && !memcmp(p, setup, sizeof setup)) {
            seen_setup = 1;
            p += 8;
            continue;
        }
        if ((p[0] & 0xfffffc00u) == 0x0804d800u && d - p >= 6) {
            u32 index = p[0] - 0x0804d800u;
            /* SDK uniform packets after setup can each carry a padding sentinel. */
            int late = seen_setup && p[5] == 0xdeadbeef;
            if (index % 4 || index / 4 >= UNIFORMS ||
                (!late && p[5] != 0x18000000u) || k.present[index / 4])
                return 0;
            k.present[index / 4] = 0xf;
            memcpy(k.uniform[index / 4], p + 1, sizeof(vec));
            p += 6;
            continue;
        }
        if ((p[0] & 0xfffffc00u) == 0x0801d800u && d - p >= 2) {
            u32 index = p[0] - 0x0801d800u, slot = index / 4, lane = index % 4;
            if (slot >= UNIFORMS || (k.present[slot] & (1u << lane))) return 0;
            k.present[slot] |= (uint8_t)(1u << lane);
            k.uniform[slot][lane] = p[1];
            p += 2;
            continue;
        }
        return 0;
    }
    if (!seen_setup) return 0;
    for (size_t i = 0; i < count; ++i) {
        u32 slot = views[i].slot;
        if (slot >= UNIFORMS || k.present[slot] != 0xf || k.image[slot] ||
            !views[i].data || views[i].bytes > UINT32_MAX - views[i].base) return 0;
        k.image[slot] = views+i;
        k.uniform[slot][0] = views[i].base;
    }
    /* Dispatch encodes the last group and the last local thread.
     * Larger grids need the coordinate expansion prefix. */
    u32 extent[3] = {1,1,1}, group = 1;
    for (unsigned i = 0; i < dim; ++i) {
        if (d[59+i] >= 65536 || d[62+i] > 1023) return 0;
        group *= d[62+i]+1;
        extent[i] = (d[59+i]+1) * (d[62+i]+1);
        if (extent[i] > 65536) return 0;
    }
    if ((group+3)/4 != d[45]) return 0;
    for (size_t i = 0; i < instructions; ++i) {
        const u32 *p = code + 4*i;
        if (((p[0] & 63) | ((p[2] >> 16 & 1) << 6)) == BRANCH) {
            u32 target = p[3] >> 7;
            if (target >= (1u << 15) || target > instructions) return 0;
            k.targets[target / 32] |= 1u << (target % 32);
            if (target && target < instructions && pair_op(code + 4*(target - 1))) return 0;
        }
    }
    for (u32 z = 0; z < extent[2]; ++z)
        for (u32 y = 0; y < extent[1]; ++y)
            for (u32 x = 0; x < extent[0]; ++x) {
                vec t[REGISTERS] = {{x*d[53], y*d[55], z, 0}};
                if (!thread_run(&k, code, instructions, t, budget)) return 0;
            }
    return 1;
}
