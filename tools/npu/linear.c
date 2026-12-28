/* The NN treats the transposed matrix as a one-pixel-high image with
 * one channel per feature. Its 1x1 kernels are the rows of the weight matrix. */
#include "linear.h"
#include "coeff.h"
#include "transpose.h"
#include <float.h>
#include <string.h>

enum {
    CORES = 8, GROUP = NPU_COEFF_GROUP, LINE = 64, ROWS = NPU_LINEAR_ROWS,
    /* Each kernel needs at most eight pad bytes. The stream begins
     * with the number of kernels assigned to the core, little endian. */
    STREAM = 2 + (NPU_LINEAR_WEIGHTS + (GROUP - 1) * NPU_LINEAR_FEATURES) / CORES,
    PARAMS = (10 * NPU_LINEAR_FEATURES + LINE - 1) / LINE * LINE,
};

/* Each symbol has up to five prefix and seven payload bits. Two pairs
 * of prefixes drain the pipeline. Each stream fills whole 64-byte lines. */
_Static_assert(LINE + CORES * ((STREAM * 12 + 12 + LINE * 8 - 1) / (LINE * 8)) * LINE +
               PARAMS == NPU_LINEAR_COEFF_MAX, "projection coefficient bound");

static int tensors(const struct npu_linear *l)
{
    return l && l->input_scale > 0 && __builtin_isfinite(l->input_scale) &&
           l->output_scale > 0 && __builtin_isfinite(l->output_scale) && l->rows == ROWS &&
           ((l->inputs == 176 && (l->outputs == 176 || l->outputs == 352 || l->outputs == 704)) ||
            (l->inputs == 704 && l->outputs == 176));
}

static int valid(const struct npu_linear *l)
{
    return tensors(l) && l->weights && l->bias && l->weight_scale;
}

static uint32_t scale_bits(double m)
{
    if (!(m > 0 && m < 2)) return 0;
    float scale = (float)m;
    if (!__builtin_isnormal(scale) || scale >= 2) return 0;
    uint32_t bits;
    memcpy(&bits, &scale, 4);
    return bits;
}

/* The NN uses a single rounding for the per-channel multiplier. The
 * descriptor also records channel zero with the product rounded first. */
static uint32_t multiplier(const struct npu_linear *l, unsigned o)
{
    double product = (double)l->input_scale * l->weight_scale[o];
    return scale_bits(product / l->output_scale);
}

static unsigned padded(unsigned inputs)
{
    return (inputs + GROUP - 1) / GROUP * GROUP;
}

/* For a one-row 1x1 tile the accumulator has depth 32. As in Mesa's
 * etnaviv_ml_nn_v8.c, at most six ninths of that depth can hold kernels.
 * Spread each core's outputs over the fewest such groups (superblocks).
 * Only the last group can be short. */
static unsigned kernels_per_block(unsigned per_core)
{
    const unsigned limit = 32 * 6 / 9;
    unsigned blocks = (per_core + limit - 1) / limit;
    return (per_core + blocks - 1) / blocks;
}

/* Each core handles consecutive outputs in a superblock. Within the core,
 * store the first nine taps of every kernel, then the next nine, and so on. */
struct kernel_stream {
    unsigned core, inputs, per_core, kernels;
    const int8_t *src;
    int8_t *dst;
    unsigned base, k, j;
};

static void interleave(void *context, uint8_t taps[GROUP])
{
    struct kernel_stream *s = context;
    unsigned remaining = s->per_core - s->base;
    unsigned count = remaining < s->kernels ? remaining : s->kernels;
    unsigned first = s->base * CORES + s->core * count;
    unsigned pos = (first + s->j) * s->inputs + s->k;
    unsigned n = s->inputs - s->k < GROUP ? s->inputs - s->k : GROUP;
    if (s->src) {
        memcpy(taps, s->src + pos, n);
        memset(taps + n, 0, GROUP - n);
    } else memcpy(s->dst + pos, taps, n);

    if (++s->j == count) {
        s->j = 0;
        s->k += GROUP;
        if (s->k >= s->inputs) {
            s->k = 0;
            s->base += count;
        }
    }
}

/* The NN subtracts 128 at the input. Its signed 48-bit bias includes the
 * compensation. The sum fits even with 704 terms and INT32_MIN. */
