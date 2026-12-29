#include "attn.h"
#include "activation.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;
enum {
    HEADS = 4, ROWS = 64, COLS = 128, VALUES = HEADS * ROWS,
    VECTOR = 2 * VALUES, MATRIX = VECTOR * COLS,
    LOW = 96 * 1024, END = 358912, SCORES = END - MATRIX,
    CONTEXT = END - VECTOR * 45, PRIOR = CONTEXT - VECTOR,
    STRIDE = (ACT_WORDS + 15) & ~15 /* Align each lookup table to 64 bytes. */
};

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

static int valid(const struct npu_attention *f)
{
    /* Both signed differences shift their fixed-point operands right.
     * The half operands scale up to the destination units. */
    return f && f->delta >= 0 && f->maximum >= f->delta && f->maximum <= 15 &&
           f->mask >= f->delta && f->mask <= 15 &&
           f->prior_delta >= 1 && f->prior_delta <= f->maximum &&
           f->weight >= 1 && f->weight <= 15 && f->gain >= 1 && f->gain <= 15;
}

/* The signed ELU grid indexes raw codes with five exponent and four
 * fraction bits. Round exp to binary32 before subtracting one. The next
 * SP pass adds one back after storing the interpolant in binary16. */
static void elu(u32 *table, int fraction)
{
    for (u32 i = 0; i < 512; ++i) {
        double x = (double)(1u << ((i ^ 256) >> 4)) * (16 + i % 16) /
                   (0x1p19 * (1u << fraction));
        table[i] = activation_pack((float)x);
        table[i + 512] = 1u << 20 | activation_pack((float)activation_decay(x) - 1);
    }
    table[1024] = bits(0x1p-21f);
    table[1025] = table[1026] = 0;
}

/* Each SP pass starts with three control pairs. Load a negated maximum
 * into V11, add V11 to each scaled score or add the constant offset to
 * the half-precision ELU result. */
enum action { MAXIMUM, DIFFERENCE, OFFSET };

static void program(u32 *p, u32 slot, enum action action)
{
    enum { IO, PRODUCT, SUM, SCALE, BIAS, V11 = 11, ADD = 1, CLAMP = 2, DELAY = 3 };
    p[0] = 0x08010e5b;
    p[1] = slot;
    sp_pair(p + 2, 1u << 16, 0);
    sp_pair(p + 6, action == MAXIMUM ? 0 : DELAY | DELAY << 8, 0);
    u32 routing = action == MAXIMUM ? 0x12 : action == DIFFERENCE ? 0x40 : 0;
    sp_pair(p + 10, 1u << 10 | routing, 0);
    u32 mul = sp_unit(CLAMP, action == MAXIMUM ? V11 : PRODUCT, SCALE, IO);
    u32 add = action == MAXIMUM ? 0 : sp_unit(ADD, IO, action == DIFFERENCE ? SUM : BIAS, PRODUCT);
    sp_pair(p + 14, mul << 16 | add, action == DIFFERENCE ? sp_unit(1, SUM, V11, IO) : 0);
}

/* Start with one packed plane. SRAM passes use the complete four-head
 * rings, even when the vector broadcast restricts a pass to one head. */
static void plane(u32 *d, u32 cols, u32 ring)
{
    sp_descriptor(SP_MUL, ROWS, cols, d, NULL);
    d[8] &= ~1u;
    d[13] = d[14] = d[19] = d[21] = 0;
    d[18] |= ring / 64;
    d[20] = 7u << 27 | ring / 64;
    d[32] = d[33] = 0;
    d[35] = 0x07ffffff;
}

/* One plane per query. Only the SRAM operand may repeat a row at zero
 * stride. Both signed subtraction and multiplication use this layout. */
void attn_broadcast(u32 *d, unsigned cols, unsigned shift)
{
    sp_scaled_descriptor(SP_MUL, cols, 1, (struct sp_fractions){shift, 0, 0}, d, NULL);
    /* Height has seven bits. Split the 128-code score into two equal
     * tiles, and keep a shorter context row together. */
    u32 tile = cols <= 127 ? cols : (cols + 1) / 2;
    d[4] = tile << 25 | 1u << 18 | 1u << 14 | VALUES;
    d[32] = 2u << 16;
    d[33] = VECTOR / 32;
    d[35] = 17u << 26;
}

