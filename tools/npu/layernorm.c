#include "layernorm.h"
#include "sp.h"
#include <string.h>

typedef uint32_t u32;

static u32 bits(float x)
{
    u32 word;
    memcpy(&word, &x, sizeof word);
    return word;
}

static float value(u32 word)
{
    float x;
    memcpy(&x, &word, sizeof x);
    return x;
}

/* Positive normal inputs only. Start at the next power of two above
 * sqrt(x). The initial ratio is at most two, so six Newton steps give
 * more than enough precision for a binary32 result without libm. */
double npu_inverse_root(float x)
{
    int exponent = (int)(bits(x) >> 23) - 127;
    double y = value((u32)((exponent + 254) / 2 + 1) << 23);
    for (int i = 0; i < 6; ++i) y = (y + x / y) * 0.5;
    return 1 / y;
}

static void variance_table(u32 *table)
{
    /* Four knots per exponent. Unlike the activation engine, this SP
     * profile keeps all eight exponent bits and twelve fraction bits.
     * The reserved exponent repeats the upper endpoint. */
    const float epsilon = 1e-5f;
    for (u32 i = 0; i < 1024; ++i) {
        float x = value(i < 255 * 4 ? i << 21 : 0x7f7fffffu);
        table[i] = (bits(npu_inverse_root(x + epsilon)) + 1024) >> 11;
    }
    table[1024] = bits(0x1p-110f); /* Small-argument cutoff. */
    /* Magnitude of the tangent slope at zero. */
    table[1025] = table[1026] = bits(npu_inverse_root(epsilon) / (2 * epsilon)) >> 8;
    memset(table + 1027, 0, NPU_LN_COEFF - NPU_LN_TABLE);
}

/* The output scale is an unsigned power of two. The SDK can select
 * more than 15 fractional bits for small affine results. */
static int valid_output(unsigned fl)
{
    return fl >= 1 && fl <= 31;
}

int npu_layernorm_parameters(u32 cols, const float *beta, const float *gamma, unsigned output_fl)
{
    if (!beta || !gamma || !valid_output(output_fl) || !cols || cols > NPU_LN_MAX_AXIS) return 0;
    float scale = 1u << output_fl;
    /* The parameter program scales both vectors before the affine pass. */
    for (u32 j = 0; j < cols; ++j)
        if (!__builtin_isfinite(beta[j] * scale) || !__builtin_isfinite(gamma[j] * scale)) return 0;
    return 1;
}

static float input_step(int fl)
{
    return value((u32)(127 - fl) << 23);
}

static float read_code(const unsigned char *p, float step)
{
    int16_t x;
    memcpy(&x, p, sizeof x);
    return x * step;
}

/* Multiplier and adder are separate units. Round each product before
 * adding, including when the host compiler can contract the operations. */
static float product(float a, float b)
{
    volatile float result = a * b;
    return result;
}

/* The sum engine reduces adjacent pairs in groups of 16 and adds the
 * group results in order. A tile boundary starts a fresh group. This is
 * observable by combining a unit square with two half-ulp squares (Q13
 * codes 8192, 2 and 2). At columns 64, 127 and 128 the sum retains one
 * ulp. At columns 64, 126 and 127 it loses both halves. */
static float moments(const unsigned char *src, u32 cols, float step, float *mean)
{
    float sum = 0, squares = 0;
    for (u32 tile = 0; tile < cols; tile += 127) {
        u32 end = tile + 127 < cols ? tile + 127 : cols;
        for (u32 start = tile; start < end; start += 16) {
            float lanes[16] = {0}, squared[16] = {0};
            for (u32 i = 0; i < 16 && start + i < end; ++i) {
                float x = read_code(src + 2 * (start + i), step);
                lanes[i] = x;
                squared[i] = product(x, x);
            }
            sum += sp_sum16(lanes);
            squares += sp_sum16(squared);
        }
    }
    float scale = 1.0f / cols;
    *mean = sum * scale;
    return product(squares, scale) - product(*mean, *mean);
}

