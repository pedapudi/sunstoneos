#include "softmax.h"
#include "activation.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;
enum { MAXIMUM, BROADCAST, EXP_SUM, RECIPROCAL, NORMALIZE };
enum { TABLE_STRIDE = SOFTMAX_TABLE_BYTES / 4 };

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

static float number(u32 word)
{
    float x;
    memcpy(&x, &word, sizeof x);
    return x;
}

/* LiteRT uses Q5.26 differences, Q0.31 exponentials and a Q12.19 sum.
 * The high multiply rounds halfway products toward positive infinity. */
static int32_t high_q31(int32_t a, int32_t b)
{
    return ((int64_t)a*b + (1 << 30)) >> 31;
}

void softmax_exp_table(float scale, u32 *table)
{
    /* A binary32 scale has at most 24 significant bits. Its Q31
     * significand is exact, as is multiplying by an eight-bit distance
     * in double. Only the high product rounding and input radius remain. */
    int shift = (bits(scale) >> 23) - 127 + 27;
    u32 radius = shift >= 31 ? 0 : (31u << 26) >> shift;
    double gain = (double)scale * (1 << 26);
    table[0] = INT32_MAX;
    for (u32 d = 1; d < 256; ++d) {
        if (d > radius) { table[d] = 0; continue; }
        double v = d*gain;
        int a = -(int)v - (v - (int)v > .5);
        /* Reduce to [-1/4,0), expand about -1/8, then restore the
         * omitted powers with exp(-2^k), k = -2 through 4. */
        int r = (a & 0xffffff) - (1 << 24);
        int x = r*32 + (1 << 28), x2 = high_q31(x,x);
        int x3 = high_q31(x2,x), x4 = high_q31(x2,x2);
        int tail = (high_q31(((x4+2)>>2) + x3, 715827883) + x2 + 1) >> 1;
        int e = 1895147668 + high_q31(1895147668, x + tail);
        static const int decay[] = {1672461947,1302514674,790015084,290630308,39332535,720401,242};
        for (int i = 0; i < 7; ++i) if ((r-a) & (1 << (24+i))) e = high_q31(e, decay[i]);
        table[d] = e;
    }
}

void softmax_q31_row(const u32 *table, u32 cols, int sign, int wide, const uint8_t *src, uint8_t *dst)
{
    u32 flip = sign*128, peak = 0, sum = 0;
    for (u32 i = 0; i < cols; ++i) if ((src[i]^flip) > peak) peak = src[i]^flip;
    for (u32 i = 0; i < cols; ++i) sum += (table[peak-(src[i]^flip)] + 2048) >> 12;

    /* Normalize the denominator to [1/2,1). Three Newton steps in
     * Q2.29 leave twice the reciprocal of the original mantissa. */
    int n = __builtin_clz(sum) - 1, den = sum << n;
    int x = 1515870810 + high_q31(den, -1010580540);
    for (int i = 0; i < 3; ++i) x += 4*high_q31(x, (1 << 29) - high_q31(den,x));
    int inv = x >= (1 << 30) ? INT32_MAX : 2*x;
    for (u32 i = 0; i < cols; ++i) {
        u32 product = high_q31(inv, table[peak-(src[i]^flip)]);
        if (wide) {
            u32 p = ((product >> (25-n)) + 1) >> 1;
            uint16_t code = (uint16_t)((p > 65535 ? 65535 : p) ^ 0x8000u);
            memcpy(dst + 2*i, &code, 2);
        } else {
            u32 p = n < 3 ? 0 : ((product >> (33-n)) + 1) >> 1;
            dst[i] = (p > 255 ? 255 : p) ^ flip;
        }
    }
}

/* The exponential grid uses a sign bit, four exponent bits and five
 * fraction bits. The positive reciprocal grid has ten bits to divide
 * between exponent and fraction. Both grids start at 2. */
static void tables(u32 *coeff, float gain, int fine)
{
    u32 *inverse = coeff + TABLE_STRIDE;
    memset(coeff, 0, SOFTMAX_COEFF_BYTES);
    for (u32 i = 0; i < 512; ++i) {
        float x = number(bits(0x1p-7f) + ((i ^ 256) << 18));
        double decay = activation_decay(x);
        coeff[i] = activation_pack(x >= 16 ? 65535 : (float)(1 / decay));
        coeff[i + 512] = activation_pack((float)decay);
    }
    u32 exponent = fine ? 4 : 6;
    float xmin = fine ? 0x1p-7f : 0x1p-31f;
    for (u32 i = 0; i < 1024; ++i) {
        float x = number(bits(xmin) + ((i ^ 512) << (13 + exponent)));
        /* Keep the binary32 exponent and round to 12 fraction bits. */
        inverse[i] = (bits(gain / x) + 1024) >> 11;
    }
    /* The top byte selects the grid. The other fields carry slopes
     * for extrapolation, each truncated to the high 24 bits of binary32. */
    coeff[1024] = (0x34u << 24) | (0x7f800000u >> 8);
    coeff[1026] = bits(1) >> 8;
    /* The magnitude of the endpoint derivative is gain / x^2. */
    float xmax = fine ? 508 : 0x1.fp32f;
    inverse[1024] = (exponent << 24) | (bits(-gain / (xmax * xmax)) >> 8);
    inverse[1025] = bits(gain / (xmin * xmin)) >> 8;
    inverse[1026] = bits(-0.25f * gain) >> 8;
}

