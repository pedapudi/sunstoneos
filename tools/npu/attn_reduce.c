#include "attn_reduce.h"
#include "activation.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;
enum { HEADS = 4, ROWS = 64, KEYS = 128, SPAN = KEYS + ROWS - 1, STRIDE = SPAN - 1,
       VECTOR = HEADS * ROWS * 2, MATRIX = VECTOR * KEYS, SHIFTED = VECTOR * STRIDE,
       BASE = 96 * 1024, COMBINED = BASE + SHIFTED, SCORES = COMBINED + VECTOR * SPAN,
       PEAK = SCORES - VECTOR, POSITIVE = PEAK - VECTOR };
enum pass { COMBINE, LOAD_MASK, APPLY_MASK, REDUCE, STORE, DIFFERENCE, RELU, MERGE };

/* Zero SRAM addresses select vector registers or graph I/O. The shifted
 * relative matrix retains its full stride. After the sum, its storage
 * becomes available for the difference between the two maxima. */
struct transfer {
    u32 layer, mode, source, destination, second;
};

static const struct transfer transfers[] = {
    [COMBINE]    = {5,  2, SCORES,   COMBINED, BASE},
    [LOAD_MASK]  = {6, 15, 0,        0,        0},
    [APPLY_MASK] = {6, 14, COMBINED, SCORES,   0},
    [REDUCE]     = {7, 15, SCORES,   0,        0},
    [STORE]      = {7, 12, 0,        PEAK,     0},
    [DIFFERENCE] = {8,  0, 0,        BASE,     PEAK},
    [RELU]       = {9,  6, BASE,     POSITIVE, 0},
    [MERGE]      = {10, 0, PEAK,     0,        POSITIVE}
};

static int valid(const struct npu_attention *f)
{
    /* The fixed-point paths shift right. Each binary16 scale is positive
     * in log2 units, so its high exponent bit occupies descriptor word 27. */
    return f && f->mask > 0 && f->mask <= f->combined &&
           f->combined <= f->content && f->content <= 15 &&
           f->combined <= f->relative && f->relative <= 15 &&
           f->maximum > 0 && f->maximum <= f->diff && f->diff <= 15;
}

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

/* The mask occupies V11 in two halves. The reduction reuses V11 for
 * row maxima and writes those to a binary16 ring before the merge. */
static u32 program(enum pass pass, u32 slot, u32 *p)
{
    enum { IO, A, B, SCALE, OFFSET, V11 = 11, MAX = 15 };
    enum { ADD = 1, CLAMP = 2, MOVE = 1 };
    if (pass == COMBINE || pass == RELU) return 0;
    if (pass == DIFFERENCE || pass == MERGE) {
        u32 scratch[48];
        sp_descriptor(pass == DIFFERENCE ? SP_SUB : SP_ADD, ROWS, 1, scratch, p);
        p[1] = slot;
        return 6;
    }
    p[0] = 0x08010e5b;
    p[1] = slot;
    sp_pair(p + 2, (pass == APPLY_MASK ? 2u : 1u) << 16, pass == STORE ? 2u << 17 : 0);
    sp_pair(p + 6, pass == APPLY_MASK ? 1 | 3 << 8 : 0, 0);
    u32 control = 1 << 10;
    if (pass == LOAD_MASK || pass == REDUCE) control |= 1 << 4;
    if (pass == REDUCE) control |= 0x15000000 | 1u << 29;
    sp_pair(p + 10, control, 0);
    if (pass == APPLY_MASK) {
        sp_pair(p + 14, sp_unit(CLAMP, A, SCALE, IO) << 16 | sp_unit(ADD, V11, OFFSET, V11),
                sp_unit(MOVE, B, V11, IO));
        sp_pair(p + 18, sp_unit(ADD, IO, B, A), 0);
        return 5;
    }
    if (pass == STORE) sp_pair(p + 14, 0, sp_unit(MOVE, IO, V11, IO));
    else sp_pair(p + 14, sp_unit(CLAMP, pass == REDUCE ? MAX : V11, SCALE, IO) << 16, 0);
    return 4;
}