int npu_layernorm_evaluate(u32 rows, u32 cols, const u32 *coeff, const float *beta,
                           const float *gamma, const void *input, void *output,
                           int input_fl, unsigned output_fl)
{
    if (!input || !output || !coeff || !npu_layernorm_steps(rows, cols) ||
        input_fl < -15 || input_fl > 15 || !npu_layernorm_parameters(cols, beta, gamma, output_fl)) return 0;
    float step = input_step(input_fl), scale = 1u << output_fl;
    const unsigned char *src = input;
    unsigned char *dst = output;
    for (u32 r = 0; r < rows; ++r, src += 2 * cols, dst += 2 * cols) {
        float mean;
        float variance = moments(src, cols, step, &mean);
        /* The PWL profile uses 24 input bits. The ten high magnitude bits
         * select the lower knot. Cancellation can make the computed
         * variance negative. The SP restores its sign after interpolation. */
        u32 word = (bits(variance) & 0x7fffffff) >> 8;
        u32 i = word >> 13;
        float fraction = (word & 8191) * 0x1p-13f;
        float a = value(coeff[i] << 11), b = value(coeff[i + 1] << 11);
        float gain = a + product(b - a, fraction);
        if (variance < 0) gain = -gain;
        for (u32 j = 0; j < cols; ++j) {
            float z = (read_code(src + 2 * j, step) - mean) * gain;
            int16_t code = npu_output_code(product(z, gamma[j] * scale) + beta[j] * scale);
            memcpy(dst + 2 * j, &code, sizeof code);
        }
    }
    return 1;
}

enum stage { MOMENTS, STATS, NORMALIZE, PARAMETERS, AFFINE };

/* Each loop starts with three control pairs. Unit operations and register
 * numbers follow VX/vx_spinst.h. The controls encode the observed pipeline
 * delays and vector access modes for these five schedules. */
