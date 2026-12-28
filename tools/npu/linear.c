/* The NN treats the transposed matrix as a one-pixel-high image with
 * one channel per feature. Its 1x1 kernels are the rows of the weight matrix. */
#include "linear.h"
#include "coeff.h"
#include <string.h>

enum {
    CORES = 8, SUPERBLOCKS = 2, GROUP = 9, LINE = 64,
    INPUTS = NPU_LINEAR_FEATURES, OUTPUTS = NPU_LINEAR_FEATURES, ROWS = NPU_LINEAR_ROWS,
    PADDED = (INPUTS + GROUP - 1) / GROUP * GROUP,
    KERNELS = OUTPUTS / CORES / SUPERBLOCKS,
    STREAM = 2 + PADDED * KERNELS * SUPERBLOCKS,
    PARAMS = (10 * OUTPUTS + LINE - 1) / LINE * LINE,
};

/* Each symbol has up to five prefix and seven payload bits. Two pairs
 * of prefixes drain the pipeline. Each stream fills whole 64-byte lines. */
_Static_assert(LINE + CORES * ((STREAM * 12 + 12 + LINE * 8 - 1) / (LINE * 8)) * LINE +
               PARAMS == NPU_LINEAR_COEFF_MAX, "projection coefficient bound");

static int shape(const struct npu_linear *l)
{
    return l && l->rows == ROWS && l->inputs == INPUTS && l->outputs == OUTPUTS;
}

static int valid(const struct npu_linear *l)
{
    return shape(l) && l->weights && l->bias && l->weight_scale &&
           l->input_scale > 0 && __builtin_isfinite(l->input_scale) &&
           l->output_scale > 0 && __builtin_isfinite(l->output_scale);
}

static uint32_t multiplier(const struct npu_linear *l, unsigned o)
{
    /* Per-channel products use both binary32 significands before rounding. */
    double m = (double)l->input_scale * l->weight_scale[o] / l->output_scale;
    if (!(m > 0 && m < 2)) return 0;
    float scale = (float)m;
    if (!__builtin_isnormal(scale) || scale >= 2) return 0;
    uint32_t bits;
    memcpy(&bits, &scale, 4);
    return bits;
}

/* Each core handles consecutive outputs in a superblock. Within the core,
 * store the first nine taps of every kernel, then the next nine, and so on. */
static void interleave(unsigned core, uint8_t stream[STREAM], const int8_t *src, int8_t *dst)
{
    unsigned at = 2;
    for (unsigned block = 0; block < SUPERBLOCKS; block++) {
        unsigned first = (block * CORES + core) * KERNELS;
        for (unsigned k = 0; k < INPUTS; k += GROUP) {
            unsigned n = INPUTS - k < GROUP ? INPUTS - k : GROUP;
            for (unsigned j = 0; j < KERNELS; j++, at += GROUP) {
                unsigned pos = (first + j) * INPUTS + k;
                if (src) memcpy(stream + at, src + pos, n);
                else memcpy(dst + pos, stream + at, n);
            }
        }
    }
}

/* The NN subtracts 128 at the input. Its signed 48-bit bias includes the
 * compensation. Even INT32_MIN plus all 176 worst-case terms fits. */
static int64_t correction(const int8_t *w)
{
    int sum = 0;
    for (unsigned k = 0; k < INPUTS; k++) sum += w[k];
    return 128 * sum;
}

static unsigned stream_bytes(unsigned bits)
{
    return (bits + LINE * 8 - 1) / (LINE * 8) * LINE;
}