/* One 64-bit instruction per cycle after three control pairs. The
 * descriptor and the program load must point at the same first slot. */
static const u32 cycles[SOFTMAX_STEPS] = {1, 1, 3, 2, 1};

static u32 slot(u32 step)
{
    u32 start = step / SOFTMAX_STEPS * SOFTMAX_SLOTS;
    step %= SOFTMAX_STEPS;
    for (u32 i = 0; i < step; ++i) start += 3 + cycles[i];
    return start & 255;
}

enum { IO, A, B, SCALE, C, D, E, F, G, H, J, V11, V12, PWL = 15 };
enum { ADD = 1, SUB = 2, MUL = 1, MUL_CLAMP = 2, MOVE = 1, SETUP = 1u << 16 };

u32 softmax_program(u32 *p, u32 step)
{
    if (!p) return 0;
    p[0] = 0x08010e5b;
    p[1] = slot(step);
    step %= SOFTMAX_STEPS;
    int vector = step == BROADCAST || step == RECIPROCAL;
    sp_pair(p + 2, cycles[step] << 16, vector ? 2u << 17 : 0);
    /* Pipeline latency, flush cycles and vector read/write delays. */
    sp_pair(p + 6, step == EXP_SUM ? 5 | 17 << 8 : step == RECIPROCAL ? 10 << 8 | 5 << 16 : 0,
            step == EXP_SUM ? 1 << 8 | 1 << 24 : 0);
    u32 *op = p + 14;
    /* The third control pair selects vector routing and reduction.
     * Both reductions reset for each row. Bit 29 selects maximum. */
    const u32 reduce = 0x15000000;
    switch (step) {
    case MAXIMUM:
        /* Reduce scaled inputs along X with the max engine. */
        sp_pair(p + 10, reduce | 1u << 29 | 0x410, 0);
        sp_pair(op, sp_unit(MUL_CLAMP, PWL, IO, SCALE) << 16, 0);
        break;
    case BROADCAST:
        sp_pair(p + 10, 0x28, 0);
        sp_pair(op, 0, sp_unit(MOVE, V12, V11, IO));
        break;
    case EXP_SUM:
        /* Subtract the broadcast maximum. The piecewise-linear unit
         * supplies the factors and the intercept for interpolation.
         * Send the result to both SRAM and the row sum engine. */
        sp_pair(p + 10, reduce | 5u << 16 | 0x90, 0);
        sp_pair(op, sp_unit(MUL, B, SCALE, IO) << 16 | sp_unit(SUB, G, V12, B), 0);
        sp_pair(op + 4, sp_unit(MUL, D, PWL, PWL) << 16 | sp_unit(SUB, C, PWL, PWL),
                SETUP | sp_unit(MOVE, E, A, G));
        sp_pair(op + 8, sp_unit(MUL, H, C, D) << 16 | sp_unit(ADD, IO, J, H),
                sp_unit(MOVE, J, E, IO));
        break;
    case RECIPROCAL:
        /* Interpolate the reciprocal of each sum into V11. */
        sp_pair(p + 10, 0x402, 5 << 16);
        sp_pair(op, sp_unit(MUL, E, B, D) << 16 | sp_unit(ADD, V11, E, C),
                SETUP | sp_unit(MOVE, SCALE, A, V11));
        sp_pair(op + 4, sp_unit(MUL, D, PWL, PWL) << 16 | sp_unit(SUB, B, PWL, PWL),
                sp_unit(MOVE, C, SCALE, IO));
        break;
    case NORMALIZE:
        sp_pair(p + 10, 0x440, 0);
        sp_pair(op, sp_unit(MUL, IO, V11, IO) << 16, 0);
        break;
    }
    return 8 + 16 * (3 + cycles[step]);
}

enum { BASE = 96 * 1024, SRAM = 512 * 1024, TILE = 127, MAX_COLS = 8191 };