static u32 program(u32 *p, enum stage stage, u32 slot, u32 cols)
{
    enum { IO, R1, R2, SCALE, OFFSET, R5, R6, R7, R8, R9, R10, V11, V12, PWL = 15, SUM = 15 };
    enum { ADD = 1, SUB = 2, MUL = 1, CLAMP = 2, MOVE = 1, SETUP = 1 };
    enum { INTERLEAVE = 1, VECTOR_PAIR = 3, RESET_VECTORS = 3 << 4, POP_ROWS = 3 << 6,
           SCALAR = 1 << 10, TWO_SUMS = 0x1d060000 };
    p[0] = 0x08010e5b;
    p[1] = slot;
    p += 2;
    switch (stage) {
    case MOMENTS:
        /* Scale to float, forward x to SRAM and accumulate x and x*x. */
        sp_pair(p, 2 << 16, 0);
        sp_pair(p + 4, 3 | 7 << 8, 0);
        sp_pair(p + 8, TWO_SUMS | SCALAR | RESET_VECTORS, 0);
        sp_pair(p + 12, sp_unit(CLAMP, R1, SCALE, IO) << 16 | sp_unit(ADD, SUM, OFFSET, R2),
                sp_unit(MOVE, IO, R2, 0));
        sp_pair(p + 16, sp_unit(MUL, SUM, R2, R2) << 16, sp_unit(MOVE, R2, R1, 0));
        return 5;
    case STATS:
        /* V11 and V12 hold the sums. Multiply both by 1/cols. The
         * subtraction forms the variance from the preceding products.
         * PWL supplies the base value and interpolation operands. */
        sp_pair(p, 5 << 16, VECTOR_PAIR << 17);
        sp_pair(p + 4, 22 << 8 | 4 << 24, 0);
        sp_pair(p + 8, SCALAR | 2 << 2 | 2, 1 << 16 | 5 << 24);
        sp_pair(p + 12, sp_unit(MUL, R5, SCALE, V11) << 16, 0);
        sp_pair(p + 16, sp_unit(MUL, R5, SCALE, V12) << 16 | sp_unit(SUB, R6, OFFSET, R5),
                sp_unit(MOVE, R10, R1, 0));
        sp_pair(p + 20, sp_unit(MUL, R9, PWL, PWL) << 16 | sp_unit(SUB, R7, PWL, PWL), 0);
        sp_pair(p + 24, sp_unit(MUL, OFFSET, R5, R5) << 16 | sp_unit(ADD, V12, R10, R8),
                sp_unit(MOVE, V11, R5, 0));
        sp_pair(p + 28, sp_unit(MUL, R8, R7, R9) << 16, SETUP << 16 | R6);
        return 8;
    case NORMALIZE:
        /* Broadcast one mean and reciprocal standard deviation per row. */
        sp_pair(p, 1 << 16, 0);
        sp_pair(p + 4, 3 | 3 << 8, 0);
        sp_pair(p + 8, SCALAR | POP_ROWS, 0);
        sp_pair(p + 12, sp_unit(MUL, IO, R2, R1) << 16 | sp_unit(SUB, R1, V11, IO),
                sp_unit(MOVE, R2, V12, 0));
        return 4;
    case PARAMETERS:
        /* Interleave gamma and beta, converting both to output units. */
        sp_pair(p, 2 << 16, INTERLEAVE << 17);
        sp_pair(p + 4, 0, 0);
        sp_pair(p + 8, SCALAR | RESET_VECTORS, 0);
        sp_pair(p + 12, sp_unit(MUL, V11, OFFSET, IO) << 16, 0);
        sp_pair(p + 16, sp_unit(MUL, V12, OFFSET, IO) << 16, 0);
        return 5;
    case AFFINE:
        /* One 16-lane vector fits in scalar registers. Load the
         * coefficients once and overlap the multiply with the previous
         * vector's add. Two vectors need an extra cycle for the product. */
        if (cols <= 16) {
            sp_pair(p, 1 << 16 | 3, 0);
            sp_pair(p + 4, 3 | 3 << 8, 0);
            sp_pair(p + 8, SCALAR, 0);
            sp_pair(p + 12, 0, sp_unit(MOVE, R1, V11, 0));
            sp_pair(p + 16, 0, sp_unit(MOVE, R2, V12, 0));
            sp_pair(p + 20, 0, 0);
            sp_pair(p + 24, sp_unit(MUL, SCALE, R1, IO) << 16 | sp_unit(ADD, IO, SCALE, R2), 0);
            return 7;
        }
        if (cols <= 32) {
            sp_pair(p, 3 << 16, 0);
            sp_pair(p + 4, 1 | 5 << 8, 1 << 24);
            sp_pair(p + 8, SCALAR, 1 << 24);
            sp_pair(p + 12, sp_unit(MUL, R1, V11, IO) << 16, sp_unit(MOVE, V11, V11, 0));
            sp_pair(p + 16, sp_unit(ADD, R2, OFFSET, V12), sp_unit(MOVE, V12, V12, 0));
            sp_pair(p + 20, sp_unit(ADD, IO, R2, R1), 0);
            return 6;
        }
        /* Keep the vectors live across rows for gamma*z + beta. */
        sp_pair(p, 2 << 16, 0);
        sp_pair(p + 4, 1 | 3 << 8 | 1 << 24, 1 << 8 | 2 << 24);
        sp_pair(p + 8, SCALAR, 2 << 24);
        sp_pair(p + 12, sp_unit(MUL, R1, V11, IO) << 16, sp_unit(MOVE, V11, V11, 0));
        sp_pair(p + 16, sp_unit(ADD, IO, V12, R1), sp_unit(MOVE, V12, V12, 0));
        return 5;
    }
    return 0;
}

enum { BASE = 96 * 1024, NO_RING = (1 << 26) - 1, TILE_ELEMENTS = 320 };

static u32 padded(u32 bytes)
{
    return (bytes + 255) & ~255u;
}

static u32 tile_rows(u32 x, u32 height)
{
    return height < TILE_ELEMENTS / x ? height : TILE_ELEMENTS / x;
}