int npu_linear_lower(const struct npu_linear *l, uint32_t d[48],
                     uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t *sram)
{
    if (!valid(l) || !d || !coeff || !bytes || !sram || capacity < LINE + PARAMS) return 0;
    if (capacity > NPU_LINEAR_COEFF_MAX) capacity = NPU_LINEAR_COEFF_MAX;
    memset(coeff, 0, capacity);
    coeff[0] = 1 << 4; /* Byte coefficients, no run-length table */
    unsigned count[9] = {0}, index[8] = {0};
    count[0] = CORES + (PADDED - INPUTS) * OUTPUTS;
    count[npu_coeff_length(KERNELS * SUPERBLOCKS)] += CORES;
    for (unsigned i = 0; i < INPUTS * OUTPUTS; i++) count[npu_coeff_length(l->weights[i])]++;
    npu_coeff_map(count, index, coeff);

    unsigned pos = LINE;
    uint8_t data[STREAM] = {KERNELS * SUPERBLOCKS};
    for (unsigned core = 0; core < CORES; core++) {
        interleave(core, data, l->weights, NULL);
        unsigned bits = npu_coeff_encode(data, STREAM, index, 0, coeff + pos, capacity - pos);
        if (!bits || stream_bytes(bits) + PARAMS > capacity - pos) return 0;
        memcpy(coeff + 28 + 4 * core, &bits, 4);
        pos += stream_bytes(bits);
    }
    for (unsigned o = 0; o < OUTPUTS; o++) {
        uint8_t *p = coeff + pos + 10 * o;
        int64_t b = l->bias[o] + correction(l->weights + o * INPUTS);
        uint32_t scale = multiplier(l, o);
        if (!scale) return 0;
        memcpy(p, &b, 6);
        memcpy(p + 6, &scale, 4);
    }
    *bytes = pos + PARAMS;

    /* The first multiplier also supplies the descriptor's split scale.
     * INT16 depth strides count bytes. Both tensor rings count cache lines. */
    unsigned scale = multiplier(l, 0), stride = ROWS * 2;
    memset(d, 0, 48 * sizeof *d);
    d[0] = (7u << 29) | (KERNELS << 20) | (INPUTS << 6) | (1u << 2) | 2;
    d[1] = (1u << 19) | (ROWS << 6) | 2;
    d[2] = ((scale >> 23) << 27) | ((scale & 1) << 26);
    d[3] = (1u << 19) | (ROWS << 6) | (1u << 3);
    d[4] = (1u << 25) | (ROWS << 18) | (1u << 14) | OUTPUTS;
    d[8] = (stride << 16) | (1u << 12) | 4u;
    /* Leave the first 96 KiB reserved. Put the kernel cache between the
     * two rings. The cache allowance inferred from the query, key and
     * digit projections is the maximum slack in a four-line burst. */
    d[11] = 96 * 1024 + INPUTS * stride;
    d[12] = d[11] + ((*bytes + 3 * LINE + 255u) & ~255u);
    *sram = d[12] + OUTPUTS * stride;
    d[15] = (scale & (3u << 28)) | (((scale >> 1) & 63) << 22) | (3u << 20);
    d[16] = (stride << 16) | stride;
    d[17] = ((scale >> 7) << 24) | stride;
    d[18] = (1u << 28) | (1u << 26) | (OUTPUTS * stride / LINE);
    d[20] = INPUTS * stride / LINE;
    d[22] = ((scale >> 15) & 255) << 18;
    d[27] = 0x15000;
    d[29] = 0x7f800000;
    d[30] = 0xff800000;
    d[31] = 0x7800; /* INT16 per-channel mode */
    d[35] = (1u << 27) - 1;
    return 1;
}

int npu_linear_decode(const uint32_t d[48], const uint8_t *coeff, uint32_t bytes,
                      struct npu_linear *l, int8_t *weights, int32_t *bias, float *ws)
{
    if (!shape(l) || !d || !coeff || !weights || !bias || !ws || bytes < LINE + PARAMS) return 0;
    if (((d[0] >> 6) & 0x3fff) != INPUTS || (d[4] & 0x3fff) != OUTPUTS ||
        ((d[1] >> 6) & 0x1fff) != ROWS) return 0;
    uint32_t map;
    memcpy(&map, coeff + 20, 4);
    unsigned pos = LINE;
    for (unsigned core = 0; core < CORES; core++) {
        uint8_t data[STREAM];
        unsigned bits;
        memcpy(&bits, coeff + 28 + 4 * core, 4);
        if (bits > STREAM * 12 + 12 || stream_bytes(bits) > bytes - pos ||
            !npu_coeff_decode(coeff + pos, bits, map, 0, data, STREAM)) return 0;
        interleave(core, data, NULL, weights);
        pos += stream_bytes(bits);
    }
    if (bytes - pos != PARAMS) return 0;
    for (unsigned o = 0; o < OUTPUTS; o++) {
        const uint8_t *p = coeff + pos + 10 * o;
        int64_t b = 0;
        memcpy(&b, p, 6);
        if (b & (INT64_C(1) << 47)) b -= INT64_C(1) << 48;
        b -= correction(weights + o * INPUTS);
        if (b < INT32_MIN || b > INT32_MAX) return 0;
        bias[o] = (int32_t)b;
        memcpy(ws + o, p + 6, 4);
    }
    l->weights = weights;
    l->bias = bias;
    l->weight_scale = ws;
    l->input_scale = l->output_scale = 1;
    return 1;
}

int npu_linear_run(const struct npu_linear *l, const int16_t *input, int16_t *output)
{
    if (!valid(l) || !input || !output) return 0;
    for (unsigned o = 0; o < OUTPUTS; o++) {
        uint32_t scale = multiplier(l, o);
        if (!scale) return 0;
        for (unsigned r = 0; r < ROWS; r++) {
            int64_t acc = l->bias[o];
            for (unsigned k = 0; k < INPUTS; k++)
                acc += input[k * ROWS + r] * l->weights[o * INPUTS + k];
            int64_t y = npu_rescale(acc, scale);
            output[o * ROWS + r] = y < INT16_MIN ? INT16_MIN : y > INT16_MAX ? INT16_MAX : (int16_t)y;
        }
    }
    return 1;
}