static int64_t correction(const int8_t *w, unsigned inputs)
{
    int sum = 0;
    for (unsigned k = 0; k < inputs; k++) sum += w[k];
    return 128 * sum;
}

static unsigned aligned_bytes(unsigned bytes)
{
    return (bytes + LINE - 1) / LINE * LINE;
}

int npu_linear_lower(const struct npu_linear *l, uint32_t d[48],
                     uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t *sram)
{
    if (!valid(l) || !d || !coeff || !bytes || !sram) return 0;
    float product = l->input_scale * l->weight_scale[0];
    unsigned scale = scale_bits(product / l->output_scale);
    if (!scale) return 0;
    unsigned inputs = l->inputs, outputs = l->outputs, per_core = outputs / CORES;
    unsigned params = aligned_bytes(10 * outputs), stream = 2 + padded(inputs) * per_core;
    if (capacity < LINE + params) return 0;
    unsigned bound = LINE + CORES * aligned_bytes((stream * 12 + 12 + 7) / 8) + params;
    if (capacity > bound) capacity = bound;
    memset(coeff, 0, capacity);
    coeff[0] = 1 << 4; /* Byte coefficients, no run-length table */
    unsigned count[9] = {0}, index[8] = {0};
    count[0] = CORES + (padded(inputs) - inputs) * outputs;
    count[npu_coeff_length(per_core)] += CORES;
    for (unsigned i = 0; i < inputs * outputs; i++) count[npu_coeff_length(l->weights[i])]++;
    npu_coeff_map(count, index, coeff);

    unsigned pos = LINE;
    uint8_t data[2] = {per_core, 0};
    for (unsigned core = 0; core < CORES; core++) {
        struct kernel_stream s = {core, inputs, per_core, kernels_per_block(per_core), .src=l->weights};
        const struct npu_coeff_groups groups = {interleave, &s};
        unsigned bits = npu_coeff_encode(data, stream, index, &groups, coeff + pos, capacity - pos);
        unsigned size = aligned_bytes((bits + 7) / 8);
        if (!bits || size + params > capacity - pos) return 0;
        memcpy(coeff + 28 + 4 * core, &bits, 4);
        pos += size;
    }
    for (unsigned o = 0; o < outputs; o++) {
        uint8_t *p = coeff + pos + 10 * o;
        int64_t b = l->bias[o] + correction(l->weights + o * inputs, inputs);
        uint32_t m = multiplier(l, o);
        if (!m) return 0;
        memcpy(p, &b, 6);
        memcpy(p + 6, &m, 4);
    }
    *bytes = pos + params;

    /* INT16 depth strides count bytes. Both tensor rings count cache lines. */
    unsigned stride = ROWS * 2;
    memset(d, 0, 48 * sizeof *d);
    d[0] = (7u << 29) | (kernels_per_block(per_core) << 20) | (inputs << 6) | (1u << 2) | 2;
    d[1] = (1u << 19) | (ROWS << 6) | 2;
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26);
    d[3] = (1u << 19) | (ROWS << 6) | (1u << 3);
    d[4] = (1u << 25) | (ROWS << 18) | (1u << 14) | outputs;
    d[8] = (stride << 16) | (1u << 12) | 4u;
    /* Leave the first 96 KiB reserved. Put the kernel cache between the
     * two rings. The cache allowance inferred from the query, key and
     * digit projections is the maximum slack in a four-line burst. */
    d[11] = 96 * 1024 + inputs * stride;
    unsigned cache = (*bytes + 3 * LINE + 255u) & ~255u;
    unsigned scratch = npu_transpose_scratch(outputs, ROWS);
    d[12] = d[11] + (cache < scratch ? scratch : cache);
    *sram = d[12] + outputs * stride;
    d[15] = (scale & (3u << 28)) | (((scale >> 1) & 63) << 22) | (3u << 20);
    d[16] = (stride << 16) | stride;
    d[17] = ((scale >> 7) << 24) | stride;
    d[18] = (1u << 28) | (1u << 26) | (outputs * stride / LINE);
    d[20] = inputs * stride / LINE;
    d[22] = ((scale >> 15) & 255) << 18;
    d[27] = 0x15000;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = 0x7800; /* INT16 per-channel mode */
    d[35] = (1u << 27) - 1;
    return 1;
}

