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

/* Both eight-row tensor rings and the cache share 416 KiB. The
 * cache includes three burst lines and rounds up to 256 bytes. */
_Static_assert(4 * ROWS * NPU_LINEAR_FEATURES + ((NPU_LINEAR_COEFF_MAX + 3 * LINE + 255) & ~255u)
               <= (512 - 96) * 1024, "projection SRAM bound");

static int power_of_two(float x)
{
    uint32_t bits;
    memcpy(&bits, &x, 4);
    return __builtin_isnormal(x) && !(bits & 0x7fffff);
}

static int tensors(const struct npu_linear *l)
{
    if (!l || !(l->input_scale > 0) || !__builtin_isfinite(l->input_scale) ||
        !(l->output_scale > 0) || !__builtin_isfinite(l->output_scale)) return 0;
    if (l->rows == ROWS)
        return npu_transpose_loads(l->inputs) && npu_transpose_stores(l->outputs) &&
               l->inputs * l->outputs <= NPU_LINEAR_WEIGHTS;
    if (l->rows != NPU_LINEAR_DFP_ROWS || !power_of_two(l->input_scale) ||
        !power_of_two(l->output_scale)) return 0;
    return (l->inputs == 176 && (l->outputs == 176 || l->outputs == 180 ||
                                 l->outputs == 352 || l->outputs == 704)) ||
           (l->inputs == 704 && l->outputs == 176);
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
 * eight-row descriptor also records channel zero with the product rounded first. */
static uint32_t multiplier(const struct npu_linear *l, unsigned o)
{
    double product = (double)l->input_scale * l->weight_scale[o];
    return scale_bits(product / l->output_scale);
}

static unsigned padded(unsigned inputs)
{
    return (inputs + GROUP - 1) / GROUP * GROUP;
}

/* Each core processes a group of output kernels per superblock. The
 * last group can be short. All 128-row encoder projections use a
 * 112-wide tile with six kernels per core. */
static unsigned kernels_per_block(const struct npu_linear *l)
{
    if (l->rows == NPU_LINEAR_DFP_ROWS) return 6;
    /* For the smaller tile, spread the outputs over the fewest
     * superblocks that fit six ninths of the accumulator depth
     * (Mesa etnaviv_ml_nn_v8.c). */
    unsigned per_core = l->outputs / CORES;
    const unsigned limit = 32 * 6 / 9;
    unsigned blocks = (per_core + limit - 1) / limit;
    return (per_core + blocks - 1) / blocks;
}

/* Give any remainder to the first cores of the final superblock. */
static unsigned assigned(unsigned outputs, unsigned core)
{
    return outputs / CORES + (core < outputs % CORES);
}

/* Each core handles consecutive outputs in a superblock. Within the core,
 * store the first nine taps of every kernel, then the next nine, and so on. */
struct kernel_stream {
    unsigned core, inputs, outputs, kernels;
    const int8_t *src;
    int8_t *dst;
    unsigned base, k, j;
};

static void interleave(void *context, uint8_t taps[GROUP])
{
    struct kernel_stream *s = context;
    unsigned block = s->outputs - s->base;
    if (block > CORES * s->kernels) block = CORES * s->kernels;
    unsigned count = assigned(block, s->core);
    unsigned extra = block % CORES;
    unsigned first = s->base + s->core * (block / CORES) + (s->core < extra ? s->core : extra);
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
            s->base += block;
        }
    }
}

/* The NN subtracts 128 at the input. Its signed 48-bit bias includes the
 * compensation. The sum fits even with 2048 terms and INT32_MIN. */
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