static void descriptor(enum pass pass, u32 slot, u32 offset, const struct npu_attention *f, u32 *d)
{
    int mask = pass == LOAD_MASK, apply = pass == APPLY_MASK, reduce = pass == REDUCE;
    int store = pass == STORE, sub = pass == DIFFERENCE, add = pass == MERGE;
    int combine = pass == COMBINE, relu = pass == RELU;
    u32 rows = mask ? 1 : ROWS, heads = mask ? 1 : HEADS;
    u32 width = mask || apply ? KEYS / 2 : store || pass >= DIFFERENCE ? 1 : KEYS;
    u32 x = pass >= DIFFERENCE ? 1 : mask || apply ? KEYS / 2 : 127;
    u32 y = pass >= DIFFERENCE ? ROWS : mask || apply ? 1 : 320 / x;
    u32 shape = rows << 19 | width << 6;
    /* Vector registers use four bytes per lane. Splitting the mask
     * keeps the full row pitch for both halves of the score matrix. */
    u32 src = store ? 4 : pass >= DIFFERENCE ? 2 : KEYS * 2;
    u32 dst = reduce ? KEYS * 4 : store ? 2 : src;
    const struct transfer *t = transfers + pass;
    u32 size = pass <= REDUCE ? MATRIX : VECTOR;
    u32 read = t->source ? size : 0, write = t->destination ? size : 0;
    int shift = combine ? f->combined - f->content : apply ? f->mask - f->combined :
                reduce ? -f->mask : mask ? f->mask : sub ? f->diff : add ? f->maximum : 0;
    u32 scale = 127 + shift;
    u32 second = combine ? 127u + f->combined - f->relative :
                 sub ? scale : add ? scale - f->diff : 0;
    const u32 no_ring = (1u << 26) - 1;
    d[0] = 0x80100046;
    d[1] = shape | (mask || sub || add ? 5 : store ? 3 | 16 : 0);
    d[2] = scale << 27;
    d[3] = shape | (mask || sub || add || store ? 4 : 0);
    d[4] = y << 25 | x << 18 | 1 << 14 | heads;
    if (mask) d[7] = offset * 2;
    d[8] = dst * rows << 16 | 0x1000 | (mask || sub);
    if (mask || sub) {
        d[13] = mask ? COMBINED + MATRIX : BASE + VECTOR;
        d[14] = d[13] + (mask ? KEYS * 2 : VECTOR);
    }
    d[15] = (scale >> 5 & 3) << 28;
    if (!mask && !sub && !add) d[15] |= 1u << 19;
    if (combine || apply || reduce || relu) d[15] |= 1u << 20;
    if (combine || apply || sub || add || relu) d[15] |= 1u << 21;
    d[16] = src * (store ? 1 : rows) << 16 | src;
    d[17] = dst;
    d[18] = 1u << 28 | write / 64;
    d[19] = (write ? 0 : no_ring | 1u << 27) | (read ? 0 : 1u << 26) | (store ? 1u << 31 : 0);
    d[20] = t->mode << 26 | read / 64;
    d[21] = read ? 0 : no_ring;
    d[22] = 1u << 17;
    d[23] = second << 25 | (relu ? 2 : 0);
    d[27] = 0x15000 | (combine || relu ? 0 : slot << 4) | (mask ? 8 : reduce ? 9 : 0) |
            (scale >> 7) << 30 | (second >> 7) << 31 | (sub ? 1u << 29 : 0);
    d[28] = (combine || relu ? 1u : sub || add ? 3u : 5u) << 26;
    int fixed = combine || apply || reduce;
    d[29] = fixed ? bits((float)INT16_MAX / (1u << -shift)) : 0x7f800000;
    d[30] = fixed ? bits((float)INT16_MIN / (1u << -shift)) : 0xff800000;
    d[31] = 1u << 15 | (combine || store ? 12u : reduce || relu ? 14u : sub || add ? 8u : 0) << 11;
    d[35] = no_ring | 1u << 26;
    if (combine || sub || add) {
        u32 stride = combine ? STRIDE * 2 : 2;
        d[32] = stride * ROWS << 16 | stride;
        d[33] = stride * ROWS * HEADS / 32;
        d[35] = (sub ? 5u : 17u) << 26;
    }
    if (combine) d[40] = bits(-0.0f);
}