/* Inverting the rounded multiplier gives a channel scale within one
 * binary32 step of the original. Half a step at the multiplier is at
 * most one step at the unscaled weight. Both rounding rules are monotone,
 * so a difference determines which adjacent value the encoding requires.
 * The caller compares the complete re-encoding before execution. */
static float channel_scale(const struct npu_linear *l, float m, float descriptor)
{
    double inverse = (double)m * l->output_scale / l->input_scale;
    float w = inverse > FLT_MAX ? FLT_MAX : (float)inverse;
    double product = (double)l->input_scale * w;
    float actual = (float)(product / l->output_scale);
    if (actual == m && descriptor) {
        actual = (product > FLT_MAX ? FLT_MAX : (float)product) / l->output_scale;
        m = descriptor;
    }
    uint32_t bits;
    memcpy(&bits, &w, 4);
    bits += (actual < m) - (actual > m);
    memcpy(&w, &bits, 4);
    return w;
}

int npu_linear_decode(const uint32_t d[48], const uint8_t *coeff, uint32_t bytes,
                      struct npu_linear *l, int8_t *weights, int32_t *bias, float *ws)
{
    if (!tensors(l) || !d || !coeff || !weights || !bias || !ws) return 0;
    unsigned inputs = l->inputs, outputs = l->outputs, per_core = outputs / CORES;
    unsigned params = aligned_bytes(10 * outputs), stream = 2 + padded(inputs) * per_core;
    if (bytes < LINE + params) return 0;
    if (((d[0] >> 6) & 0x3fff) != inputs || (d[4] & 0x3fff) != outputs ||
        ((d[1] >> 6) & 0x1fff) != ROWS) return 0;
    uint32_t first = (d[15] & (3u << 28)) | ((d[2] >> 27) << 23) |
                     (((d[22] >> 18) & 255) << 15) | ((d[17] >> 24) << 7) |
                     (((d[15] >> 22) & 63) << 1) | ((d[2] >> 26) & 1);
    float descriptor;
    memcpy(&descriptor, &first, 4);
    if (!scale_bits(descriptor)) return 0;
    uint32_t map;
    memcpy(&map, coeff + 20, 4);
    unsigned pos = LINE;
    for (unsigned core = 0; core < CORES; core++) {
        uint8_t data[2];
        struct kernel_stream s = {core, inputs, per_core, kernels_per_block(per_core), .dst=weights};
        const struct npu_coeff_groups groups = {interleave, &s};
        unsigned bits;
        memcpy(&bits, coeff + 28 + 4 * core, 4);
        if (bits > stream * 12 + 12) return 0;
        unsigned size = aligned_bytes((bits + 7) / 8);
        if (size > bytes - pos ||
            !npu_coeff_decode(coeff + pos, bits, map, &groups, data, stream) ||
            data[0] != per_core || data[1]) return 0;
        pos += size;
    }
    if (bytes - pos != params) return 0;
    for (unsigned o = 0; o < outputs; o++) {
        const uint8_t *p = coeff + pos + 10 * o;
        int64_t b = 0;
        memcpy(&b, p, 6);
        if (b & (INT64_C(1) << 47)) b -= INT64_C(1) << 48;
        b -= correction(weights + o * inputs, inputs);
        if (b < INT32_MIN || b > INT32_MAX) return 0;
        bias[o] = (int32_t)b;
        float m;
        memcpy(&m, p + 6, 4);
        if (!scale_bits(m)) return 0;
        ws[o] = channel_scale(l, m, o ? 0 : descriptor);
    }
    l->weights = weights;
    l->bias = bias;
    l->weight_scale = ws;
    return 1;
}

int npu_linear_run(const struct npu_linear *l, const int16_t *input, int16_t *output)
{
    if (!valid(l) || !input || !output) return 0;
    unsigned inputs = l->inputs, outputs = l->outputs;
    for (unsigned o = 0; o < outputs; o++) {
        uint32_t scale = multiplier(l, o);
        if (!scale) return 0;
        for (unsigned r = 0; r < ROWS; r++) {
            int64_t acc = l->bias[o];
            for (unsigned k = 0; k < inputs; k++)
                acc += input[k * ROWS + r] * l->weights[o * inputs + k];
            int64_t y = npu_rescale(acc, scale);
            output[o * ROWS + r] = y < INT16_MIN ? INT16_MIN : y > INT16_MAX ? INT16_MAX : (int16_t)y;
        }
    }
    return 1;
}