/* With one row block both caches borrow an unused ring. Otherwise
 * the normalized rows stay live while preparing the next block. */
static u32 shared_cache(u32 rows, u32 cols)
{
    if (rows <= 64) return 0;
    u32 blocks = npu_layernorm_blocks(rows), x = cols < 127 ? cols : 127;
    /* The input tile has at least two INT16 rows, so it can also
     * hold one binary32 vector of at most x parameters. */
    return padded(2 * x * tile_rows(x, (rows + blocks - 1) / blocks));
}

struct schedule { u32 rows, blocks, groups, chunks; };

static struct schedule schedule(u32 rows, u32 cols)
{
    if (!rows || !cols || rows > NPU_LN_MAX_AXIS || cols > NPU_LN_MAX_AXIS)
        return (struct schedule){0};
    const u32 space = 512 * 1024 - BASE;
    u32 chunk = rows;
    if (2 * padded(rows * cols * 4) + shared_cache(rows, cols) > space) {
        /* Pack complete 64-row blocks so both float planes are aligned.
         * Very wide rows fit only one (possibly partial) block. */
        u32 full = (space - padded(2 * TILE_ELEMENTS)) / (8 * 64 * cols);
        chunk = full ? 64 * full : space / (8 * cols);
    }
    u32 chunks = (rows + chunk - 1) / chunk;
    u32 blocks = chunk < 64 ? chunks : npu_layernorm_blocks(rows);
    return (struct schedule){chunk, blocks, chunks * npu_layernorm_groups(cols), chunks};
}

unsigned npu_layernorm_steps(u32 rows, u32 cols)
{
    struct schedule s = schedule(rows, cols);
    return 3 * s.blocks + 2 * s.groups;
}

unsigned npu_layernorm_patches(u32 rows, u32 cols)
{
    struct schedule s = schedule(rows, cols);
    return 1 + 11 * s.blocks + 7 * s.groups;
}

unsigned npu_layernorm_states(u32 rows, u32 cols)
{
    struct schedule s = schedule(rows, cols);
    return 40 + (120 + 168 + 104) * s.blocks + 2 * 120 * s.groups
           + 16 * ((cols <= 16) + (cols <= 32)) * s.chunks;
}

struct layout {
    u32 rows, cols, group, output_fl;
    float step;
    enum npu_ln_site site;
    /* Zero denotes an external input or output. The two scratch planes
     * hold binary32 values before and after normalization. */
    u32 input, output, moments, normalized, image_limit, parameter_cache;
};