static int subtract_resident(struct attn_sections *s, const struct npu_attention *f)
{
    /* Export the already rounded maximum once. The current scores and
     * previous maximum both read the same signed codes from SRAM. */
    u32 first, last = UINT32_MAX;
    if (!npu_transpose_store_tile(s->d, VALUES, 1, ATTN_MAXIMUM, 0, &first)) return 0;
    const u32 store[][7] = {{0,20,0,0,0,1},{1,24,8,last,ATTN_MAXIMUM},
                            {1,84,8,last,ATTN_MAXIMUM+VECTOR,1},{1,28,2}};
    attn_emit(s, 11, 0, 8, store, 4, 0, 0);

    u32 *d = s->d;
    attn_broadcast(d, COLS, f->mask - f->delta);
    d[8] &= ~1u;
    d[13] = d[14] = 0;
    d[18] |= MATRIX / 64;
    d[19] = d[21] = 0;
    d[20] = 1u << 27 | MATRIX / 64;
    d[23] = (127u + f->delta - f->maximum) << 25;
    d[27] |= 1u << 29; /* Negate the scaled second operand. */
    d[31] = 0xf000;
    d[40] = bits(-0.0f);
    const u32 sub[][7] = {{0,20,0,0,0,1},{1,136,8,last,ATTN_MAXIMUM},
                          {1,140,8,last,ATTN_MAXIMUM+VECTOR,1},
                          {1,24,8,last,SCORES},{1,84,8,last,END,1},
                          {1,28,8,last,LOW},{1,76,8,last,LOW+MATRIX,1}};
    attn_emit(s, 11, 1, 2, sub, 7, 0, 0);
    return 1;
}

static void subtract(struct attn_sections *s, const struct npu_attention *f, u32 h)
{
    u32 *d = s->d;
    sp_descriptor(SP_MUL, 1, ROWS, d, NULL);
    u32 shift = f->maximum - f->delta;
    d[2] = (31 - shift) << 27;
    /* The SP stores the broadcast vector in binary32. */
    d[7] = h * ROWS * 4;
    d[8] = ROWS * 4 << 16 | 0x1001;
    d[13] = SCORES - VECTOR;
    d[14] = SCORES;
    d[15] &= ~(1u << 21);
    d[17] = ROWS * 4;
    d[20] = 15u << 26;
    d[27] = 1u << 28 | 0x15000 | s->slot << 4 | 8;
    d[29] = bits(32768.f / (1u << shift));
    d[30] = bits(-32767.f / (1u << shift));
    d[31] = (h ? 14u : 15u) << 12;
    d[32] = d[33] = 0;
    d[35] = 0x07ffffff;
    const u32 load[][7] = {{0,92,0,0,0,1},{1,24,2,0,h * ROWS * 2}};
    program(s->states + s->offset/4, s->slot, MAXIMUM);
    attn_emit(s, 11, 0, 6, load, 2, 4, 0);

    d = s->d;
    plane(d, COLS, MATRIX);
    shift = f->mask - f->delta;
    d[2] = (31 - shift) << 27;
    /* Broadcast to all rows at once within the 320-element tile. */
    d[4] = (u32)ROWS << 25 | (320u / ROWS) << 18 | 1u << 14 | 1;
    d[27] |= s->slot << 4;
    d[28] = 5u << 26;
    d[29] = bits(32767.f / (1u << shift));
    d[30] = bits(-32768.f / (1u << shift));
    u32 pos = h * (MATRIX / HEADS), last = UINT32_MAX;
    const u32 sub[][7] = {{0,92,0,0,0,1},{1,24,8,last,SCORES + pos},{1,84,8,last,END,1},
                          {1,28,8,last,LOW + pos},{1,76,8,last,LOW + MATRIX,1}};
    program(s->states + s->offset/4, s->slot, DIFFERENCE);
    attn_emit(s, 11, 1, 6, sub, 5, 4, 0);
}

static void exponential(struct attn_sections *s, int prior, int input, int output)
{
    u32 cols = prior ? 1 : COLS, ring = VECTOR * cols;
    u32 high = prior ? PRIOR : SCORES, kernel = 1 + prior, last = UINT32_MAX;
    u32 layer = prior ? 16 : 12;
    u32 *d = s->d;
    elu(s->coeff + kernel * STRIDE, input);
    plane(d, cols, ring);
    d[1] |= 16; /* Half output. */
    d[2] = 31u << 27;
    d[4] += HEADS - 1;
    d[15] &= ~(1u << 21);
    d[20] &= ~(1u << 29);
    d[23] = 2;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = (prior ? 30u : 31u) << 11;
    const u32 lut[][7] = {{0,20,0,0,0,1},{1,24,8,last,LOW},{1,84,8,last,LOW+ring,1},
                          {1,28,8,last,high},{1,76,8,last,high+ring,1},{1,20,5,kernel,0,1}};
    attn_emit(s, layer, 0, 7, lut, 6, 0, 0);

    memcpy(s->d, d, 192);
    d = s->d;
    d[1] = d[3] | 5;
    d[3] |= 4;
    d[2] = (u32)(output - 1) << 27;
    d[15] = 1u << 21;
    d[20] |= 1u << 29;
    d[23] = (u32)(output - 1) << 25;
    d[27] |= 3u << 30 | s->slot << 4;
    d[31] = 30u << 11;
    const u32 add[][7] = {{0,92,0,0,0,1},{1,24,8,last,high},{1,84,8,last,high+ring,1},
                          {1,28,8,last,LOW},{1,76,8,last,LOW+ring,1}};
    program(s->states + s->offset/4, s->slot, OFFSET);
    attn_emit(s, layer+1, 0, 6, add, 5, 4, 0);
}

