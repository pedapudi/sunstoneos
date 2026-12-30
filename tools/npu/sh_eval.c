#include "sh_eval.h"
#include <string.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "SH byte lanes require a little-endian host"
#endif

typedef uint32_t u32;
typedef u32 vec[4];
enum { S32 = 1, S8 = 2, U32 = 6, U8 = 7 };
enum { ADD = 1, MOV = 9, BRANCH = 0x16, SWIZZLE = 0x2b, CMP = 0x31,
       LOAD = 0x34, STORE = 0x35, CLAMP = 0x36, ADDSAT = 0x3b,
       MULLO = 0x3c, MULHI = 0x40, DOT = 0x45, IMAD = 0x4c, ABS = 0x57,
       SHL = 0x59, SHR = 0x5a, XOR = 0x5e, TABLE = 0x79, WRITE = 0x7a };

/* Interpreter storage bounds only. */
enum { REGISTERS = 16 };
struct kernel {
    vec uniform[REGISTERS];
    unsigned present, temps;
    const struct sh_view *image[REGISTERS];
};

static int read_vec(const struct kernel *k, vec *t, vec out, u32 group, u32 reg, u32 sw)
{
    const u32 *v;
    if (group == 0 && reg < k->temps) v = t[reg];
    else if (group == 2 && reg < REGISTERS && (k->present & (1u << reg))) v = k->uniform[reg];
    else return 0;
    for (unsigned i = 0; i < 4; ++i) out[i] = v[sw >> (2*i) & 3];
    return 1;
}