static void descriptor(u32 *d, enum stage stage, u32 slot, const struct layout *l, u32 row, u32 offset, u32 block)
{
    u32 cols = l->cols, ring = padded(l->rows * cols * 4);
    u32 remaining = cols - offset / 4;
    u32 group = remaining < l->group ? remaining : l->group;
    u32 width = stage >= PARAMETERS ? group : stage == STATS ? 1 : cols;
    u32 height = stage == PARAMETERS ? 1 : stage == AFFINE ? l->rows : block;
    u32 shape = height << 19 | width << 6;
    u32 x = stage >= PARAMETERS ? group : cols < 127 ? cols : 127;
    u32 y = stage >= PARAMETERS ? 1 : tile_rows(x, height);
    u32 src = stage == MOMENTS ? cols * 2 : stage == STATS ? 4 : cols * 4;
    u32 dst = stage == AFFINE ? cols * 2 : width * 4;
    /* Splitting the row range changes the height and start address,
     * while each full matrix retains its original plane stride. */
    u32 src_plane = src * (stage == STATS || stage == PARAMETERS ? 1 : l->rows);
    int store = stage == MOMENTS || stage == NORMALIZE;
    u32 dst_plane = dst * (store ? l->rows : height);
    int external = (stage == MOMENTS && !l->input) || stage == PARAMETERS;
    int load = stage == NORMALIZE || stage == AFFINE;
    u32 read_ring = load ? ring : stage == MOMENTS && l->input ? ring / 2 : 0;
    u32 write_ring = store ? ring : stage == AFFINE && l->output ? ring / 2 : 0;
    float step = l->step;
    u32 scale = bits(stage == MOMENTS ? step : stage == STATS ? 1.0f / cols : 1);
    memset(d, 0, 192);
    d[0] = 0x80100046;
    d[1] = shape | (stage == MOMENTS ? 0 : 3);
    d[2] = (scale >> 23) << 27 | (scale & 1) << 26;
    d[3] = shape | (stage == MOMENTS ? 0 : 4);
    d[4] = y << 25 | x << 18 | 0x4001;
    d[8] = (dst_plane << 16) | 0x1000 | external;
    d[15] = (scale & (3u << 28)) | ((scale >> 1 & 63) << 22) | (1u << 19);
    d[16] = src_plane << 16 | src;
    d[17] = (scale >> 7) << 24 | dst;
    d[18] = 1u << 28 | write_ring / 64;
    d[19] = write_ring ? 0 : NO_RING | ((height * dst % 64 == 0) << 27);
    if (stage == STATS || (external && src_plane % 64 == 0)) d[19] |= 1u << 26;
    if (stage != MOMENTS) d[19] |= 1u << 31;
    d[20] = read_ring / 64;
    d[21] = read_ring ? 0 : NO_RING;
    d[22] = ((scale >> 15 & 255) << 18) | 1u << 17;
    d[26] = (dst_plane & 0xffff0000u) | (src_plane >> 16);
    /* Stats and parameters write only the vector registers. */
    d[27] = 0x15000 | slot << 4 | (stage == STATS || stage == PARAMETERS ? 8 : 0);
    d[28] = (stage == PARAMETERS ? 7u : 5u) << 26;
    d[29] = stage == MOMENTS ? bits(INT16_MAX * step) : 0x7f800000;
    d[30] = stage == MOMENTS ? bits(INT16_MIN * step) : 0xff800000;
    d[31] = 0x8000;
    d[35] = NO_RING | 1u << 26;
    if (stage == MOMENTS) {
        if (external) {
            d[14] = l->image_limit;
            d[13] = d[14] - padded(x * y * 2);
        }
        /* The residual sum feeds this pass through SRAM or graph output 0. */
        if (l->site != NPU_LN_INPUT)
            d[31] |= (row ? 12u : 14u) << 11;
        d[27] |= scale & (1u << 30); /* High exponent bit. */
        d[15] |= 1u << 20;
        d[20] |= 15u << 26;
    } else if (stage == STATS) {
        d[20] |= 13u << 26;
        d[23] = 127u << 25 | 2;
        d[7] = row * 4;
        d[31] |= (row || l->site != NPU_LN_INPUT ? 12u : 15u) << 11;
    } else if (stage == NORMALIZE) {
        d[20] |= 15u << 26;
    } else if (stage == PARAMETERS) {
        u32 cache = padded(l->group * 4);
        d[7] = offset;
        d[13] = l->parameter_cache;
        d[14] = d[13] + cache;
        d[20] |= 1u << 26;
        d[23] = (127u + l->output_fl) << 25;
        d[27] |= 1u << 31; /* Exponent bit 7 for positive fractional lengths. */
        d[32] = d[16];
        d[33] = src_plane % 64 == 0;
        d[35] |= 1u << 31;
    } else {
        d[15] |= 1u << 21;
        d[20] |= 14u << 26;
    }
}

