#include "attn.h"
#include "division.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;
enum {
    HEADS = 4, ROWS = 64, WIDTH = 44, COUNT = HEADS * ROWS,
    VECTOR = 2 * ROWS, MATRIX = VECTOR * WIDTH, SUM = HEADS * VECTOR, VALUES = HEADS * MATRIX,
    /* The score stage reserves the three live score planes. Work down
     * from that same high address for the 45-column weighted values. */
    BASE = 96 * 1024, RECIP = BASE + VALUES, END = BASE + SUM * (128 + 190 + 191),
    WEIGHTED = END - VALUES - SUM, MASS = WEIGHTED - SUM, HISTORY = MASS - VALUES,
    SP_WORDS = 18
};

static int valid(const struct npu_attention *f)
{
    if (!f || (unsigned)f->gain > 15 || (unsigned)f->weighted > 15 ||
        (unsigned)f->context > 15 || (unsigned)f->previous_sum > 15 ||
        (unsigned)f->history > 15 || (unsigned)f->numerator > 15 ||
        (unsigned)f->sum > 15 || (unsigned)f->output > 15) return 0;
    return (!f->check_midpoint || f->sum <= 8) && f->history <= f->context + f->previous_sum &&
           f->history >= f->numerator && f->sum <= f->previous_sum;
}

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

/* The first multiplier accepts a right shift. The adder's second
 * exponent can scale either way, including a left shift on the sum. */
static void scale(u32 *d, unsigned shift)
{
    d[2] = (31 - shift) << 27;
    d[29] = bits((float)INT16_MAX / (1u << shift));
    d[30] = bits((float)INT16_MIN / (1u << shift));
}

/* The two additions view different columns of the same weighted
 * product. Its 45-code pitch includes the final sum column. */
static void combine(u32 *d, const struct npu_attention *f, int sum)
{
    u32 width = sum ? 1 : WIDTH, plane = VECTOR * width;
    int fraction = sum ? f->sum : f->numerator;
    u32 exponent = 127 + fraction - f->weighted;
    sp_descriptor(SP_MUL, ROWS, width, d, NULL);
    scale(d, (sum ? f->previous_sum : f->history) - fraction);
    d[4] = (320 / width < ROWS ? 320 / width : ROWS) << 25 |
           width << 18 | 1u << 14 | HEADS;
    d[8] &= ~1u;
    d[13] = d[14] = 0;
    d[19] &= ~(1u << 26);
    if (!sum) {
        d[18] |= VALUES / 64;
        d[19] = 0;
        d[31] |= 3u << 11;
    }
    d[20] = 1u << 27 | HEADS * plane / 64;
    d[21] = 0;
    d[23] = (exponent & 127) << 25;
    d[27] |= (exponent >> 7) << 31;
    d[32] = (MATRIX + VECTOR) << 16 | 2 * (WIDTH + 1);
    d[33] = (VALUES + SUM) / 32;
    d[35] = 17u << 26;
    d[40] = bits(-0.0f);
}

static void mass(u32 *d, const struct npu_attention *f)
{
    sp_descriptor(SP_MUL, ROWS, 1, d, NULL);
    scale(d, f->gain);
    d[4] = (d[4] & ~0x3fffu) | HEADS;
    d[13] = BASE + SUM;
    d[14] = BASE + 2 * SUM;
    d[18] |= SUM / 64;
    d[19] = 1u << 26;
    d[31] |= 8u << 11;
    d[33] = SUM / 32;
    d[35] = 17u << 26;
}

/* Load one scale per query into V11. A following matrix pass walks
 * five columns at a time, multiplying every column by that vector. */