static int transfer(const struct sh_view *v, u32 op, u32 bytes, const vec desc, const vec coord,
                    vec data)
{
    int store = op == STORE || op == WRITE;
    if (!v || store != v->writable || bytes > 16) return 0;
    if (desc[3] != 0x444051f0 && !(desc[3] == 0x444041f0 && desc[2] >> 16 == 1)) return 0;
    u32 x = coord[0], y = coord[1], width = desc[2] & 65535;
    if (y >= desc[2] >> 16 || width != desc[1]) return 0;
    /* LOAD and STORE use a computed plane pointer. TABLE and WRITE
     * address a single plane relative to the image uniform. */
    u32 base = op == LOAD || op == STORE ? coord[2] : desc[0];
    if (base < v->base || coord[2] != coord[3]) return 0;
    uint64_t offset = (uint64_t)(base - v->base) + y * width + x;
    if (!store) memset(data, 0, sizeof(vec));
    if (x >= width) return 1;
    if (bytes > width - x) bytes = width - x;
    if (offset + bytes > v->bytes) return 0;
    if (store) memcpy(v->data + offset, data, bytes);
    else memcpy(data, v->data + offset, bytes);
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
        if ((a >> 12 & 1) != write || dst >= k->temps ||
            (cond && op != BRANCH && op != CMP)) return 0;
        /* No indexing or source modifiers except third-source negate.
         * A branch carries its target where source 2 would be. */
        if ((a & 0x0040e000) || (b >> 30) || (c & 0x3e000007) || (d >> 31)) return 0;
        /* Snapshot all operands before any masked writeback. */
        vec x = {0}, y = {0}, z = {0};
        if (!!(b & 2048) != (op != MOV && op != ABS) ||
            ((b & 2048) && !read_vec(k, t, x, group, first, b >> 22))) return 0;
        int second = op == BRANCH || op == MULLO || op == MULHI || op == IMAD || op == CMP ||
                     op == CLAMP || op == SWIZZLE || op == DOT || op == TABLE ||
                     op == LOAD || op == STORE || op == WRITE;
        if (!!(c & 64) != second ||
            (second && !read_vec(k, t, y, d & 7, c >> 7 & 511, c >> 17))) return 0;
        if (op == BRANCH) {
            u32 target = d >> 7;
            if ((b & 2047) != 4 || (d & 120) || target > count || type != U32 || (cond != 3 && cond != 6)) return 0;
            if (cond == 3 ? x[0] >= y[0] : x[0] != y[0]) pc = target;
            continue;
        }
        if (op == DOT) {
            /* Only the signed DP16 identity map. Operand 0 names a
             * whole register even though its swizzle field is zero. */
            static const u32 map[] = {0x55555555,0,0x76543210,0xfedcba98,
                                      0x55555555,0x76543210,0xfedcba98,0x300};
            if (type != S32 || group || b >> 22 || (b & 2047) != 0x90 ||
                mask >= 4 || a >> 27 != 16 + mask || d != 0x40390088 ||
                (k->present & 0x300) != 0x300 || memcmp(k->uniform + 8, map, sizeof map)) return 0;
            const int8_t *l = (const int8_t *)t[first], *r = (const int8_t *)y;
            int sum = 0;
            for (unsigned i = 0; i < 16; ++i) sum += l[i] * r[i];
            t[dst][mask] = sum;
            continue;
        }
        int third = op != MULHI && op != MULLO && op != CLAMP;
        if (!!(d & 8) != third || (b & 2047) != (op == CLAMP ? 1028u : 4u)) return 0;
        if (third) {
            if ((d & 0xffffe000) == 0x78000000) {
                for (unsigned i = 0; i < 4; ++i) z[i] = d >> 4 & 511;
            } else {
                if ((d & 0x0f802000) || !read_vec(k, t, z, d >> 28, d >> 4 & 511, d >> 14)) return 0;
                if (d & (1u << 22))
                    for (unsigned i = 0; i < 4; ++i) z[i] = -z[i];
            }
        }
        if (op == LOAD || op == TABLE || op == STORE || op == WRITE) {
            if (group != 2 || b >> 22 != 0xe4 || mask || (type != U8 && type != S8) ||
                (write && d != 0x78000008) || (a >> 11 & 1) == write ||
                !transfer(k->image[first], op, (a >> 27)+1, x, y, write ? t[dst] : z)) return 0;
            continue;
        }
        if (op == SWIZZLE) {
            if (type != U8 || mask != 15 || y[0] != 0xc840 || d != 0x780000fa ||
                (c >> 17 & 255) != 0xff) return 0;
            for (unsigned i = 0; i < 4; ++i) {
                unsigned index = y[0] >> (4*i) & 15;
                ((uint8_t *)t[dst])[i] = ((uint8_t *)x)[index];
            }
            continue;
        }
        if ((type != S32 && type != U32) || !mask || a >> 27) return 0;
        for (unsigned i = 0; i < 4; ++i) {
            if (!(mask & 1u << i)) continue;
            u32 l = x[i], m = y[i], r = z[i], value;
            int32_t s = l;
            if ((op == SHL || op == SHR) && r >= 32) return 0;
            switch (op) {
            case MOV: value = r; break;
            case ADD: value = l + r; break;
            case MULLO: value = l * m; break;
            case MULHI: value = type == S32 ? (u32)(((int64_t)s * (int32_t)m) >> 32)
                                            : (u32)(((uint64_t)l * m) >> 32); break;
            case IMAD: value = l * m + r; break;
            case SHL: value = l << r; break;
            case SHR: value = type == S32 ? (u32)(s >> r) : l >> r; break;
            case XOR: value = l ^ r; break;
            case ABS: value = (int32_t)r < 0 ? -r : r; break;
            case CMP:
                if (type != U32 || cond != 3) return 0;
                value = l >= m ? r : 0;
                break;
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
        (words - 6-8-74) % 6 || count > REGISTERS) return 0;
    const u32 *d = state + words - 74;
    k.temps = d[16];
    if (d[3] != instructions || d[11] != instructions - 1 || !k.temps || k.temps > REGISTERS ||
        (d[53] != 1 && d[53] != 4) || d[55] != 1 || d[57] != 1 || d[62] != 3) return 0;
    for (const u32 *p = state + 6; p < d - 8; p += 6) {
        u32 index = p[0] - 0x0804d800;
        if (index % 4 || index / 4 >= REGISTERS) return 0;
        k.present |= 1u << (index / 4);
        memcpy(k.uniform[index / 4], p+1, sizeof(vec));
    }
    for (size_t i = 0; i < count; ++i) {
        u32 slot = views[i].slot;
        if (slot >= REGISTERS || !(k.present & (1u << slot)) || k.image[slot] ||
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
    for (u32 z = 0; z < extent[2]; ++z)
        for (u32 y = 0; y < extent[1]; ++y)
            for (u32 x = 0; x < extent[0]; ++x) {
                vec t[REGISTERS] = {{x*d[53], y, z, 0}};
                if (!thread_run(&k, code, instructions, t, &budget)) return 0;
            }
    return 1;
}