int attn_reduce_lower(struct attn_sections *s, const struct npu_attention *f)
{
    if (!s || !s->d || !s->operations || !s->patches || !s->ranges ||
        !s->states || !s->coeff || !valid(f)) return 0;
    activation_table(NPU_RELU, 0, 0, s->coeff);
    /* Three slices and two four-head products precede the score sum.
     * Each product shares its first three completion packets. */
    u32 start = 40 + 3 * 32 + 2 * (3 * 24 + 32);
    u32 patch = 1 + 4 + 4 + 5 + 2 * HEADS * 6, slot = 0;
    const enum pass schedule[] = { COMBINE, LOAD_MASK, APPLY_MASK, LOAD_MASK, APPLY_MASK,
                                   REDUCE, STORE, DIFFERENCE, RELU, MERGE };
    const u32 last = UINT32_MAX;
    for (u32 i = 0; i < sizeof schedule / sizeof *schedule; ++i) {
        enum pass pass = schedule[i];
        u32 index = 11 + i;
        u32 offset = i == 3 || i == 4 ? KEYS : 0;
        descriptor(pass, slot, offset, f, s->d + index * 48);
        u32 *p = s->states + start / 4;
        u32 count = program(pass, slot, p);
        slot += count;
        u32 prefix = count ? 8 + count * 16 : 0;
        const struct transfer *t = transfers + pass;
        const u32 run[] = {0x08010e4c,t->second ? 0x04b3f040 : 0x04b3e040,
                           0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
        memcpy(p + prefix / 4, run, sizeof run);
        s->ranges[2 * (index + 1)] = start;
        s->ranges[2 * (index + 1) + 1] = prefix + sizeof run;
        start += prefix + sizeof run;

        u32 begin = patch;
        u32 *a = s->patches + patch++ * 7;
        a[1] = prefix + 20;
        a[5] = 1;
        u32 size = pass <= REDUCE ? MATRIX : VECTOR;
        if (t->second) {
            u32 end = t->second + (pass == COMBINE ? SHIFTED : VECTOR);
            const u32 pair[][7] = {{1,136,8,last,t->second},{1,140,8,last,end,1}};
            memcpy(s->patches + patch * 7, pair, sizeof pair);
            patch += 2;
        }
        if (t->source) {
            const u32 input[][7] = {{1,24,8,last,t->source + offset},{1,84,8,last,t->source + size,1}};
            memcpy(s->patches + patch * 7, input, sizeof input);
            patch += 2;
        } else if (pass != STORE) {
            const u32 input[7] = {1,24,1,pass == LOAD_MASK ? 3 : 6,offset};
            memcpy(s->patches + patch++ * 7, input, sizeof input);
        }
        if (t->destination) {
            const u32 output[][7] = {{1,28,8,last,t->destination + offset},
                                     {1,76,8,last,t->destination + size,1},{1,20,5,0,0,1}};
            u32 n = pass == RELU ? 3 : 2;
            memcpy(s->patches + patch * 7, output, sizeof *output * n);
            patch += n;
        } else if (pass == MERGE) {
            const u32 output[7] = {1,28,2};
            memcpy(s->patches + patch++ * 7, output, sizeof output);
        }
        u32 kind = pass == COMBINE ? 2 : pass == RELU ? 7 : 6;
        const u32 op[] = {kind,index,t->layer,index + 1,begin,patch - begin,0,5 + pass};
        memcpy(s->operations + (index + 1) * 8, op, sizeof op);
    }
    return 1;
}

static int half(const void *data, u32 i, float *value)
{
    uint16_t h;
    memcpy(&h, (const unsigned char *)data + 2 * i, sizeof h);
    if ((h & 0x7c00) == 0x7c00) return 0;
    *value = sp_half(h);
    return 1;
}

int attn_reduce_evaluate(const struct npu_attention *f, const int16_t *content,
                         const int16_t *relative, const void *mask, const void *previous,
                         int16_t *masked, void *maximum)
{
    if (!valid(f) || !content || !relative || !mask || !previous || !masked || !maximum) return 0;
    float bias[KEYS];
    for (u32 j = 0; j < KEYS; ++j) {
        if (!half(mask, j, bias + j)) return 0;
        bias[j] *= 1u << f->mask;
    }
    float a = 1.0f / (1u << (f->content - f->combined));
    float b = 1.0f / (1u << (f->relative - f->combined));
    float scale = 1.0f / (1u << (f->combined - f->mask));
    for (u32 i = 0; i < HEADS * ROWS; ++i) {
        float prior;
        if (!half(previous, i, &prior)) return 0;
        int16_t peak = INT16_MIN;
        for (u32 j = 0; j < KEYS; ++j) {
            u32 k = i * KEYS + j;
            int16_t sum = npu_output_code(a * content[k] + b * relative[i * STRIDE + j]);
            masked[k] = npu_output_code(sum * scale + bias[j]);
            if (masked[k] > peak) peak = masked[k];
        }
        /* The row maximum passes through binary16 before both the
         * subtraction and the final addition. Round to nearest even. */
        u32 word = bits((float)peak / (1u << f->mask));
        word = (word + 4095 + ((word >> 13) & 1)) & ~8191u;
        if ((word & 0x7fffffff) < bits(0x1p-14f)) word = 0;
        float current;
        memcpy(&current, &word, sizeof current);
        int16_t diff = npu_output_code((prior - current) * (1u << f->diff));
        float delta = diff > 0 ? (float)diff / (1u << f->diff) : 0;
        int16_t result = npu_output_code((current + delta) * (1u << f->maximum));
        memcpy((unsigned char *)maximum + 2 * i, &result, sizeof result);
    }
    return 1;
}
