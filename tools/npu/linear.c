/* The NN treats the transposed matrix as an image with
 * one channel per feature. Its 1x1 kernels are the rows of the weight matrix. */
#include "linear.h"
#include "coeff.h"
#include "transpose.h"
#include <float.h>
#include <string.h>

enum { CORES = 8, GROUP = NPU_COEFF_GROUP, LINE = 64 };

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
    return l->rows && l->rows <= 8191 && l->inputs && l->inputs <= NPU_LINEAR_FEATURES &&
           l->outputs && l->outputs <= NPU_LINEAR_FEATURES &&
           l->inputs * l->outputs <= NPU_LINEAR_WEIGHTS;
}

static int encoder_shape(const struct npu_linear *l)
{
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
 * descriptor normally rounds the product first. At the range boundary
 * keep the legal channel multiplier if that extra rounding overflows. */
static uint32_t multiplier(const struct npu_linear *l, unsigned o)
{
    double product = (double)l->input_scale * l->weight_scale[o];
    return scale_bits(product / l->output_scale);
}

/* Each core processes a group of output kernels per superblock. The
 * last group can be short. Count positions per channel before folding. */
static unsigned kernels_per_block(const struct npu_linear *l)
{
    /* A 64-position INT8-weight tile needs two accumulator lines per
     * kernel. At 64 positions and 257 outputs the SDK simulator rejects
     * 17 kernels per core. Narrow tiles use the six-ninths occupancy
     * limit (Mesa etnaviv_ml_nn_v8.c). Keep the wide-tile schedule. */
    unsigned per_core = (l->outputs + CORES - 1) / CORES;
    const unsigned limit = l->rows > 64 ? 6 : l->rows > 32 ? 16 : 32 * 6 / 9;
    unsigned blocks = (per_core + limit - 1) / limit;
    return (per_core + blocks - 1) / blocks;
}

/* The NN subtracts 128 at the input. Its signed 48-bit bias includes the
 * compensation. The sum fits even with 8191 terms and INT32_MIN. */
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

/* Pair the final symbol with a literal zero if needed. At most 12 bits
 * per byte and two trailing prefix pairs drain the coefficient decoder. */
static unsigned stream_bits(unsigned n)
{
    return (n + (n & 1)) * 12 + 12;
}

unsigned npu_linear_block(const struct npu_linear *l, unsigned *rows)
{
    /* Keep half the window available for coefficients on large images.
     * Round both rings up to bursts. Each strip uses one spatial tile
     * and reuses the first strip's bank layout even on a short tail. */
    unsigned limit = (NPU_LINEAR_COEFF_MAX / 2 - 2 * 255) / (2 * (l->inputs + l->outputs));
    if (limit > 64) limit = 64;
    *rows = l->rows < limit ? l->rows : limit;
    unsigned room = NPU_LINEAR_COEFF_MAX - npu_transpose_ring(*rows, l->inputs)
                                         - npu_transpose_ring(l->outputs, *rows);
    /* At most twelve bits per padded tap and ten parameter bytes per
     * output. Each core also needs its count, a possible final zero,
     * the two drain pairs and line alignment. Reserve the header,
     * parameter alignment and three trailing lines of a burst. */
    unsigned overhead = CORES * (6 + LINE - 1) + 5 * LINE;
    unsigned block = (room - overhead) / (10 + (3 * padded(l->inputs) + 1) / 2);
    unsigned banks = (l->outputs + block - 1) / block;
    return (l->outputs + banks - 1) / banks;
}

/* All banks write the same output ring. The descriptor's kernel count
 * stays local to the bank. Only the packed pitches change on a short strip. */
void npu_linear_extent(uint32_t d[48], unsigned rows, unsigned outputs)
{
    unsigned height = d[4] >> 25, inputs = (d[0] >> 6) & 0x3fff;
    unsigned width = rows / height, stride = rows * 2, row = width * 2;
    d[1] = (height << 19) | (width << 6) | 2;
    d[3] = (height << 19) | (width << 6) | (1u << 3);
    d[4] = (height << 25) | ((width < 112 ? width : 112u) << 18) | (1u << 14) | (d[4] & 0x3fff);
    d[8] = (stride << 16) | (1u << 12) | 4u;
    d[16] = (stride << 16) | row;
    d[17] = (d[17] & 0xff000000) | row;
    d[18] = (1u << 28) | (1u << 26) | (npu_transpose_ring(outputs, rows) / LINE);
    d[20] = npu_transpose_ring(rows, inputs) / LINE;
}

static int lower(const struct npu_linear *l, uint32_t d[48], uint8_t *coeff,
                 uint32_t capacity, uint32_t *bytes, uint32_t cache_start,
                 enum npu_encoder_layout layout)
{
    if (!valid(l) || !d || !coeff || !bytes) return 0;
    unsigned scale = 0;
    if (!cache_start) {
        float product = l->input_scale * l->weight_scale[0];
        scale = scale_bits(product / l->output_scale);
        if (!scale) scale = multiplier(l, 0);
    }
    unsigned inputs = l->inputs, outputs = l->outputs, kernels = kernels_per_block(l);
    unsigned cores = outputs < CORES ? outputs : CORES;
    unsigned params = aligned_bytes(10 * outputs), stream = 2 + padded(inputs) * assigned(outputs, 0);
    /* A projection holds the weight cache between the input and
     * output rings. Reserve the three trailing lines of a burst before
     * writing any stream. Both rings occupy whole 256-byte bursts. */
    if (!cache_start) {
        unsigned rings = npu_transpose_ring(l->rows, inputs) + npu_transpose_ring(outputs, l->rows);
        if (rings + 3 * LINE > NPU_LINEAR_COEFF_MAX) return 0;
        unsigned room = NPU_LINEAR_COEFF_MAX - rings - 3 * LINE;
        if (capacity > room) capacity = room;
    }
    if (capacity < LINE + params) return 0;
    unsigned bound = LINE + cores * aligned_bytes((stream_bits(stream) + 7) / 8) + params;
    if (capacity > bound) capacity = bound;
    memset(coeff, 0, capacity);
    coeff[0] = 1 << 4; /* Byte coefficients, no run-length table */
    unsigned count[9] = {0}, index[8] = {0};
    count[0] = (padded(inputs) - inputs) * outputs;
    for (unsigned core = 0; core < cores; ++core) {
        unsigned n = assigned(outputs, core);
        count[0] += (padded(inputs) * n) & 1;
        count[npu_coeff_length(n)]++;
        count[npu_coeff_length(n >> 8)]++;
    }
    for (unsigned i = 0; i < inputs * outputs; i++) count[npu_coeff_length(l->weights[i])]++;
    npu_coeff_map(count, index, 0, coeff);

    unsigned pos = LINE;
    for (unsigned core = 0; core < cores; core++) {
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
    /* A 1x1 pass has no spatial neighbours. Fold 128 positions into two
     * 64-wide rows to fit one tile instead of a 112-wide tile and a tail.
     * Only row strides change. A channel is still one contiguous plane. */
    unsigned height = cache_start && layout == NPU_ENCODER_NATIVE ? 2 : 1;
    memset(d, 0, 48 * sizeof *d);
    d[0] = (7u << 29) | (kernels << 20) | (inputs << 6) | (1u << 2) | 2;
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26);
    d[4] = (height << 25) | outputs;
    /* Allow up to three extra lines for a four-line burst. The
     * standalone graph shares the cache with the transposes. In a
     * larger graph, place the cache just above the caller's low ring. */
    unsigned cache = (*bytes + 3 * LINE + 255u) & ~255u;
    if (!cache_start) {
        unsigned scratch = npu_transpose_scratch(outputs, l->rows);
        d[11] = 96 * 1024 + npu_transpose_ring(l->rows, inputs);
        d[12] = d[11] + (cache < scratch ? scratch : cache);
    } else {
        if (cache_start < 96 * 1024 || cache_start > 512 * 1024 - cache) return 0;
        d[11] = cache_start;
        d[12] = cache_start + cache;
    }
    d[15] = (scale & (3u << 28)) | (((scale >> 1) & 63) << 22) | (3u << 20);
    d[17] = (scale >> 7) << 24;
    npu_linear_extent(d, l->rows, outputs);
    d[22] = ((scale >> 15) & 255) << 18;
    d[27] = 0x15000;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = cache_start ? 0x7000 : 0x7800; /* Observed dependency modes. */
    d[35] = (1u << 27) - 1;
    return 1;
}

int npu_linear_lower(const struct npu_linear *l, uint32_t d[48],
                     uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t *sram)
{
    if (!l || !sram || !npu_transpose_tiles(l->rows, l->inputs, NPU_TRANSPOSE_SCRATCH) ||
        !lower(l, d, coeff, capacity, bytes, 0, NPU_ENCODER_NATIVE)) return 0;
    *sram = d[12] + npu_transpose_ring(l->outputs, l->rows);
    if (*sram > 512 * 1024) return 0;
    return 1;
}

int npu_linear_dfp_lower(const struct npu_linear *l, uint32_t d[48],
                         uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t cache_start,
                         enum npu_encoder_layout layout)
{
    if ((unsigned)layout > NPU_ENCODER_REFERENCE) return 0;
    if (!l || !encoder_shape(l) || !cache_start || cache_start % 256 || cache_start > 512 * 1024)
        return 0;
    return lower(l, d, coeff, capacity, bytes, cache_start, layout);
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
        actual = (product > FLT_MAX ? 0 : (float)product) / l->output_scale;
        if (!scale_bits(actual)) actual = m;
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
    unsigned cores = outputs < CORES ? outputs : CORES;
    unsigned params = aligned_bytes(10 * outputs);
    if (bytes < LINE + params) return 0;
    if (((d[0] >> 6) & 0x3fff) != inputs || (d[4] & 0x3fff) != outputs) return 0;
    unsigned width = (d[1] >> 6) & 8191, height = d[1] >> 19;
    if (!(width == l->rows && height == 1) &&
        !(width == 64 && height == 2 && encoder_shape(l))) return 0;
    uint32_t first = npu_coeff_multiplier(d);
    float descriptor;
    memcpy(&descriptor, &first, 4);
    if (first ? !scale_bits(descriptor) : !encoder_shape(l)) return 0;
    if (coeff[1]) return 0;
    unsigned pos = LINE;
    for (unsigned core = 0; core < cores; core++) {
        uint8_t data[2];
        unsigned per_core = assigned(outputs, core), stream = 2 + padded(inputs) * per_core;
        struct kernel_stream s = {core, inputs, outputs, kernels, .dst=weights};
        const struct npu_coeff_groups groups = {interleave, &s};
        unsigned bits;
        memcpy(&bits, coeff + 28 + 4 * core, 4);
        if (bits > stream_bits(stream)) return 0;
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