u32 softmax_blocks(u32 rows, u32 cols, int affine)
{
    if (!rows || !cols || cols > MAX_COLS || rows > UINT32_MAX / 2 / cols) return 0;
    /* Only wide rows can exhaust SRAM before the 64-entry vector.
     * Their 127 by 2 input tile needs one 256-byte burst for bytes
     * or two for binary16. Each exponential occupies four bytes. */
    u32 cache = affine ? 256 : 512;
    u32 height = (SRAM - BASE - cache) / (4 * cols);
    if (height > 64) height = 64;
    u32 blocks = (rows + height - 1) / height;
    /* Descriptor section lengths are 32-bit byte counts. */
    return blocks <= UINT32_MAX / (SOFTMAX_STEPS * 192) ? blocks : 0;
}

static void softmax_descriptor(u32 d[48], u32 i, u32 rows, u32 cols, u32 height,
                               u32 x, u32 y, float scale, int zero, int sign, int codes,
                               u32 ring, u32 cache_base, u32 cache_end, u32 prog_slot, int first)
{
    memset(d, 0, 48 * sizeof *d);
    const u32 cell = scale ? 1 : 2, out = codes ? 1 : 2;
    /* Vector passes operate on one value per row but retain the
     * original tile dimensions to keep row boundaries aligned. */
    int scalar = i == BROADCAST || i == RECIPROCAL;
    u32 external = i == MAXIMUM || i == EXP_SUM;
    u32 width = scalar ? 1 : cols;
    u32 extent = height << 19 | width << 6;
    u32 input = width * (external ? cell : 4), output = width * (i == NORMALIZE ? out : 4);
    u32 src = input * (external ? rows : scalar ? 1 : height);
    u32 dst = output * (i == NORMALIZE ? rows : height);
    d[0] = 0x80100046;
    d[1] = extent | (external ? 5 : 3);
    /* Signed stores add a biased zero point, so both byte
     * probability formats use a zero offset in word 22. */
    if (i == NORMALIZE) d[1] |= codes ? sign << 5 : 16;
    d[2] = 0xf8000000;
    d[3] = extent | 4;
    d[4] = y << 25 | x << 18 | 0x4001;
    d[8] = dst << 16 | 0x1000 | external;
    if (external) {
        d[13] = cache_base;
        d[14] = cache_end;
    }
    d[15] = external ? 0x30000000 : 0x30080000;
    d[16] = src << 16 | input;
    d[17] = output;
    /* The exponential pass writes one block. Normalization
     * reads the same ring in the same tile order. */
    d[18] = 1u << 28 | (i == EXP_SUM ? ring / 64 : 0);
    d[19] = i == EXP_SUM ? 0 : 0x03ffffff | ((dst % 64 == 0) << 27);
    if (scalar || (external && src % 64 == 0)) d[19] |= 1u << 26;
    d[20] = scalar ? 0x30000000 : 0x38000000;
    if (!external) d[19] |= 1u << 31; /* Binary32 input. */
    if (i != NORMALIZE) d[20] |= 1u << 26; /* Binary32 output. */
    else d[20] |= ring / 64;
    d[21] = i == NORMALIZE ? 0 : 0x03ffffff;
    d[22] = 1u << 17;
    d[23] = i == EXP_SUM || i == RECIPROCAL ? 2 : 0;
    d[26] = (dst & 0xffff0000u) | (src >> 16);
    d[27] = 0x15000 | prog_slot << 4 | (scalar ? 8 : i == MAXIMUM ? 9 : 0);
    d[28] = 5u << 26;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = i == BROADCAST && first ? 0xf800 : scalar ? 0xe000 : 0x8000;
    d[35] = 0x07ffffff;
    if (scale && external) {
        /* Maximum and Exp both consume the same affine codes.
         * SP carries the high exponent bit in word 27. */
        u32 s = bits(scale), raw = (uint8_t)zero;
        d[1] = extent | sign << 3;
        d[3] = extent;
        d[2] = (s >> 23) << 27 | (s & 1) << 26;
        d[15] = (s & 0x30000000) | (s >> 1 & 63) << 22 | raw << 2;
        d[17] |= (s >> 7) << 24;
        d[22] |= (s >> 15 & 255) << 18 | raw;
        d[27] = (d[27] & ~1u) | (s & (1u << 30));
        if (i == MAXIMUM) {
            d[29] = bits((255 - 128*sign - zero) * scale);
            d[30] = bits(-(float)(128*sign + zero) * scale);
        }
    }
}