static void broadcast(u32 *d, u32 *p, u32 slot, u32 head, int load, int final, u32 shift)
{
    enum { IO = 0, SCALE = 3, V11 = 11, MUL = 1, CLAMP = 2 };
    sp_descriptor(SP_MUL, load ? 1 : ROWS, load ? ROWS : WIDTH, d, NULL);
    scale(d, shift);
    d[8] &= ~1u;
    d[13] = d[14] = 0;
    d[19] &= ~(1u << 26);
    d[20] = 7u << 27;
    d[21] = 0;
    d[27] |= slot << 4;
    d[32] = d[33] = 0;
    d[35] = 1u << 26 | 0x03ffffff;
    if (load) {
        d[7] = head * 2 * VECTOR;
        d[8] = (2 * VECTOR) << 16 | 1u << 12;
        d[15] &= ~(1u << 21);
        d[17] = 2 * VECTOR;
        d[20] |= 1u << 26 | SUM / 64;
        d[27] |= 8;
        d[31] |= (!final && !head ? 14u : 12u) << 11;
    } else {
        d[4] = (u32)ROWS << 25 | (320 / ROWS) << 18 | 1u << 14 | 1;
        d[28] |= 1u << 28;
        if (final) d[20] |= VALUES / 64;
        else {
            /* Four head tiles share the external input window. */
            d[8] |= 1;
            d[13] = HISTORY - HEADS * 320 * 2;
            d[14] = HISTORY;
            d[18] |= VALUES / 64;
            d[19] = 1u << 26;
            d[21] = 0x03ffffff;
        }
    }
    p[0] = 0x08010e5b;
    p[1] = slot;
    sp_pair(p + 2, 1u << 16, 0);
    sp_pair(p + 6, 0, 0);
    sp_pair(p + 10, 1u << 10 | (load ? 1u << 4 | 2u : 1u << 6), 0);
    u32 instruction = load ? sp_unit(CLAMP, V11, SCALE, IO) : sp_unit(MUL, IO, V11, IO);
    sp_pair(p + 14, instruction << 16, 0);
}

/* Make each query a plane of WIDTH one-code rows. The factor advances
 * only between planes. Keep its entire vector resident in SRAM. */
static void product(struct attn_sections *s, const struct npu_attention *f, int final)
{
    const u32 layer = final ? 23 : 19, vec = final ? RECIP : MASS, last = UINT32_MAX;
    const u32 shift = final ? f->numerator + 15 - f->output :
                              f->previous_sum + f->context - f->history;
    if (s->direct) {
        u32 *d = s->d;
        sp_descriptor(SP_MUL, WIDTH, 1, d, NULL);
        d[4] = (d[4] & ~0x3fffu) | COUNT;
        d[32] = 2u << 16; /* A zero row stride is valid for an SRAM ring. */
        scale(d, shift);
        d[33] = SUM / 32;
        d[35] = 17u << 26;
        d[31] = final ? 0xe000 : 0xf000;
        if (final) {
            d[8] &= ~1u;
            d[13] = d[14] = 0;
            d[20] |= VALUES / 64;
            d[21] = 0;
        } else {
            d[13] = HISTORY - VALUES;
            d[14] = HISTORY;
            d[18] |= VALUES / 64;
            d[19] = 0;
        }
        const u32 restore[][7] = {
            {0,20,0,0,0,1},{1,136,8,last,MASS},{1,140,8,last,WEIGHTED,1},
            {1,24,1,5},{1,28,8,last,HISTORY},{1,76,8,last,MASS,1}
        };
        const u32 normalize[][7] = {
            {0,20,0,0,0,1},{1,136,8,last,RECIP},{1,140,8,last,RECIP + SUM,1},
            {1,24,8,last,BASE},{1,84,8,last,RECIP,1},{1,28,2,2}
        };
        attn_emit(s, layer, 0, 2, final ? normalize : restore, 6, 0, 0);
        return;
    }

    /* Reproduce the two-step vector-register broadcast for old packs. */
    for (u32 head = 0; head < HEADS; ++head) {
        u32 matrix = head * MATRIX;
        const u32 load[][7] = {
            {0,20 + 4 * SP_WORDS,0,0,0,1},
            {1,24,8,last,vec + head * VECTOR},{1,84,8,last,vec + SUM,1}
        };
        broadcast(s->d, s->states + s->offset/4, s->slot, head, 1, final, shift);
        attn_emit(s, layer, 0, 6, load, 3, 4, 0);
        const u32 restore[][7] = {
            {0,20 + 4 * SP_WORDS,0,0,0,1},{1,24,1,5,matrix},
            {1,28,8,last,HISTORY + matrix},{1,76,8,last,MASS,1}
        };
        const u32 normalize[][7] = {
            {0,20 + 4 * SP_WORDS,0,0,0,1},{1,24,8,last,BASE + matrix},
            {1,84,8,last,RECIP,1},{1,28,2,2,matrix}
        };
        broadcast(s->d, s->states + s->offset/4, s->slot, head, 0, final,
                  final ? f->numerator : f->context);
        attn_emit(s, layer, 1, 6, final ? normalize : restore, 4, 4, 0);
    }
}