static int lower(const struct npu_linear *l, uint32_t d[48], uint8_t *coeff,
                 uint32_t capacity, uint32_t *bytes, uint32_t cache_start)
{
    if (!valid(l) || !d || !coeff || !bytes) return 0;
    unsigned scale = 0;
    if (l->rows == ROWS) {
        float product = l->input_scale * l->weight_scale[0];
        scale = scale_bits(product / l->output_scale);
        if (!scale) return 0;
    }
    unsigned inputs = l->inputs, outputs = l->outputs, kernels = kernels_per_block(l);
    unsigned params = aligned_bytes(10 * outputs), stream = 2 + padded(inputs) * assigned(outputs, 0);
    if (capacity < LINE + params) return 0;
    unsigned bound = LINE + CORES * aligned_bytes((stream * 12 + 12 + 7) / 8) + params;
    if (capacity > bound) capacity = bound;
    memset(coeff, 0, capacity);
    coeff[0] = 1 << 4; /* Byte coefficients, no run-length table */
    unsigned count[9] = {0}, index[8] = {0};
    count[0] = (padded(inputs) - inputs) * outputs;
    for (unsigned core = 0; core < CORES; ++core) {
        unsigned n = assigned(outputs, core);
        count[npu_coeff_length(n)]++;
        count[npu_coeff_length(n >> 8)]++;
    }
    for (unsigned i = 0; i < inputs * outputs; i++) count[npu_coeff_length(l->weights[i])]++;
    npu_coeff_map(count, index, 0, coeff);

    unsigned pos = LINE;
    for (unsigned core = 0; core < CORES; core++) {
        unsigned per_core = assigned(outputs, core);
        uint8_t data[2] = {per_core, per_core >> 8};
        struct kernel_stream s = {core, inputs, outputs, kernels, .src=l->weights};
        const struct npu_coeff_groups groups = {interleave, &s};
        unsigned bits = npu_coeff_encode(data, 2 + padded(inputs) * per_core, index, 0,
                                         &groups, coeff + pos, capacity - pos);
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
    unsigned stride = l->rows * 2;
    memset(d, 0, 48 * sizeof *d);
    d[0] = (7u << 29) | (kernels << 20) | (inputs << 6) | (1u << 2) | 2;
    d[1] = (1u << 19) | (l->rows << 6) | 2;
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26);
    d[3] = (1u << 19) | (l->rows << 6) | (1u << 3);
    d[4] = (1u << 25) | ((l->rows == ROWS ? ROWS : 112u) << 18) | (1u << 14) | outputs;
    d[8] = (stride << 16) | (1u << 12) | 4u;
    /* Allow up to three extra lines for a four-line burst. The
     * eight-row graph shares the cache with the transposes. In a
     * larger graph, place the cache just above the caller's low ring. */
    unsigned cache = (*bytes + 3 * LINE + 255u) & ~255u;
    if (l->rows == ROWS) {
        unsigned scratch = npu_transpose_scratch(outputs, ROWS);
        d[11] = 96 * 1024 + inputs * stride;
        d[12] = d[11] + (cache < scratch ? scratch : cache);
    } else {
        if (cache_start < 96 * 1024 || cache_start > 512 * 1024 - cache) return 0;
        d[11] = cache_start;
        d[12] = cache_start + cache;
    }
    d[15] = (scale & (3u << 28)) | (((scale >> 1) & 63) << 22) | (3u << 20);
    d[16] = (stride << 16) | stride;
    d[17] = ((scale >> 7) << 24) | stride;
    d[18] = (1u << 28) | (1u << 26) | (outputs * stride / LINE);
    d[20] = inputs * stride / LINE;
    d[22] = ((scale >> 15) & 255) << 18;
    d[27] = 0x15000;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = l->rows == ROWS ? 0x7800 : 0x7000; /* Observed dependency modes. */
    d[35] = (1u << 27) - 1;
    return 1;
}

int npu_linear_lower(const struct npu_linear *l, uint32_t d[48],
                     uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t *sram)
{
    if (!l || l->rows != ROWS || !sram || !lower(l, d, coeff, capacity, bytes, 0)) return 0;
    *sram = d[12] + l->outputs * ROWS * 2;
    return 1;
}

int npu_linear_dfp_lower(const struct npu_linear *l, uint32_t d[48],
                         uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t cache_start)
{
    if (!l || l->rows != NPU_LINEAR_DFP_ROWS || cache_start % 256 || cache_start > 512 * 1024)
        return 0;
    return lower(l, d, coeff, capacity, bytes, cache_start);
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
    unsigned inputs = l->inputs, outputs = l->outputs, kernels = kernels_per_block(l);
    unsigned params = aligned_bytes(10 * outputs);
    if (bytes < LINE + params) return 0;
    if (((d[0] >> 6) & 0x3fff) != inputs || (d[4] & 0x3fff) != outputs ||
        ((d[1] >> 6) & 0x1fff) != l->rows) return 0;
    uint32_t first = npu_coeff_multiplier(d);
    float descriptor;
    memcpy(&descriptor, &first, 4);
    if (l->rows == ROWS ? !scale_bits(descriptor) : first != 0) return 0;
    if (coeff[1]) return 0;
    unsigned pos = LINE;
    for (unsigned core = 0; core < CORES; core++) {
        uint8_t data[2];
        unsigned per_core = assigned(outputs, core), stream = 2 + padded(inputs) * per_core;
        struct kernel_stream s = {core, inputs, outputs, kernels, .dst=weights};
        const struct npu_coeff_groups groups = {interleave, &s};
        unsigned bits;
        memcpy(&bits, coeff + 28 + 4 * core, 4);
        if (bits > stream * 12 + 12) return 0;
        unsigned size = aligned_bytes((bits + 7) / 8);
        if (size > bytes - pos ||
            !npu_coeff_decode(coeff + pos, bits, coeff, &groups, data, stream) ||
            (data[0] | (unsigned)data[1] << 8) != per_core) return 0;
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
        for (unsigned r = 0; r < l->rows; r++) {
            int64_t acc = l->bias[o];
            for (unsigned k = 0; k < inputs; k++)
                acc += input[k * l->rows + r] * l->weights[o * inputs + k];
            int64_t y = npu_rescale(acc, scale);
            output[o * l->rows + r] = y < INT16_MIN ? INT16_MIN : y > INT16_MAX ? INT16_MAX : (int16_t)y;
        }
    }
    return 1;
}