static int lower(struct layout l, u32 middle, u32 *descriptors, u32 *operations,
                 u32 *patches, u32 *ranges, u32 *states, u32 *coeff)
{
    u32 rows = l.rows, cols = l.cols, group = l.group;
    u32 steps = npu_layernorm_steps(rows, cols), blocks = npu_layernorm_blocks(rows);
    if (!descriptors || !operations || !patches || !ranges || !states || !coeff) return 0;
    variance_table(coeff);
    const u32 last = UINT32_MAX;
    const u32 init[] = {0x0801028a,0x11,0x08010e13,2,0x08010e4e,0,0x08010e4f,0,0x08010e50,0};
    const u32 setup[] = {0xffff,0xffff,last,0,0,1,0,last};
    const u32 base[7] = {1,20,8,last};
    u32 start = sizeof init, slot = 0, patch = 1, index = 0, layer = 0, function = 0;
    u32 param = 0, table = 0;
    if (l.site == NPU_LN_GLU) {
        /* Continue from the residual add, independent of how its inputs
         * were tiled. Operation zero is the graph setup. */
        if (!middle) return 0;
        const u32 *add = operations + 8 * middle;
        index = middle;
        layer = add[2] + 1;
        function = add[7] + 1;
        patch = add[4] + add[5];
        slot = 6;
        start += index * 32 + 8 + slot * 16;
        table = 1;
    } else if (l.site != NPU_LN_INPUT) {
        /* Only the reference stream has a separate scale program.
         * Both projections and activation need a coefficient patch.
         * An SRAM sum also needs a patch for the ring end. */
        index = steps + middle;
        layer = 1 + middle;
        function = 5 + middle;
        patch = npu_layernorm_patches(rows, cols) + npu_layernorm_groups(cols) + middle * 5 + 3 + !!l.input;
        param = 2;
        table = 4;
        start = npu_layernorm_states(rows, cols) + middle * 32;
        slot = blocks * (5 + 8 + 4) + npu_layernorm_groups(cols) * (5 + 5);
        if (middle == 9) {
            start += 8 + 4 * 16;
            slot += 4;
        }
    } else {
        memcpy(states, init, sizeof init);
        memcpy(operations, setup, sizeof setup);
        memcpy(patches, base, sizeof base);
        ranges[0] = 0;
        ranges[1] = sizeof init;
    }
    u32 source = l.input ? 8 : l.site == NPU_LN_INPUT ? 1 : 2;
    /* The affine pass releases both rings. Advance only the external
     * tensor addresses and continue the SP slot sequence. */
    u32 chunk = schedule(rows, cols).rows;
    for (u32 start_row = 0; start_row < rows; start_row += chunk) {
        l.rows = rows - start_row < chunk ? rows - start_row : chunk;
        blocks = npu_layernorm_blocks(l.rows);
        u32 external = 2 * start_row * cols, ring = padded(l.rows * cols * 4);
        u32 first = 3 * blocks, row = 0;
        for (u32 i = 0; i < first + 2 * npu_layernorm_groups(cols); ++i, ++index) {
            enum stage stage = i < first ? i % 3 : PARAMETERS + (i - first) % 2;
            u32 block = l.rows / blocks + (i / 3 < l.rows % blocks);
            u32 offset = i < first ? 0 : (i - first) / 2 * group * 4;
            u32 plane = row * cols * 4;
            u32 *d = descriptors + index * 48;
            descriptor(d, stage, slot, &l, row, offset, block);
            if (external % 64 && (stage == MOMENTS || stage == AFFINE))
                d[19] &= ~(1u << (stage == MOMENTS ? 26 : 27));
            u32 *p = states + start / 4;
            u32 count = program(p, stage, slot, cols);
            slot = (slot + count) & 255;
            u32 prefix = 8 + 16 * count;
            const u32 run[] = {0x08010e4c, stage == PARAMETERS ? 0x04b3f040 : 0x04b3e040,
                               0x08010e5a,0x00451440,0x08010428,0,0x08010429,0};
            memcpy(p + prefix / 4, run, sizeof run);
            ranges[2 * index + 2] = start;
            ranges[2 * index + 3] = prefix + sizeof run;
            start += prefix + sizeof run;

            /* All descriptors belong to the same layer. Patches refer to
             * byte offsets within the group's source and destination planes. */
            const u32 address[7] = {0,prefix + 20,0,0,0,1};
            memcpy(patches + patch * 7, address, sizeof address);
            const u32 relocations[][4][7] = {
                [MOMENTS] = {{1,24,source,l.input ? last : 0,l.input + external + plane / 2},
                             {!!l.input,84,8,last,l.input + ring / 2,1},
                             {1,28,8,last,l.moments + plane},{1,76,8,last,l.moments + ring,1}},
                [STATS] = {{1,20,5,table,0,1}},
                [NORMALIZE] = {{1,24,8,last,l.moments + plane},{1,84,8,last,l.moments + ring,1},
                               {1,28,8,last,l.normalized + plane},{1,76,8,last,l.normalized + ring,1}},
                [PARAMETERS] = {{1,136,6,param,offset},{1,24,6,param + 1,offset}},
                [AFFINE] = {{1,24,8,last,l.normalized + offset},{1,84,8,last,l.normalized + ring,1},
                            {1,28,l.output ? 8 : 2,l.output ? last : 0,l.output + external + offset / 2},
                            {!!l.output,76,8,last,l.output + ring / 2,1}}
            };
            u32 begin = patch++;
            for (u32 j = 0; j < 4; ++j)
                if (relocations[stage][j][0])
                    memcpy(patches + patch++ * 7, relocations[stage][j], 28);
            const u32 op[] = {6,index,layer,index + 1,begin,patch - begin,0,function + stage};
            memcpy(operations + 8 * (index + 1), op, sizeof op);
            if (stage == NORMALIZE) row += block;
        }
    }
    return 1;
}