int softmax_lower(u32 rows, u32 cols, float scale, int zero, int sign, int codes,
                  u32 *descriptor, u32 *patch, u32 *coeff, u32 *sram)
{
    const u32 blocks = softmax_blocks(rows, cols, scale != 0);
    if (!descriptor || !coeff || !sram || !patch || !blocks) return 0;
    const u32 cell = scale ? 1 : 2, out = codes ? 1 : 2;
    const u32 x = cols < TILE ? cols : TILE;
    const u32 max_height = (rows + blocks - 1) / blocks;
    const u32 tile_rows = max_height < 320 / x ? max_height : 320 / x;
    const u32 cache = (cell * x * tile_rows + 255) & ~255u;
    /* Normalization consumes every exponential before the next
     * maximum pass starts. All blocks share one ring and cache. */
    const u32 ring = (max_height * cols * 4 + 255) & ~255u, end = BASE + ring;
    if (end + cache > SRAM) return 0;
    *sram = end + cache;
    /* Fold the probability code scale into the reciprocal grid. A power
     * of two shifts only the exponent, including during interpolation. */
    /* A row sum is at most cols * (1 + 2^-15). Below 508 columns
     * the four-bit exponent covers every sum, leaving 64 instead
     * of 16 knots per octave to reduce probability rounding errors. */
    tables(coeff, codes ? 256 : 1, codes && cols < 508);
    const u32 last = UINT32_MAX, setup[7] = {1,20,8,last};
    memcpy(patch, setup, sizeof setup);
    u32 row = 0;
    for (u32 block = 0; block < blocks; ++block) {
        u32 height = rows / blocks + (block < rows % blocks);
        u32 y = height < tile_rows ? height : tile_rows;
        u32 offset = cell * row * cols;
        const u32 patches[SOFTMAX_PATCHES][7] = {
            {0,92,0,0,0,1},{1,24,1,0,offset},{0,92,0,0,0,1},
            {0,124,0,0,0,1},{1,24,1,0,offset},{1,28,8,last,BASE},{1,76,8,last,end,1},
            {1,20,5,0,0,1},{0,108,0,0,0,1},{1,20,5,1,0,1},
            {0,92,0,0,0,1},{1,24,8,last,BASE},{1,84,8,last,end,1},{1,28,2,0,out * row * cols}
        };
        memcpy(patch + 7 * (1 + block * SOFTMAX_PATCHES), patches, sizeof patches);
        for (u32 i = 0; i < SOFTMAX_STEPS; ++i) {
            u32 step = block * SOFTMAX_STEPS + i;
            u32 base = i == EXP_SUM ? end : BASE;
            softmax_descriptor(descriptor + step * 48, i, rows, cols, height, x, y,
                               scale, zero, sign, codes, ring, base, base + cache,
                               slot(step), !row);
        }
        row += height;
    }
    return 1;
}

/* The SP setup unit drops the low byte of the argument before splitting
 * it into a table index and a linear interpolation fraction. */
static float exponential(const u32 *table, float distance)
{
    if (distance >= 16) return 0; /* exp(-16) is below the table's normal range. */
    u32 x = bits(distance) & ~255u;
    if (distance < 0x1p-7f) {
        /* Extrapolate from the first negative grid point with unit slope.
         * At zero this yields 1 + 2^-15 after rounding the table entry. */
        return activation_unpack(table[768]) + (0x1p-7f - number(x));
    }
    u32 i = (x >> 18) & 511;
    float a = activation_unpack(table[512 + i]);
    float b = activation_unpack(table[512 + ((i + 1) & 511)]);
    return a + (b - a) * ((x & 0x3ffff) * 0x1p-18f);
}

static float reciprocal(const u32 *table, float sum)
{
    u32 x = bits(sum) & ~255u;
    u32 shift = (table[1024] >> 24) == 4 ? 17 : 19;
    u32 i = (x >> shift) & 1023;
    float a = number(table[i] << 11);
    float b = number(table[(i + 1) & 1023] << 11);
    u32 step = 1u << shift;
    return a + (b - a) * ((float)(x & (step - 1)) / step);
}

static uint16_t read_half(const void *input, u32 i)
{
    uint16_t h;
    memcpy(&h, (const unsigned char *)input + 2 * i, sizeof h);
    return h;
}

static float logit(const void *input, u32 i, float scale, int zero, int sign)
{
    if (scale) {
        int code = ((const uint8_t *)input)[i];
        return ((sign ? (int8_t)code : code) - zero) * scale;
    }
    return sp_half(read_half(input, i));
}

