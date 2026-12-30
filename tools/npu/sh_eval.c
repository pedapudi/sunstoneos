#include "sh_eval.h"
#include <math.h>
#include <string.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "SH byte lanes require a little-endian host"
#endif

typedef uint32_t u32;
typedef u32 vec[4];
enum { F32 = 0, S32 = 1, S8 = 2, S16 = 5, U32 = 6, U8 = 7 };
enum { ADD = 1, MAD = 2, MUL = 3, MOV = 9, RCP = 12, RSQ = 13, SELECT = 15,
       SET = 16, EXP2 = 17, LOG2 = 0x12, BRANCH = 0x16, SQRT = 0x21, FLOOR = 0x25, CEIL = 0x26,
       SWIZZLE = 0x2b, I2F = 0x2d, F2I = 0x2e, F2IRND = 0x2f, CMP = 0x31,
       LOAD = 0x34, STORE = 0x35, CLAMP = 0x36, ADDSAT = 0x3b,
       MULLO = 0x3c, MULHI = 0x40, DOT = 0x45, IMAD = 0x4c, ABS = 0x57,
       SHL = 0x59, SHR = 0x5a, OR = 0x5c, AND = 0x5d, XOR = 0x5e, NOT = 0x5f,
       DIV = 0x64, TABLE = 0x79, WRITE = 0x7a };

/* Interpreter storage bounds only. */
enum { REGISTERS = 16, UNIFORMS = 64 };
struct kernel {
    vec uniform[UNIFORMS];
    uint64_t present;
    unsigned temps, group_width;
    const struct sh_view *image[UNIFORMS];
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
    else if (group == 2 && reg < UNIFORMS && (k->present & (1ull << reg))) v = k->uniform[reg];
    else return 0;
    if (sw >> 10 || ((sw & 512) && type != F32)) return 0;
    for (unsigned i = 0; i < 4; ++i) {
        u32 value = v[sw >> (2*i) & 3];
        if (sw & 512) value &= 0x7fffffff;
        if (sw & 256) value = type == F32 ? value ^ 0x80000000 : -value;
        out[i] = value;
    }
    return 1;
}

static int transfer(const struct kernel *k, u32 slot, u32 op, u32 type, u32 cells,
                    const vec desc, const vec coord, vec data)
{
    const struct sh_view *v = k->image[slot];
    int store = op == STORE || op == WRITE, explicit_base = op == LOAD || op == STORE;
    u32 cell = type == F32 ? 4 : type == S16 ? 2 : 1;
    u32 format = cell == 4 ? 0x44404032 : cell == 2 ? 0x44404071 : 0x444041f0;
    if (!v || store != v->writable || cells * cell > sizeof(vec)) return 0;
    u32 x = coord[0], y = coord[1], width = desc[2] & 65535, height = desc[2] >> 16;
    if ((desc[3] & ~0x1000u) != format || (!(desc[3] & 0x1000) && height != 1)) return 0;
    /* Pitch counts bytes. Explicit pointers can name one word within
     * a wider row, in which case the descriptor has width one. */
    u32 pitch = desc[1], base = explicit_base ? coord[2] : desc[0];
    if (!width || y >= height || pitch < width*cell || pitch % cell || base % cell ||
        base < v->base || base - v->base >= v->bytes || coord[2] != coord[3]) return 0;
    if (pitch != width*cell && !(explicit_base && cell == 4 && desc[2] == 0x10001)) return 0;
    if (!store) memset(data, 0, sizeof(vec));
    /* The byte kernels and implicit images rely on horizontal clipping.
     * Explicit word kernels branch around padded threads before access. */
    if (x >= width) return (!explicit_base || cell == 1) && x / k->group_width == (width-1) / k->group_width;
    if (cells > width - x) cells = width - x;
    uint64_t offset = (base - v->base) + (uint64_t)y * pitch + x * cell;
    u32 bytes = cells * cell;
    if (offset + bytes > v->bytes) return 0;
    if (store) memcpy(v->data + offset, data, bytes);
    else memcpy(data, v->data + offset, bytes);
    return 1;
}

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, 4);
    return word;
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
    double a = number(type, x), b = number(type, y);
    switch (cond) {
    case 1: return a > b;
    case 2: return a < b;
    case 3: return a >= b;
    case 4: return a <= b;
    case 5: return a == b;
    case 6: return a != b;
    case 11: return a != 0;
    default: return 0;
    }
}

