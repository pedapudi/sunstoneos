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

/* The exponential grid uses a sign bit, four exponent bits and five
 * fraction bits. The reciprocal grid needs only positive arguments and
 * uses six exponent bits and four fraction bits. Both start at 2. */
static void tables(u32 *coeff)
{
    u32 *inverse = coeff + TABLE_STRIDE;
    memset(coeff, 0, SOFTMAX_COEFF_BYTES);
    for (u32 i = 0; i < 512; ++i) {
        float x = number(bits(0x1p-7f) + ((i ^ 256) << 18));
        double decay = activation_decay(x);
        coeff[i] = activation_pack(x >= 16 ? 65535 : (float)(1 / decay));
        coeff[i + 512] = activation_pack((float)decay);
    }
    for (u32 i = 0; i < 1024; ++i) {
        float x = number(bits(0x1p-31f) + ((i ^ 512) << 19));
        /* Keep the binary32 exponent and round to 12 fraction bits. */
        inverse[i] = (bits(1 / x) + 1024) >> 11;
    }
    /* The top byte selects the grid. The other fields carry slopes
     * for extrapolation, each truncated to the high 24 bits of binary32. */
    coeff[1024] = (0x34u << 24) | (0x7f800000u >> 8);
    coeff[1026] = bits(1) >> 8;
    /* The reciprocal grid spans 2^-31 through (31/16) * 2^32.
     * The magnitude of its endpoint derivative is 1 / x^2. */
    float xmax = 0x1.fp32f;
    inverse[1024] = (6u << 24) | (bits(-1 / (xmax * xmax)) >> 8);
    inverse[1025] = bits(0x1p62f) >> 8;
    inverse[1026] = bits(-0.25f) >> 8;
}

/* One 64-bit instruction per cycle after three control pairs. The
 * descriptor and the program load must point at the same first slot. */
static const u32 cycles[SOFTMAX_STEPS] = {1, 1, 3, 2, 1};

static u32 slot(u32 step)
{
    u32 start = 0;
    for (u32 i = 0; i < step; ++i) start += 3 + cycles[i];
    return start;
}

u32 softmax_program(u32 *p, u32 step)
{
    enum { IO, A, B, SCALE, C, D, E, F, G, H, J, V11, V12, PWL = 15 };
    enum { ADD = 1, SUB = 2, MUL = 1, MUL_CLAMP = 2, MOVE = 1, SETUP = 1u << 16 };
    if (!p || step >= SOFTMAX_STEPS) return 0;
    p[0] = 0x08010e5b;
    p[1] = slot(step);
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

int softmax_lower(u32 rows, u32 cols, u32 *descriptor, u32 *coeff, u32 *sram)
{
    if (!descriptor || !coeff || !sram || rows != 16 || (cols != 32 && cols != 64)) return 0;
    const u32 base = 96 * 1024, ring = rows * cols * 4;
    const u32 tile_rows = 320 / cols;
    const u32 cache = (2 * cols * tile_rows + 255) & ~255u;
    *sram = base + ring + cache;
    tables(coeff);
    memset(descriptor, 0, SOFTMAX_STEPS * 192);
    for (u32 i = 0; i < SOFTMAX_STEPS; ++i) {
        u32 *d = descriptor + i * 48;
        /* Vector passes operate on one value per row but retain the
         * original tile dimensions to keep row boundaries aligned. */
        int scalar = i == BROADCAST || i == RECIPROCAL;
        u32 external = i == MAXIMUM || i == EXP_SUM;
        u32 width = scalar ? 1 : cols;
        u32 extent = rows << 19 | width << 6;
        u32 input = width * (external ? 2 : 4), output = width * (i == NORMALIZE ? 2 : 4);
        d[0] = 0x80100046;
        d[1] = extent | (external ? 5 : 3) | (i == NORMALIZE ? 16 : 0);
        d[2] = 0xf8000000;
        d[3] = extent | 4;
        d[4] = tile_rows << 25 | cols << 18 | 0x4001;
        d[8] = (output * rows) << 16 | 0x1000 | external;
        if (external) {
            d[13] = base + (i == EXP_SUM ? ring : 0);
            d[14] = d[13] + cache;
        }
        d[15] = external ? 0x30000000 : 0x30080000;
        d[16] = (input * (scalar ? 1 : rows)) << 16 | input;
        d[17] = output;
        /* The exponential pass stores a full binary32 plane. The
         * normalization pass reads that ring in the same tile order. */
        d[18] = 1u << 28 | (i == EXP_SUM ? ring / 64 : 0);
        d[19] = i == EXP_SUM ? 0x04000000 : i == NORMALIZE ? 0x0bffffff : 0x0fffffff;
        d[20] = scalar ? 0x30000000 : 0x38000000;
        if (!external) d[19] |= 1u << 31; /* Binary32 input. */
        if (i != NORMALIZE) d[20] |= 1u << 26; /* Binary32 output. */
        else d[20] |= ring / 64;
        d[21] = i == NORMALIZE ? 0 : 0x03ffffff;
        d[22] = 1u << 17;
        d[23] = i == EXP_SUM || i == RECIPROCAL ? 2 : 0;
        d[27] = 0x15000 | slot(i) << 4 | (scalar ? 8 : i == MAXIMUM ? 9 : 0);
        d[28] = 5u << 26;
        d[29] = 0x7f800000;
        d[30] = 0xff800000;
        d[31] = i == BROADCAST ? 0xf800 : i == RECIPROCAL ? 0xe000 : 0x8000;
        d[35] = 0x07ffffff;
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
    u32 i = (x >> 19) & 1023;
    float a = number(table[i] << 11);
    float b = number(table[(i + 1) & 1023] << 11);
    return a + (b - a) * ((x & 0x7ffff) * 0x1p-19f);
}

int softmax_evaluate(const u32 *coeff, u32 cols, const void *input, void *output)
{
    if (!coeff || !input || !output || (cols != 32 && cols != 64)) return 0;
    float row[64], maximum = -65504;
    for (u32 i = 0; i < cols; ++i) {
        uint16_t h;
        memcpy(&h, (const unsigned char *)input + 2 * i, sizeof h);
        if ((h & 0x7c00) == 0x7c00) return 0;
        row[i] = sp_half(h);
        if (row[i] > maximum) maximum = row[i];
    }
    for (u32 i = 0; i < cols; ++i)
        row[i] = exponential(coeff, maximum - row[i]);
    /* Both widths fit one tile. A one-ulp change in the sum can cross
     * a reciprocal interpolation boundary when the SP drops its low byte. */
    float sum = 0;
    for (u32 i = 0; i < cols; i += 16) sum += sp_sum16(row + i);
    float scale = reciprocal(coeff + TABLE_STRIDE, sum);
    for (u32 i = 0; i < cols; ++i) {
        /* Round to nearest even, flushing binary16 subnormals. */
        u32 word = bits(row[i] * scale);
        u32 rounded = (word + 4095 + ((word >> 13) & 1)) >> 13;
        uint16_t h = rounded < (113u << 10) ? 0 : (uint16_t)(rounded - (112u << 10));
        memcpy((unsigned char *)output + 2 * i, &h, sizeof h);
    }
    return 1;
}