static int evaluate(const u32 *coeff, u32 cols, const void *input, void *output,
                    float input_scale, int zero, int sign, int codes, u32 width)
{
    if (!coeff || !input || !output || !cols || cols > MAX_COLS) return 0;
    float maximum = input_scale ? -255 * input_scale : -65504;
    for (u32 i = 0; i < cols; ++i) {
        if (!input_scale && (read_half(input, i) & 0x7c00) == 0x7c00) return 0;
        float value = logit(input, i, input_scale, zero, sign);
        if (value > maximum) maximum = value;
    }
    /* Restart the reduction tree at tile boundaries. Recompute the
     * exponentials during normalization to keep scratch space constant. */
    float sum = 0;
    for (u32 tile = 0; tile < cols; tile += width) {
        u32 end = tile + width < cols ? tile + width : cols;
        for (u32 start = tile; start < end; start += 16) {
            float lanes[16] = {0};
            for (u32 i = 0; i < 16 && start + i < end; ++i)
                lanes[i] = exponential(coeff, maximum - logit(input, start + i, input_scale, zero, sign));
            sum += sp_sum16(lanes);
        }
    }
    float scale = reciprocal(coeff + TABLE_STRIDE, sum);
    for (u32 i = 0; i < cols; ++i) {
        float value = exponential(coeff, maximum - logit(input, i, input_scale, zero, sign)) * scale;
        if (codes) {
            int code = value >= 255 ? 255 : npu_output_code(value);
            ((uint8_t *)output)[i] = code - 128*sign;
            continue;
        }
        /* Round to nearest even, flushing binary16 subnormals. */
        u32 word = bits(value);
        u32 rounded = (word + 4095 + ((word >> 13) & 1)) >> 13;
        uint16_t h = rounded < (113u << 10) ? 0 : (uint16_t)(rounded - (112u << 10));
        memcpy((unsigned char *)output + 2 * i, &h, sizeof h);
    }
    return 1;
}

int softmax_evaluate(const u32 *coeff, u32 cols, const void *input, void *output,
                     float input_scale, int zero, int sign, int codes)
{
    return evaluate(coeff, cols, input, output, input_scale, zero, sign, codes, TILE);
}

#ifdef NBG_MODEL_OFFLINE
#include "nbg_model.h"

/* The SDK reads one row of logits from a circular SRAM buffer. Its
 * reciprocal pass multiplies by 256 explicitly. Require that exact
 * program, descriptor wiring and both tables before using the equivalent
 * folded table of the native implementation. The CLI already validated
 * command tails, relocation fields and device extents through assembly. */
int softmax_sdk(const struct nbg_model *m, u32 first, u32 src, u32 cols, float scale,
                u32 zero, u32 tile, u32 *coeff, const uint8_t *logits, uint8_t *output)
{
    if (!tile || tile > cols) return 0;
    if (output) return evaluate(coeff, cols, logits, output, scale, zero, 0, 1, tile);
    u32 d[SOFTMAX_STEPS][48], p[1+SOFTMAX_PATCHES][7], sram;
    if (!__builtin_isnormal(scale) || scale <= 0 || !__builtin_isfinite(scale * 255) ||
        !softmax_lower(1, cols, scale, zero, 0, 1, *d, *p, coeff, &sram)) return 0;
    u32 ring = (cols + 255) & ~255u, end = src + ring;
    /* The SDK can place the exponential ring on either side of the
     * live logits. Require both passes to use the same disjoint span. */
    struct nbg_operation exp;
    struct nbg_patch dst;
    u32 span = d[EXP_SUM][13] - BASE, limit = m->header.vip_sram_bytes;
    if (!nbg_model_operation(m, first + EXP_SUM, &exp) || exp.patch_count != 6 ||
        !nbg_model_patch(m, exp.first_patch + 3, &dst)) return 0;
    u32 base = dst.source_offset;
    if (((src | base) & 255) || src < BASE || base < BASE || src > limit || ring > limit - src ||
        base > limit || span > limit - base || (src < base + span && base < end)) return 0;
    p[6][4] = p[12][4] = base;
    p[7][4] = p[13][4] = base + span;
    tables(coeff, 1, 0);
    u32 banks = m->sections[NBG_COEFF_TABLE].bytes / 8;
    if (banks < 3) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        struct nbg_span table;
        if (!nbg_model_table(m, NBG_COEFF_TABLE, banks - 2 + i, &table) ||
            table.bytes != SOFTMAX_TABLE_WORDS * 4 ||
            memcmp(table.data, coeff + i * TABLE_STRIDE, table.bytes)) return 0;
    }
    /* Start the vector pipeline on the first operation of the tail. */
    d[MAXIMUM][27] |= 1;
    d[MAXIMUM][31] = 0xf800;
    d[BROADCAST][31] = 0xe000;
    d[RECIPROCAL][2] = 7u << 27;
    d[RECIPROCAL][15] = 1u << 19;
    d[RECIPROCAL][27] |= 1u << 30;
    d[NORMALIZE][27] += 1u << 4;
    /* The extra cycle shifts the reciprocal command pointer and
     * the next program slot. Table patches index the last two banks. */
    p[9][1] += 16;
    p[8][3] = banks - 2;
    p[10][3] = banks - 1;
    const u32 counts[] = {2,1,5,2,4};
    for (unsigned i = 0, j = 1; i < SOFTMAX_STEPS; ++i) {
        struct nbg_operation op;
        struct nbg_span state;
        u32 program[26], bytes = softmax_program(program, i);
        int logits = i == MAXIMUM || i == EXP_SUM;
        if (logits) {
            d[i][8] &= ~1u;
            d[i][13] = d[i][14] = d[i][21] = 0;
            d[i][20] |= ring / 64;
            p[j+1][2] = 8;
            p[j+1][3] = UINT32_MAX;
            p[j+1][4] = src;
        }
        if (i == RECIPROCAL) {
            sp_pair(program+2, 3u << 16, 2u << 17);
            sp_pair(program+6, 14u << 8 | 4u << 16, 0);
            sp_pair(program+14, sp_unit(MUL, D, PWL, PWL) << 16 | sp_unit(SUB, B, PWL, PWL),
                    SETUP | sp_unit(MOVE, G, A, V11));
            sp_pair(program+18, sp_unit(MUL, E, B, D) << 16 | sp_unit(ADD, F, E, C),
                    sp_unit(MOVE, C, G, IO));
            sp_pair(program+22, sp_unit(MUL, V11, SCALE, F) << 16, 0);
            bytes += 16;
        }
        if (i == NORMALIZE) program[1]++;
        d[i][4] = (1u << 25) | (tile << 18) | 0x4001;
        if (!nbg_model_operation(m, first+i, &op) || op.kind != 6 || op.index != first+i-1 ||
            op.patch_count != counts[i] + logits ||
            !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state) ||
            state.bytes != bytes + 32 || memcmp(state.data, program, bytes) ||
            memcmp(m->data + m->sections[NBG_NN].offset + op.index*192, d[i], 192)) return 0;
        const uint8_t *patch = m->data + m->sections[NBG_PATCH].offset + op.first_patch*28;
        for (unsigned k = 0; k < op.patch_count; ++k, patch += 28) {
            const u32 limit[7] = {1,84,8,UINT32_MAX,end,1};
            if (memcmp(patch, logits && k == 2 ? limit : p[j++], 28)) return 0;
        }
    }
    tables(coeff, 256, 0);
    return 1;
}