int npu_layernorm_lower(u32 rows, u32 cols, u32 *descriptors, u32 *operations,
                        u32 *patches, u32 *ranges, u32 *states, u32 *coeff, u32 *sram,
                        unsigned input_fl, unsigned output_fl)
{
    u32 chunk = schedule(rows, cols).rows;
    if (!chunk || !input_fl || input_fl > 15 || !valid_output(output_fl) || !sram) return 0;
    u32 groups = npu_layernorm_groups(cols), group = (cols + groups - 1) / groups;
    u32 cache = shared_cache(chunk, cols), params = padded(group * 4);
    u32 ring = padded(chunk * cols * 4), middle = BASE + ring + cache, end = middle + ring;
    if (end > 512 * 1024) return 0;
    const struct layout l = {
        rows, cols, group, output_fl, input_step(input_fl), NPU_LN_INPUT,
        0, 0, BASE, middle, cache ? middle : end,
        group == cols ? BASE : cache ? BASE + ring : BASE + ring - params
    };
    if (!lower(l, 0, descriptors, operations, patches, ranges, states, coeff)) return 0;
    *sram = end;
    return 1;
}

int npu_layernorm_embedded(enum npu_ln_site site, unsigned middle, u32 end, int input_fl, unsigned output_fl,
                           u32 *descriptors, u32 *operations, u32 *patches,
                           u32 *ranges, u32 *states, u32 *coeff)
{
    if ((site == NPU_LN_OUTPUT || site == NPU_LN_QKV) && middle != 6 && middle != 9) return 0;
    if ((unsigned)site > NPU_LN_GLU || input_fl < -15 || input_fl > 15 ||
        !output_fl || output_fl > 15) return 0;
    /* Place the two float planes at opposite ends and keep cache space
     * between them. Only a graph ending in normalization needs an extra
     * INT16 plane at the high end for the incoming residual. */
    enum { rows = 128, cols = 176, plane = rows * cols * 2 };
    int final = site == NPU_LN_OUTPUT;
    u32 group = cols / npu_layernorm_groups(cols);
    u32 cache = padded(group * 4); /* Also fits a 127 x 2 input tile. */
    if (end % 256 || end > 512 * 1024 || end < BASE + (4 + final) * plane + cache) return 0;
    u32 high = end - (2 + final) * plane;
    const struct layout l = {
        rows, cols, group, output_fl, input_step(input_fl), site,
        final ? end - plane : 0, final ? 0 : BASE,
        final ? high : BASE, final ? BASE : high, BASE + 2 * plane + cache,
        final ? BASE + 2 * plane : high - cache
    };
    return lower(l, middle, descriptors, operations, patches, ranges, states, coeff);
}