int attn_finish_lower(struct attn_sections *s, const struct npu_attention *f)
{
    if (!valid(f)) return 0;
    const u32 last = UINT32_MAX;
    mass(s->d, f);
    const u32 data[][7] = {
        {0,20,0,0,0,1},{1,136,8,last,BASE},{1,140,8,last,BASE + SUM,1},
        {1,24,1,7},{1,28,8,last,MASS},{1,76,8,last,WEIGHTED,1}
    };
    attn_emit(s, 18, 0, 2, data, 6, 0, 0);
    product(s, f, 0);
    for (u32 sum = 0; sum <= 1; ++sum) {
        combine(s->d, f, sum);
        const u32 add[][7] = {
            {0,20,0,0,0,1},{1,136,8,last,WEIGHTED + sum * 2 * WIDTH},{1,140,8,last,END,1},
            {1,24,8,last,sum ? MASS : HISTORY},{1,84,8,last,sum ? WEIGHTED : MASS,1},
            {1,28,sum ? 2 : 8,sum ? 1 : last,sum ? 0 : BASE},{1,76,8,last,RECIP,1}
        };
        attn_emit(s, 20+sum, 0, 2, add, 7-sum, 0, !sum);
    }
    const u32 reciprocal[][7] = {
        {0,SHADER_DIVISION_PATCH_PROGRAM,0,last},{0,28,5,3},{0,76,2,1},
        {0,124,8,last,RECIP},{0,172,6}
    };
    if (!shader_division(COUNT, 1, f->sum, f->check_midpoint,
                         s->shader, s->states + s->offset/4)) return 0;
    attn_emit(s, 22, 0, 1, reciprocal, 5, 0, 0);
    product(s, f, 1);
    return 1;
}

static float unit(int fraction)
{
    return fraction >= 0 ? 1.0f / (1u << fraction) : (float)(1u << -fraction);
}

int attn_finish_run(const struct npu_attention *f, const int16_t weighted[COUNT * (WIDTH + 1)],
                    const int16_t gain[COUNT], const void *context, const void *previous_sum,
                    void *sum, void *output)
{
    if (!valid(f) || !weighted || !gain || !context || !previous_sum || !sum || !output) return 0;
    int16_t mass[COUNT], reciprocal[COUNT];
    const unsigned char *prev = previous_sum, *src = context;
    unsigned char *total = sum, *dst = output;
    for (u32 r = 0; r < COUNT; ++r) {
        int16_t prior;
        memcpy(&prior, prev + 2 * r, 2);
        mass[r] = npu_output_code((float)prior * gain[r] * unit(f->gain));
        int16_t denom = npu_output_code(mass[r] * unit(f->previous_sum - f->sum) +
                            weighted[r * (WIDTH + 1) + WIDTH] * unit(f->weighted - f->sum));
        memcpy(total + 2 * r, &denom, 2);
    }
    if (f->check_midpoint) {
        for (u32 r = 0; r < COUNT; ++r) {
            int16_t d;
            memcpy(&d, total + 2 * r, 2);
            int n = 1 << (15 + f->sum);
            int q = d > 0 ? (n + d / 2) / d : INT16_MAX;
            reciprocal[r] = q > INT16_MAX ? INT16_MAX : (int16_t)q;
        }
    } else if (!shader_division_run(COUNT, f->sum, sum, reciprocal)) return 0;
    /* Each multiply stores an INT16 result before the following add.
     * Keep both quantization boundaries even when the scales cancel. */
    for (u32 r = 0; r < COUNT; ++r) {
        float factor = mass[r] * unit(f->previous_sum + f->context - f->history);
        float normalize = reciprocal[r] * unit(f->numerator + 15 - f->output);
        for (u32 c = 0; c < WIDTH; ++c) {
            u32 offset = 2 * (r * WIDTH + c);
            int16_t old;
            memcpy(&old, src + offset, 2);
            int16_t history = npu_output_code(factor * old);
            int16_t numerator = npu_output_code(history * unit(f->history - f->numerator) +
                                weighted[r * (WIDTH + 1) + c] * unit(f->weighted - f->numerator));
            int16_t result = npu_output_code(numerator * normalize);
            memcpy(dst + offset, &result, 2);
        }
    }
    return 1;
}