static int patch_is(const struct nbg_patch *p, u32 kind, u32 dest, u32 source,
                    int32_t index, u32 transformed)
{
    return p->kind == kind && p->destination == dest && p->source == source &&
           p->index == index && p->transformed == transformed && !p->name_word &&
           !p->high_destination && !p->high_mask && !p->destination_base;
}

static int decode_affine(const u32 d[48], int sign, float *scale, int *zero)
{
    u32 s = ((d[2] >> 26) & 1u) | (((d[15] >> 22) & 63u) << 1) |
            ((d[17] >> 24) << 7) | (((d[22] >> 18) & 255u) << 15) |
            ((d[2] >> 27) << 23) | (d[15] & 0x30000000u) | (d[27] & (1u << 30));
    u32 raw = d[22] & 255u;
    if (((d[15] >> 2) & 255u) != raw) return 0;
    float v = number(s);
    if (!__builtin_isnormal(v) || v <= 0 || !__builtin_isfinite(v * 255)) return 0;
    *scale = v;
    *zero = sign ? (int)(int8_t)raw : (int)raw;
    return 1;
}

static int valid_tables(const u32 *coeff, u32 cols, int codes)
{
    const u32 *inv = coeff + TABLE_STRIDE;
    if (coeff[1024] != ((0x34u << 24) | (0x7f800000u >> 8)) || coeff[1025] ||
        coeff[1026] != (bits(1) >> 8)) return 0;
    u32 exp_bits = inv[1024] >> 24;
    if (exp_bits != 4 && exp_bits != 6) return 0;
    int fine = exp_bits == 4;
    if (fine && cols >= 508) return 0;
    float gain = codes ? 256.f : 1.f;
    float xmin = fine ? 0x1p-7f : 0x1p-31f, xmax = fine ? 508.f : 0x1.fp32f;
    if (inv[1024] != ((exp_bits << 24) | (bits(-gain / (xmax * xmax)) >> 8)) ||
        inv[1025] != (bits(gain / (xmin * xmin)) >> 8) ||
        inv[1026] != (bits(-0.25f * gain) >> 8)) return 0;
    for (u32 i = 512; i < 1024; ++i)
        if ((coeff[i] >> 20) || activation_unpack(coeff[i]) > 1.f) return 0;
    if (fine && (double)cols * (activation_unpack(coeff[768]) + 0x1p-7f) >= 508.0) return 0;
    for (u32 i = 0; i < 1024; ++i)
        if ((inv[i] >> 21) || ((inv[i] << 11) & 0x7f800000u) == 0x7f800000u) return 0;
    return 1;
}