static int floating(u32 op, u32 l, u32 m, u32 r, int test, u32 *out)
{
    float x = operand(l), y = operand(m), z = operand(r), value;
    switch (op) {
    case MOV: *out = r; return 1;
    case SELECT: *out = test ? m : r; return 1;
    case SET: value = test; break;
    case ADD: value = x + z; break;
    case MUL: value = x * y; break;
    case MAD: value = fmaf(x, y, z); break;
    case RCP: value = 1.f/z; break;
    case RSQ: value = 1.f/sqrtf(z); break;
    case SQRT: value = sqrtf(z); break;
    case EXP2: value = exp2f(z); break;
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
    case BRANCH: case SET: case MUL: case MULLO: case MULHI: case CLAMP: return X | Y;
    case MOV: return cond ? X | Y | Z : Z;
    case ABS: case NOT: case RCP: case RSQ: case SQRT: case EXP2: case LOG2:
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
    return op == DIV || op == LOG2;
}

/* math_alu emits DIV or LOG2 as two architecture-specific .xy factors
 * with round-toward-zero, immediately multiplied into .x. Fold the pair
 * as one host scalar operation without fabricating individual factors. */
static int fold_pair(const u32 *code, u32 count, u32 *pc, uint64_t *budget,
                     u32 op, u32 type, u32 dst, u32 mask, u32 mode,
                     u32 g1, u32 sw1, u32 g2, u32 sw2, u32 lhs, u32 rhs, vec *t)
{
    if (type != F32 || mask != 3 || (mode & ~1024u) != 5 || *pc >= count) return 0;
    if ((op == DIV && g1 != 7 && (sw1 & 3) != (sw1 >> 2 & 3)) ||
        (g2 != 7 && (sw2 & 3) != (sw2 >> 2 & 3))) return 0;
    if (!*budget) return 0;
    --*budget;
    const u32 *q = code + 4*(*pc)++;
    u32 a = q[0], b = q[1], c = q[2], d = q[3];
    u32 op2 = (a & 63) | ((c >> 16 & 1) << 6), type2 = (b >> 19 & 4) | (c >> 30);
    u32 dst2 = a >> 16 & 63, mask2 = a >> 23 & 15, cond2 = a >> 6 & 31;
    u32 sw0 = (b >> 22) | ((c & 7) << 10), swy = c >> 17 & 8191;
    if (op2 != MUL || type2 != F32 || !(a >> 12 & 1) || dst2 != dst || mask2 != 1 || cond2 ||
        (a & 0xf840e800u) || (b & 2047) != mode - 1 || ((b >> 11 & X) | (c >> 5 & Y) | (d >> 1 & Z)) != (X | Y) ||
        (c >> 3 & 7) || (b >> 12 & 511) != dst || (d & 7) || (c >> 7 & 511) != dst || (d >> 3) ||
        !((sw0 == 0 && swy == 0x55) || (sw0 == 0x55 && swy == 0))) return 0;
    float value = op == DIV ? operand(lhs) / operand(rhs) : log2f(operand(rhs));
    t[dst][0] = flush(bits(value));
    t[dst][1] = 0x7fc00000u; /* Clobbered factor lane is unspecified. */
    return 1;
}

static int thread_run(const struct kernel *k, const u32 *code, u32 count, vec *t, uint64_t *budget)
{
    for (u32 pc = 0; pc < count;) {
        if (!*budget) return 0;
        --*budget;
        const u32 *p = code + 4*pc++;
        u32 a = p[0], b = p[1], c = p[2], d = p[3];
        u32 op = (a & 63) | ((c >> 16 & 1) << 6), type = (b >> 19 & 4) | (c >> 30);
        u32 dst = a >> 16 & 63, mask = a >> 23 & 15, cond = a >> 6 & 31;
        u32 first = b >> 12 & 511, group = c >> 3 & 7;
        u32 write = op != BRANCH && op != STORE && op != WRITE;
        unsigned use = sources(op, cond);
        if (!use || (a >> 12 & 1) != write || dst >= k->temps || (!write && dst) ||
            (a & 0x0040e000) || (op != BRANCH && (d & 0x81002000))) return 0;
        int compare = op == BRANCH || op == CMP || op == SELECT || op == SET;
        if ((compare && !cond) || (cond && !compare && op != MOV) ||
            (cond > 6 && !(op == SELECT && cond == 11))) return 0;
        /* Snapshot all operands before any masked writeback. The branch
         * target and the DP16 control map occupy the third source. */
        vec x = {0}, y = {0}, z = {0};
        u32 sw0 = (b >> 22) | ((c & 7) << 10), sw1 = c >> 17 & 8191, sw2 = 0;
        u32 enabled = (b >> 11 & X) | (c >> 5 & Y) | (d >> 1 & Z);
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
                (type != U32 && type != S32)) return 0;
            if (predicate(cond, type, x[0], y[0])) pc = target;
            continue;
        }
        if (op == DOT) {
            /* Only the signed DP16 identity map. Operand 0 names a
             * whole register even though its swizzle field is zero. */
            static const u32 map[] = {0x55555555,0,0x76543210,0xfedcba98,
                                      0x55555555,0x76543210,0xfedcba98,0x300};
            if (type != S32 || (a & 2048) || group || sw0 || sw1 != 0xe4 || mode != 0x90 ||
                mask >= 4 || a >> 27 != 16 + mask || d != 0x40390088 ||
                (k->present & 0x300) != 0x300 || memcmp(k->uniform + 8, map, sizeof map)) return 0;
            const int8_t *l = (const int8_t *)t[first], *r = (const int8_t *)y;
            int sum = 0;
            for (unsigned i = 0; i < 16; ++i) sum += l[i] * r[i];
            t[dst][mask] = sum;
            continue;
        }
        if (use & Z) {
            sw2 = (d >> 14 & 1023) | (d >> 15 & 7168);
            if (!read_vec(k, t, z, d >> 28, d >> 4 & 511, sw2, type)) return 0;
        } else if (d >> 3) return 0;
        if (op == LOAD || op == TABLE || op == STORE || op == WRITE) {
            /* Scalar word transfers carry mask xyzw. Narrow transfers
             * encode the element count minus one above the mask. */
            if (type == F32) {
                if (mode != 1024 || mask != 15 || a >> 27 || (a & 2048)) return 0;
            } else if ((type != U8 && type != S8 && type != S16) || mode != 4 ||
                       mask || (a >> 11 & 1) == write) return 0;
            if (group != 2 || sw0 != 0xe4 || (d & 7) || sw1 > 255 ||
                (write ? d != 0x78000008 && d != 0x74000008 : (d & 0xffc00000) != 0) ||
                !transfer(k, first, op, type, (a >> 27)+1, x, y, write ? t[dst] : z)) return 0;
            continue;
        }
        if ((a & 2048) || !mask || a >> 27) return 0;
        if (op == DIV || op == LOG2) {
            if (!fold_pair(code, count, &pc, budget, op, type, dst, mask, mode,
                           d & 7, sw1, d >> 28, sw2, y[0], z[0], t)) return 0;
            continue;
        }
        if (type == F32 && mode == 1028) mode = 4; /* Denormal request. */
        if (mode != (op == CLAMP ? 1028u : 4u)) return 0;
        if (op == SWIZZLE) {
            if (type != U8 || mask != 15 || y[0] != 0xc840 || d != 0x780000fa ||
                (c >> 17 & 255) != 0xff) return 0;
            for (unsigned i = 0; i < 4; ++i) {
                unsigned index = y[0] >> (4*i) & 15;
                ((uint8_t *)t[dst])[i] = ((uint8_t *)x)[index];
            }
            continue;
        }
        if (type != S32 && type != U32 && type != F32) return 0;
        for (unsigned i = 0; i < 4; ++i) {
            if (!(mask & 1u << i)) continue;
            u32 l = x[i], m = y[i], r = z[i], value;
            int test = cond && predicate(cond, type, l, m);
            if (type == F32) {
                if ((op == MOV && cond) || !floating(op, l, m, r, test, &t[dst][i])) return 0;
                continue;
            }
            int32_t s = l;
            if ((op == SHL || op == SHR) && r >= 32) return 0;
            switch (op) {
            case MOV:
                if (cond && !test) continue;
                value = r;
                break;
            case SELECT: value = test ? m : r; break;
            case CMP: value = test ? r : 0; break;
            case I2F: value = bits((float)number(type, l)); break;
            case F2I: case F2IRND: {
                float f = op == F2I ? truncf(operand(l)) : nearbyintf(operand(l));
                if (type == S32 ? !(f >= -0x1p31f && f < 0x1p31f) : !(f >= 0 && f < 0x1p32f)) return 0;
                value = type == S32 ? (u32)(int32_t)f : (u32)f;
                break;
            }
            case ADD: value = l + r; break;
            case MULLO: value = l * m; break;
            case MULHI: value = type == S32 ? (u32)(((int64_t)s * (int32_t)m) >> 32)
                                            : (u32)(((uint64_t)l * m) >> 32); break;
            case IMAD: value = l * m + r; break;
            case SHL: value = l << r; break;
            case SHR: value = type == S32 ? (u32)(s >> r) : l >> r; break;
            case AND: value = l & r; break;
            case OR: value = l | r; break;
            case NOT: value = ~r; break;
            case XOR: value = l ^ r; break;
            case ABS: value = (int32_t)r < 0 ? -r : r; break;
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
    return 1;
}

int sh_run(const u32 *code, size_t instructions, const u32 *state, size_t words,
           const struct sh_view *views, size_t count, uint64_t budget)
{
    struct kernel k = {0};
    if (!state || !code || (count && !views) || !instructions || instructions > UINT32_MAX / 4 || words < 6+8+74 ||
        (words - 6-8-74) % 6 || count > UNIFORMS) return 0;
    const u32 *d = state + words - 74;
    k.temps = d[16];
    k.group_width = 4*d[53];
    if (d[3] != instructions || d[11] != instructions - 1 || !k.temps || k.temps > REGISTERS ||
        (d[53] != 1 && d[53] != 4) || d[55] != 1 || d[57] != 1 || d[62] != 3) return 0;
    for (const u32 *p = state + 6; p < d - 8; p += 6) {
        u32 index = p[0] - 0x0804d800;
        if (index % 4 || index / 4 >= UNIFORMS || (k.present & (1ull << (index / 4)))) return 0;
        k.present |= 1ull << (index / 4);
        memcpy(k.uniform[index / 4], p+1, sizeof(vec));
    }
    for (size_t i = 0; i < count; ++i) {
        u32 slot = views[i].slot;
        if (slot >= UNIFORMS || !(k.present & (1ull << slot)) || k.image[slot] ||
            !views[i].data || views[i].bytes > UINT32_MAX - views[i].base) return 0;
        k.image[slot] = views+i;
        k.uniform[slot][0] = views[i].base;
    }
    /* Dispatch encodes the last group and the last local thread.
     * Larger grids need the coordinate expansion prefix. */
    u32 extent[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (d[59+i] >= 65536 || d[62+i] > 3) return 0;
        extent[i] = (d[59+i]+1) * (d[62+i]+1);
        if (extent[i] > 65536) return 0;
    }
    if (d[45] != (d[63]+1)*(d[64]+1)) return 0;
    for (size_t i = 0; i < instructions; ++i) {
        const u32 *p = code + 4*i;
        if (((p[0] & 63) | ((p[2] >> 16 & 1) << 6)) == BRANCH) {
            u32 target = p[3] >> 7;
            if (target && target < instructions && pair_op(code + 4*(target - 1))) return 0;
        }
    }
    for (u32 z = 0; z < extent[2]; ++z)
        for (u32 y = 0; y < extent[1]; ++y)
            for (u32 x = 0; x < extent[0]; ++x) {
                vec t[REGISTERS] = {{x*d[53], y, z, 0}};
                if (!thread_run(&k, code, instructions, t, &budget)) return 0;
            }
    return 1;
}