int attn_rescale_lower(struct attn_sections *s, const struct npu_attention *f)
{
    if (!valid(f)) return 0;
    if (s->direct) {
        if (!subtract_resident(s, f)) return 0;
    } else {
        for (u32 h = 0; h < HEADS; ++h) subtract(s, f, h);
    }
    exponential(s, 0, f->delta, f->weight);
    if (!attn_weighted_lower(s, f)) return 0;

    /* The previous maximum is binary16. The current one is signed. */
    u32 *d = s->d, *p = s->states + s->offset/4;
    sp_descriptor(SP_SUB, ROWS, 1, d, p);
    p[1] = s->slot;
    d[2] = (u32)(f->prior_delta - 1) << 27;
    d[4] += HEADS - 1;
    d[13] = LOW + VECTOR;
    d[14] = LOW + 2 * VECTOR;
    d[18] |= VECTOR / 64;
    d[19] = 1u << 26;
    d[23] = (u32)(127 + f->prior_delta - f->maximum) << 25;
    d[27] = 3u << 29 | 0x15000 | p[1] << 4;
    if (s->direct) {
        d[33] = VECTOR / 32;
        d[35] = 17u << 26;
        const u32 sub[][7] = {{0,124,0,0,0,1},{1,136,8,UINT32_MAX,ATTN_MAXIMUM},
                              {1,140,8,UINT32_MAX,ATTN_MAXIMUM+VECTOR,1},{1,24,1,6},
                              {1,28,8,UINT32_MAX,LOW},{1,76,8,UINT32_MAX,LOW+VECTOR,1}};
        attn_emit(s, 15, 0, 6, sub, 6, 6, 0);
    } else {
        d[35] = 17u << 26 | 0x03ffffff;
        const u32 sub[][7] = {{0,124,0,0,0,1},{1,136,2},{1,24,1,6},
                              {1,28,8,UINT32_MAX,LOW},{1,76,8,UINT32_MAX,LOW+VECTOR,1}};
        attn_emit(s, 15, 0, 6, sub, 5, 6, 0);
    }
    exponential(s, 1, f->prior_delta, f->gain);
    return 1;
}

static int16_t evaluate(const u32 *table, int16_t delta, int output)
{
    if (!delta) return npu_output_code(1u << output);
    u32 sign = delta < 0 ? 512 : 0;
    u32 x = bits(delta < 0 ? -delta : delta);
    u32 index = (x >> 19) & 511;
    float a = activation_unpack(table[sign + index]);
    float b = activation_unpack(table[sign + ((index + 1) & 511)]);
    float y = a + (b - a) * ((x & 0x7ffff) * 0x1p-19f);
    /* Round through the binary16 ring before applying the offset. */
    u32 mag = bits(y) & 0x7fffffff;
    mag = (mag + 4095 + ((mag >> 13) & 1)) & ~8191u;
    memcpy(&y, &mag, 4);
    if (y < 0x1p-14f) y = 0;
    return npu_output_code((1 + (sign ? -y : y)) * (1u << output));
}

int attn_rescale_evaluate(const struct npu_attention *f, const u32 *coeff,
                          const int16_t *masked, const void *maximum, const void *previous,
                          int16_t *weight, int16_t *gain)
{
    if (!valid(f) || !coeff || !masked || !maximum || !previous || !weight || !gain) return 0;
    for (u32 i = 0; i < VALUES; ++i) {
        int16_t max;
        uint16_t prev;
        memcpy(&max, (const uint8_t *)maximum + 2*i, 2);
        memcpy(&prev, (const uint8_t *)previous + 2*i, 2);
        if ((prev & 0x7c00) == 0x7c00) return 0;
        float prior = sp_half(prev) * (1u << f->prior_delta);
        float now = (float)max / (1u << (f->maximum - f->prior_delta));
        gain[i] = evaluate(coeff + 2*STRIDE, npu_output_code(prior - now), f->gain);
        float row = (float)max / (1u << (f->maximum - f->delta));
        for (u32 j = i * COLS; j < (i+1) * COLS; ++j) {
            float code = (float)masked[j] / (1u << (f->mask - f->delta));
            weight[j] = evaluate(coeff + STRIDE, npu_output_code(code - row), f->weight);
        }
    }
    return 1;
}