int softmax_binary(const struct nbg_model *m, const void *input, void *output, u32 steps)
{
    if (!m || !input || !output || !steps) return 0;
    const struct nbg_model_header *h = &m->header;
    struct nbg_operation op0;
    struct nbg_span nn;
    struct nbg_tensor x, y;
    if (h->input_count != 1 || h->output_count != 1 || h->pool_bytes || h->nn_bytes != 192 ||
        h->operation_count < 1 + SOFTMAX_STEPS || (h->operation_count - 1) % SOFTMAX_STEPS ||
        !nbg_model_operation(m, 0, &op0) || op0.kind != 0xffff ||
        !nbg_model_section(m, NBG_NN, &nn) ||
        !nbg_model_tensor(m, NBG_INPUT, 0, &x) || !nbg_model_tensor(m, NBG_OUTPUT, 0, &y)) return 0;
    if (x.format < 1 || x.format > 3) return 0;
    int affine = x.format != 1, sign = x.format == 3, codes = y.format != 1;
    if ((!affine && codes) || y.format != (codes ? x.format : 1u) ||
        x.quantization != (affine ? 2u : 0u) || y.quantization != (codes ? 2u : 0u) ||
        (codes && (y.scale_bits != bits(0x1p-8f) || y.zero_point != -128 * sign))) return 0;
    u32 cell = affine ? 1 : 2, out_cell = codes ? 1 : 2;
    if (!x.logical_bytes || x.logical_bytes % cell || y.logical_bytes % out_cell ||
        x.logical_bytes / cell != y.logical_bytes / out_cell) return 0;
    u32 total = x.logical_bytes / cell;
    if (total > UINT32_MAX / 2) return 0;

    static const u32 counts[SOFTMAX_STEPS] = {2, 1, 5, 2, 4};
    static const u32 execute[8] = {0x08010e4c, 0x0493e040, 0x08010e5a, 0x00451440,
                                   0x08010428, 0, 0x08010429, 0};
    u32 blocks = (h->operation_count - 1) / SOFTMAX_STEPS;
    u32 cols = 0, rows = 0, row = 0;
    u32 coeff[2 * TABLE_STRIDE];
    int32_t last_exp = -1, last_inv = -1;

    for (u32 block = 0; block < blocks; ++block) {
        u32 d[SOFTMAX_STEPS][48], prog_slot[SOFTMAX_STEPS];
        u32 in_off[2] = {0}, out_off = 0, ring_base[2] = {0}, ring_end[2] = {0};
        int32_t exp_idx = -1, inv_idx = -1;
        for (u32 i = 0; i < SOFTMAX_STEPS; ++i) {
            struct nbg_operation op;
            struct nbg_span state;
            if (!nbg_model_operation(m, 1 + block * SOFTMAX_STEPS + i, &op) ||
                op.kind != 6 || op.patch_count != counts[i] ||
                (uint64_t)op.index * 192 + 192 > nn.bytes ||
                !nbg_model_table(m, NBG_LOAD_STATES_TABLE, op.state, &state)) return 0;
            memcpy(d[i], nn.data + (size_t)op.index * 192, sizeof d[i]);
            u32 prog[26], bytes = softmax_program(prog, i);
            if (state.bytes != bytes + sizeof execute) return 0;
            memcpy(&prog_slot[i], state.data + 4, 4);
            if (prog_slot[i] > 255) return 0;
            prog[1] = prog_slot[i];
            if (memcmp(state.data, prog, bytes) ||
                memcmp(state.data + bytes, execute, sizeof execute)) return 0;
            struct nbg_patch p[5];
            for (u32 j = 0; j < counts[i]; ++j)
                if (!nbg_model_patch(m, op.first_patch + j, &p[j])) return 0;
            if (!patch_is(&p[0], 0, bytes + 20, 0, 0, 1) || p[0].source_offset) return 0;
            if (i == MAXIMUM) {
                if (!patch_is(&p[1], 1, 24, 1, 0, 0)) return 0;
                in_off[0] = p[1].source_offset;
            } else if (i == EXP_SUM) {
                if (!patch_is(&p[1], 1, 24, 1, 0, 0) ||
                    !patch_is(&p[2], 1, 28, 8, -1, 0) ||
                    !patch_is(&p[3], 1, 76, 8, -1, 1) ||
                    p[4].index < 0 || !patch_is(&p[4], 1, 20, 5, p[4].index, 1) ||
                    p[4].source_offset) return 0;
                in_off[1] = p[1].source_offset;
                ring_base[0] = p[2].source_offset;
                ring_end[0] = p[3].source_offset;
                exp_idx = p[4].index;
            } else if (i == RECIPROCAL) {
                if (p[1].index < 0 || !patch_is(&p[1], 1, 20, 5, p[1].index, 1) ||
                    p[1].source_offset) return 0;
                inv_idx = p[1].index;
            } else if (i == NORMALIZE) {
                if (!patch_is(&p[1], 1, 24, 8, -1, 0) ||
                    !patch_is(&p[2], 1, 84, 8, -1, 1) ||
                    !patch_is(&p[3], 1, 28, 2, 0, 0)) return 0;
                ring_base[1] = p[1].source_offset;
                ring_end[1] = p[2].source_offset;
                out_off = p[3].source_offset;
            }
        }
        u32 block_cols = (d[MAXIMUM][1] >> 6) & MAX_COLS;
        u32 height = d[MAXIMUM][1] >> 19;
        u32 tile_x = (d[MAXIMUM][4] >> 18) & 127, tile_y = d[MAXIMUM][4] >> 25;
        if (!block_cols || !height || height > 64 || !tile_x || tile_x > TILE ||
            tile_x > block_cols || !tile_y || tile_y > height || tile_x * tile_y > 320) return 0;
        if (!block) {
            if (total % block_cols) return 0;
            cols = block_cols;
            rows = total / cols;
        } else if (block_cols != cols) return 0;
        if (height > rows - row) return 0;
        if (in_off[0] != in_off[1] || in_off[0] != (uint64_t)cell * row * cols ||
            out_off != (uint64_t)out_cell * row * cols) return 0;
        if (ring_base[0] != ring_base[1] || ring_end[0] != ring_end[1] ||
            ring_base[0] >= ring_end[0] || ring_end[0] > h->vip_sram_bytes ||
            ring_end[0] > SRAM || (ring_base[0] & 255) || (ring_end[0] & 255)) return 0;
        u32 ring = ring_end[0] - ring_base[0];
        if (ring < (uint64_t)height * cols * 4) return 0;
        u32 min_cache = (cell * tile_x * tile_y + 255) & ~255u;
        for (u32 i = 0; i < 2; ++i) {
            u32 s = i ? EXP_SUM : MAXIMUM;
            u32 cbase = d[s][13], cend = d[s][14];
            if (cbase >= cend || cend > h->vip_sram_bytes || cend > SRAM ||
                (cbase & 255) || (cend & 255) || cend - cbase < min_cache) return 0;
            if (s == EXP_SUM && cbase < ring_end[0] && cend > ring_base[0]) return 0;
        }
        float scale = 0;
        int zero = 0;
        if (affine) {
            float scale2;
            int zero2;
            if (!decode_affine(d[MAXIMUM], sign, &scale, &zero) ||
                !decode_affine(d[EXP_SUM], sign, &scale2, &zero2) ||
                bits(scale) != bits(scale2) || zero != zero2) return 0;
        }
        for (u32 i = 0; i < SOFTMAX_STEPS; ++i) {
            u32 width = (i == BROADCAST || i == RECIPROCAL) ? 1 : cols;
            if ((uint64_t)height * width * cycles[i] > steps) return 0;
            u32 expect[48];
            softmax_descriptor(expect, i, rows, cols, height, tile_x, tile_y, scale, zero, sign,
                               codes, ring, d[i][13], d[i][14], prog_slot[i], !block);
            if (memcmp(d[i], expect, sizeof expect)) return 0;
        }
        if (exp_idx != last_exp || inv_idx != last_inv) {
            struct nbg_span exp_span, inv_span;
            if (!nbg_model_table(m, NBG_COEFF_TABLE, (u32)exp_idx, &exp_span) ||
                !nbg_model_table(m, NBG_COEFF_TABLE, (u32)inv_idx, &inv_span) ||
                exp_span.bytes != SOFTMAX_TABLE_WORDS * 4 ||
                inv_span.bytes != SOFTMAX_TABLE_WORDS * 4) return 0;
            memset(coeff, 0, sizeof coeff);
            memcpy(coeff, exp_span.data, exp_span.bytes);
            memcpy(coeff + TABLE_STRIDE, inv_span.data, inv_span.bytes);
            if (!valid_tables(coeff, cols, codes)) return 0;
            last_exp = exp_idx;
            last_inv = inv_idx;
        }
        for (u32 r = 0; r < height; ++r) {
            if (!evaluate(coeff, cols,
                          (const uint8_t *)input + in_off[0] + (size_t)r * cols * cell,
                          (uint8_t *)output + out_off + (size_t)r * cols * out_cell,
                          scale, zero, sign, codes, tile_x)) return 0;
        }
        row += height;
    }
    return row == rows;
}
#endif
