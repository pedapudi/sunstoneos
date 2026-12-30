#include "encoding.h"
#include "coeff.h"
#include "legacy.h"
#include "attn.h"
#include "transpose.h"
#include "heads.h"
#include "sp.h"
#include "silu.h"
#include "activation.h"
#include "deep.h"
#include "glu.h"
#include "layernorm.h"
#include "nbg_matmul.h"
#include "nbg_pointwise.h"
#include "matmul.h"
#include "shader.h"
#include "division.h"
#include "pad.h"
#include "requantize.h"
#include "resize.h"
#include "gather.h"
#include "relative.h"
#include "softmax.h"
#include "nbg_model.h"
#include <string.h>

struct run {
    struct nbg_model model;
    struct nbg_tensor x[8], y[4];
    struct npu_decode_workspace *work;
    struct npu_buffer canonical;
    const uint8_t *input;
    uint8_t *output;
};

static int tensors(const struct nbg_model *m, enum nbg_section_id id,
                   struct nbg_tensor *t, unsigned count, size_t bytes)
{
    for (unsigned i = 0; i < count; ++i) {
        if (!nbg_model_tensor(m, id, i, t + i) || t[i].logical_bytes > bytes) return 0;
        bytes -= t[i].logical_bytes;
    }
    return !bytes;
}

/* Rebuild the complete graph before evaluation. This checks table contents,
 * instructions and state that a valid CRC cannot identify. Only after a match
 * can we use the aligned descriptors and tables in the regenerated graph. */
static int matches(const struct run *r, size_t bytes)
{
    return bytes == r->model.bytes && !memcmp(r->canonical.words, r->model.data, bytes);
}

static const uint32_t *words(const struct run *r, enum nbg_section_id id)
{
    return r->canonical.words + r->model.sections[id].offset / 4;
}

static int decode_projection(const void *context, unsigned step, unsigned bank, struct npu_linear *part)
{
    const struct run *r = context;
    struct npu_decode_workspace *w = r->work;
    struct nbg_span desc, coeff;
    uint32_t d[48];
    if (!nbg_model_section(&r->model, NBG_NN, &desc) || step >= desc.bytes / sizeof d ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, bank, &coeff)) return 0;
    memcpy(d, desc.data + step * sizeof d, sizeof d);
    return npu_linear_decode(d, coeff.data, coeff.bytes, part, w->weights, w->bias, w->scales);
}

static int projection(const struct run *r)
{
    struct npu_decode_workspace *w = r->work;
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct npu_linear l = {.rows=x->sizes[1],.inputs=x->sizes[0],.outputs=y->sizes[0]};
    int fixed = x->quantization == 1;
    uint32_t xs = x->scale_bits, ys = y->scale_bits;
    if (fixed) {
        if (x->fixed_position < -127 || x->fixed_position > 126 ||
            y->fixed_position < -127 || y->fixed_position > 126) return 0;
        xs = (127u - x->fixed_position) << 23;
        ys = (127u - y->fixed_position) << 23;
    }
    memcpy(&l.input_scale, &xs, 4);
    memcpy(&l.output_scale, &ys, 4);
    if (!matches(r, npu_reencode_projection(r->canonical, &l, fixed, decode_projection, r))) return 0;
    const uint32_t *nn = words(r, NBG_NN);
    unsigned banks = r->model.sections[NBG_COEFF_TABLE].bytes / 8;
    unsigned rows = nn[17] / 2, first = 0;
    for (unsigned base = 0; base < l.rows; ) {
        /* The destination pitch of the first load gives the strip height. */
        unsigned n = nn[17] / 2;
        unsigned scratch = npu_projection_window(n, l.inputs, l.outputs);
        unsigned loads = npu_transpose_tiles(n, l.inputs, scratch);
        int16_t *input = w->rings, *output = input + n * l.inputs;
        if (!npu_transpose_run(nn, r->input + 2*base*l.inputs, input)) return 0;
        if (!base) first = loads;
        nn += 48 * loads;
        for (unsigned i = 0, at = 0; i < banks; ++i, nn += 48) {
            struct npu_linear part = l;
            /* The short strip reuses the first strip's kernel grouping.
             * With one bank the rebuild has already decoded it. */
            part.rows = rows;
            part.outputs = nn[4] & 0x3fff;
            if (banks > 1 && !decode_projection(r, first+i, i, &part)) return 0;
            part.weights = w->weights;
            part.bias = w->bias;
            part.weight_scale = w->scales;
            part.rows = n;
            if (!npu_linear_run(&part, input, output + at*n)) return 0;
            at += part.outputs;
        }
        if (!npu_transpose_run(nn, output, r->output + 2*base*l.outputs)) return 0;
        nn += 48 * npu_transpose_stores(l.outputs, n);
        base += n;
    }
    return 1;
}

static int decode_bank(const void *context, unsigned i, struct npu_conv *c)
{
    const struct run *r = context;
    struct nbg_span desc, coeff;
    struct npu_conv_bank *bank = r->work->conv;
    uint32_t d[48];
    if (!nbg_model_section(&r->model, NBG_NN, &desc) || i >= desc.bytes / sizeof d ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, i, &coeff)) return 0;
    memcpy(d, desc.data + i * sizeof d, sizeof d);
    return npu_conv_max_pool(d) == (int)c->max_pool &&
           npu_conv_unpack(d, coeff.data, coeff.bytes, c, bank->weights, sizeof bank->weights,
                           bank->bias, c->channel_scale ? bank->scales : NULL);
}

static struct npu_conv conv_shape(const struct nbg_tensor *x, const struct nbg_tensor *y, int flat)
{
    return (struct npu_conv){.width=flat ? 1 : x->sizes[0], .height=flat ? 1 : x->sizes[1],
                             .inputs=flat ? x->logical_bytes : x->sizes[2],
                             .outputs=flat ? y->sizes[0] : y->sizes[2],
                             .input_zero=x->zero_point, .output_zero=y->zero_point,
                             .accumulator=y->format == 5, .weight_scale=1};
}

static int banked(const struct run *r, struct nbg_span desc)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    uint32_t d[48];
    memcpy(d, desc.data, sizeof d);
    int flat = y->dimensions == 2;
    struct npu_conv c = conv_shape(x, y, flat);
    c.input_scale = c.output_scale = 1;
    if (x->format == 3) c.channel_scale = r->work->conv->scales;
    c.max_pool = npu_conv_max_pool(d);
    npu_conv_geometry(&c, d);
    if (!matches(r, npu_conv_banks(r->canonical, &c, x->scale_bits, y->scale_bits,
                                   flat ? x->sizes : NULL, decode_bank, r))) return 0;
    unsigned plane = npu_conv_width(&c) * npu_conv_height(&c) * (c.accumulator ? 2 : 1);
    const uint32_t *nn = words(r, NBG_NN);
    const uint32_t *patch = words(r, NBG_PATCH);
    unsigned written = 0;
    for (unsigned i = 0; i < desc.bytes / sizeof d; ++i) {
        c.outputs = nn[48*i + 4] & 16383;
        unsigned offset = patch[7*(3 + 4*i) + 4];
        unsigned bytes = c.outputs * plane;
        if (offset != written || bytes > y->logical_bytes - written ||
            !decode_bank(r, i, &c) || !npu_conv_run(&c, r->input, r->output + offset)) return 0;
        written += bytes;
    }
    return written == y->logical_bytes;
}

static struct npu_affine affine(const struct nbg_tensor *t)
{
    struct npu_affine q = {.zero = t->zero_point};
    memcpy(&q.scale, &t->scale_bits, 4);
    return q;
}

static int convolution(const struct run *r)
{
    struct npu_decode_workspace *w = r->work;
    struct npu_conv c[2];
    uint32_t xs[2], ys[2], d[48];
    unsigned count = r->model.header.output_count;
    struct nbg_span desc;
    if (count != r->model.header.input_count || !nbg_model_section(&r->model, NBG_NN, &desc)) return 0;
    if (count == 1 && desc.bytes == sizeof d && !r->model.sections[NBG_COEFF_TABLE].bytes) {
        struct npu_pool2d p;
        memcpy(d, desc.data, sizeof d);
        return npu_decode_maxpool_bytes(d, &p) &&
               matches(r, npu_maxpool_bytes(r->canonical, p, affine(r->x))) &&
               npu_pool_evaluate(p, r->input, r->output);
    }
    if (count == 1 && desc.bytes >= 2 * sizeof d && r->model.header.layer_count == 1)
        return banked(r, desc);
    /* With one external pair and two kernels, the intermediate stays in
     * SRAM. Each decoded multiplier already includes its scale. */
    int chain = count == 1 && desc.bytes == 2 * sizeof d;
    unsigned kernels = chain ? 2 : count;
    int flat = !chain && count == 1 && r->y->dimensions == 2;
    if (desc.bytes != kernels * sizeof d) return 0;
    struct nbg_tensor hidden = {.scale_bits=0x3f800000};
    if (chain) {
        memcpy(d, desc.data, sizeof d);
        hidden.sizes[0] = (r->x->sizes[0] + 1) / 2;
        hidden.sizes[1] = (r->x->sizes[1] + 1) / 2;
        hidden.sizes[2] = d[4] & 0x3fff;
    }
    for (unsigned i = 0; i < kernels; ++i) {
        const struct nbg_tensor *x = r->x + i, *y = r->y + i;
        if (chain) {
            x = i ? &hidden : r->x;
            y = i ? r->y : &hidden;
        }
        struct nbg_span coeff;
        if (!nbg_model_table(&r->model, NBG_COEFF_TABLE, i, &coeff)) return 0;
        c[i] = conv_shape(x, y, flat);
        xs[i] = x->scale_bits;
        ys[i] = y->scale_bits;
        memcpy(&c[i].input_scale, xs + i, 4);
        memcpy(&c[i].output_scale, ys + i, 4);
        memcpy(d, desc.data + i * sizeof d, sizeof d);
        if (!chain) {
            if (d[22] & (1u << 17)) c[i].groups = c[i].inputs;
            npu_conv_geometry(c + i, d);
        }
        struct npu_conv_bank *bank = w->conv + i;
        int single = kernels == 1 && x->format == 2;
        if (!npu_conv_unpack(d, coeff.data, coeff.bytes, c + i,
                             single ? w->single.weights : bank->weights,
                             single ? sizeof w->single.weights : sizeof bank->weights,
                             single ? w->single.bias : bank->bias, x->format == 3 ? bank->scales : NULL)) return 0;
    }
    if (chain) {
        /* Reuse the canonical buffer for the SRAM tensor after verification.
         * Saturation at output code zero implements both ReLUs. */
        uint8_t *mid = (uint8_t *)w->canonical;
        if (!matches(r, npu_reencode_subsample2(r->canonical, c, xs[0], ys[1]))) return 0;
        c[0].stride = c[1].stride = 2;
        c[0].pads = c[1].pads = (struct npu_conv_pads){1,1,1,1};
        return c[1].width * c[1].height * c[1].inputs <= sizeof w->canonical &&
               npu_conv_run(c, r->input, mid) && npu_conv_run(c + 1, mid, r->output);
    }
    size_t bytes = count == 1 ? npu_reencode_conv(r->canonical, c, xs[0], ys[0], flat ? r->x->sizes : NULL) :
                                npu_reencode_dual(r->canonical, c, xs, ys);
    return matches(r, bytes) && npu_conv_run(c, r->input, r->output) &&
           (count == 1 || npu_conv_run(c + 1, r->input + r->x[0].logical_bytes,
                                       r->output + r->y[0].logical_bytes));
}

static int matmul(const struct run *r)
{
    const struct nbg_tensor *a = r->x, *b = a + 1, *y = r->y;
    struct nbg_span nn;
    if (!nbg_model_section(&r->model, NBG_NN, &nn) || nn.bytes < 192) return 0;
    int relu = nn.data[2 * 4 + 3] & 1; /* Word 2, bit 24. */
    if (!matches(r, npu_matmul(r->canonical, a->dimensions, a->sizes, b->dimensions, b->sizes,
                               a->fixed_position, b->fixed_position, y->fixed_position, relu))) return 0;
    /* The exact canonical comparison above validates the encoded offsets. */
    for (unsigned i = 0; i < r->model.header.operation_count - 1; ++i) {
        const uint32_t *patch = words(r, NBG_PATCH) + 7 * (2 + 4 * i);
        if (!npu_matmul_run(words(r, NBG_NN) + i * 48, r->input + patch[4],
                            r->input + a->logical_bytes + patch[11], r->output + patch[18])) return 0;
    }
    return 1;
}

/* The first multiplier's binary32 exponent is split over three words.
 * Read only their high bytes so an unaligned graph is safe to decode. */
static int attention_shift(const uint8_t *nn, unsigned index)
{
    const uint8_t *top = nn + 192 * index + 3;
    int exponent = (top[2*4] >> 3) | ((top[15*4] >> 4) & 3) << 5 | ((top[27*4] >> 6) & 1) << 7;
    return exponent - 127;
}

static int attention(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct npu_attention f = {
        .q=x[0].fixed_position,.k=x[1].fixed_position,.position=x[2].fixed_position,
        .v=x[4].fixed_position,.context=x[5].fixed_position,.previous_sum=x[7].fixed_position,
        .maximum=y[0].fixed_position,.sum=y[1].fixed_position,.output=y[2].fixed_position
    };
    struct nbg_span desc;
    /* Bound port fractions before undoing descriptor shifts. */
    if ((unsigned)f.maximum > 15 || (unsigned)f.v > 16 || (unsigned)f.output > 15 ||
        !nbg_model_section(&r->model, NBG_NN, &desc)) return 0;
    if (desc.bytes == ATTN_NATIVE_NN * 192) f.layout = NPU_ENCODER_NATIVE;
    else if (desc.bytes == ATTN_REFERENCE_NN * 192) f.layout = NPU_ENCODER_REFERENCE;
    else return 0;
    int direct = f.layout == NPU_ENCODER_NATIVE;
    /* The direct sum follows the two batches without a shift copy. */
    unsigned score_index = direct ? 10 : 11;
    const uint8_t *d = desc.data + score_index * 192;
    f.mask = attention_shift(d, 1);
    f.combined = f.mask - attention_shift(d, 2);
    f.content = f.combined - attention_shift(d, 0);
    int second = (d[23*4+3] >> 1) | (d[27*4+3] & 128);
    f.relative = f.combined - (second - 127);
    f.diff = attention_shift(d, 7);
    f.delta = direct ? f.mask + attention_shift(d, 11) : f.maximum + attention_shift(d, 10);
    /* The first weighted product follows one store and subtraction or
     * four pairs of SP loads and subtractions, then two ELU passes. */
    unsigned value_index = score_index + (direct ? 14 : 20);
    d = desc.data + (value_index - 1) * 192;
    f.weight = attention_shift(d, 0);
    f.weighted = f.weight + f.v + attention_shift(d, 1);
    f.prior_delta = attention_shift(d, 5);
    f.gain = attention_shift(d, 7);
    /* The direct product includes the Q15 reciprocal's scale. */
    f.numerator = direct ? f.output - 15 - attention_shift(d, 12) : -attention_shift(d, 20);
    f.history = f.numerator - attention_shift(d, direct ? 10 : 17);
    struct nbg_span program;
    if (!nbg_model_table(&r->model, NBG_PPU_INSTR_TABLE, 0, &program)) return 0;
    f.check_midpoint = program.bytes == SHADER_MASS_CODE_BYTES;
    if (!matches(r, npu_attention(r->canonical, &f))) return 0;

    const uint8_t *input[8] = {r->input};
    for (unsigned i = 1; i < 8; ++i) input[i] = input[i-1] + x[i-1].logical_bytes;
    uint8_t *maximum = r->output, *sum = maximum + y[0].logical_bytes;
    const uint32_t *nn = words(r, NBG_NN);
    int16_t *score = r->work->attention.score, *relative = r->work->attention.relative;
    /* Reuse the query scratch for the history gains and weighted values. */
    int16_t *gain = r->work->attention.scratch, *weighted = gain + 256;
    return attn_scores_run(nn, input[0], input[1], input[2], score, relative, gain) &&
           attn_reduce_evaluate(&f, score, relative, input[3], input[6], score, maximum) &&
           attn_rescale_evaluate(&f, words(r, NBG_COEFF), score, maximum, input[6], score, gain) &&
           attn_weighted_run(nn + 48 * value_index, score, input[4], weighted) &&
           attn_finish_run(&f, weighted, gain, input[5], input[7], sum, sum + y[1].logical_bytes);
}

static int normalize(const struct run *r)
{
    const struct nbg_tensor *x0 = r->x;
    unsigned cols = x0->sizes[0];
    if (x0->format == 1 || x0->format == 2 || x0->format == 3) {
        /* The logical port can have trailing singleton axes or a contiguous
         * row view. Recover the reduction width, then verify the full graph. */
        struct nbg_span span;
        uint32_t word;
        if (!nbg_model_section(&r->model, NBG_NN, &span) || span.bytes < 192) return 0;
        memcpy(&word, span.data + 4, sizeof word);
        cols = word >> 6 & 8191;
        if (!cols) return 0;
        int row = r->y->dimensions == 2 && r->y->sizes[1] == 1 && cols == r->y->sizes[0];
        int half = x0->format == 1, sign = x0->format == 3, codes = r->y->format != 1;
        unsigned stride = (half ? 2 : 1) * cols;
        unsigned rows = x0->logical_bytes / stride;
        struct npu_affine q = half ? (struct npu_affine){0} : affine(x0);
        size_t bytes = npu_encode_softmax(r->canonical, x0->dimensions, x0->sizes,
                                         half ? NULL : &q, sign, cols, row, codes);
        if (!matches(r, bytes)) return 0;
        for (unsigned i = 0; i < rows; ++i)
            if (!softmax_evaluate(words(r, NBG_COEFF), cols, r->input + i * stride,
                                  r->output + i * (codes ? 1 : 2) * cols, q.scale, q.zero, sign, codes)) return 0;
        return 1;
    }
    if (!cols || cols > NPU_LN_MAX_AXIS) return 0;
    unsigned rows = x0->logical_bytes / (2 * cols);
    if (!npu_layernorm_steps(rows, cols)) return 0;
    float *beta = r->work->layernorm, *gamma = beta + cols;
    for (unsigned i = 0; i < 2; ++i) {
        struct nbg_span vector;
        if (!nbg_model_table(&r->model, NBG_DYNA_IO_TABLE, i, &vector) ||
            vector.bytes != cols * sizeof(float)) return 0;
        memcpy(beta + i * cols, vector.data, vector.bytes);
    }
    unsigned x = r->x[0].fixed_position, y = r->y[0].fixed_position;
    return matches(r, npu_layernorm(r->canonical, x0->dimensions, x0->sizes, beta, gamma, x, y)) &&
           npu_layernorm_evaluate(rows, cols, words(r, NBG_COEFF), beta, gamma, r->input, r->output, x, y);
}

static uint16_t code(const uint8_t *p)
{
    uint16_t value;
    memcpy(&value, p, 2);
    return value;
}

static float expression_floor(float x)
{
    /* Larger finite binary32 numbers are already integral. */
    if (x == 0 || __builtin_fabsf(x) >= 0x1p23f) return x;
    return (int)x - (x < (int)x);
}

/* On A733 an arithmetic or comparison source treats a binary32
 * subnormal as signed zero. A selected value still travels unmodified. */
static float arithmetic_operand(float x)
{
    return __builtin_fabsf(x) < 0x1p-126f ? __builtin_copysignf(0.f, x) : x;
}

/* Negative infinity is an additive mask. Do not feed NaN into the
 * integer exponent conversion in shader_expression_exp. */
static int score(float x)
{
    return __builtin_isfinite(x) || x == -__builtin_inff();
}

static int spatial(const struct run *r)
{
    struct nbg_span state, table = {0};
    if (!nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        (state.bytes != SP_STATE_WORDS(0)*4 && state.bytes != SP_STATE_WORDS(1)*4)) return 0;
    /* The last seven uniform packets follow the two or three ports. */
    uint32_t u[28];
    const uint8_t *params = state.data + state.bytes - (7*6+8+74)*4;
    for (unsigned i = 0; i < 7; ++i) memcpy(u+4*i, params+(6*i+1)*4, 16);
    const uint32_t *x = r->x->sizes, *y = r->y->sizes;
    struct npu_spatial s = {x[3],x[2],x[1],x[0],y[2],y[1],y[0],u[20],u[21],u[5],u[4],u[7],u[6],
                            -u[9],-u[8],u[22],u[23]};
    if ((s.mode == SP_FILTER || s.mode == SP_FILTER_BIAS) &&
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &table)) return 0;
    if (!matches(r, npu_spatial(r->canonical, s, table.data, table.bytes))) return 0;

    const uint8_t *weights = table.data ? table.data : r->input + r->x->logical_bytes;
    uint32_t channels = s.c/s.group, kernel = channels*s.kh*s.kw;
    for (uint32_t i = 0; i < r->y->logical_bytes/4; ++i) {
        uint32_t plane = i/s.ow/s.oh, m = plane%s.m, start = plane/(s.m/s.group)*channels;
        float sum = s.mode == SP_MAX ? -__builtin_inff() : 0;
        uint32_t count = 0;
        for (uint32_t c = 0; c < channels; ++c)
            for (uint32_t h = 0; h < s.kh; ++h) {
                uint32_t row = i/s.ow%s.oh*s.sh + h*s.dh - s.top;
                if (row >= s.h) continue;
                for (uint32_t w = 0; w < s.kw; ++w) {
                    uint32_t col = i%s.ow*s.sw + w*s.dw - s.left;
                    if (col >= s.w) continue;
                    float v;
                    memcpy(&v, r->input + 4*(((start+c)*s.h+row)*s.w+col), 4);
                    if (s.mode <= SP_FILTER_BIAS) {
                        float weight;
                        memcpy(&weight, weights + 4*(m*kernel+(c*s.kh+h)*s.kw+w), 4);
                        v = arithmetic_operand(arithmetic_operand(v)*arithmetic_operand(weight));
                    }
                    if (s.mode == SP_MAX) {
                        if (!score(v)) return 0;
                        if (sum < v) sum = v;
                    } else sum = arithmetic_operand(sum + arithmetic_operand(v));
                    count += 1;
                }
            }
        if (s.mode == SP_FILTER_BIAS) {
            float bias;
            memcpy(&bias, weights + 4*(s.m*kernel+m), 4);
            sum = arithmetic_operand(sum + arithmetic_operand(bias));
        }
        if (s.mode == SP_AVG || s.mode == SP_AVG_PAD)
            sum = arithmetic_operand(sum * (1.f / (s.mode == SP_AVG ? count : s.kh*s.kw)));
        /* A filter can overflow to either infinity before a saturating
         * quantizer. Preserve it like the emitted multiply/add sequence. */
        if (s.mode <= SP_FILTER_BIAS ? __builtin_isnan(sum) :
            s.mode != SP_MAX && !__builtin_isfinite(sum)) return 0;
        memcpy(r->output + 4*i, &sum, 4);
    }
    return 1;
}

static int product(const struct run *r, int bias)
{
    const struct nbg_tensor *a = r->x, *b = r->x + 1, *y = r->y;
    if (a->dimensions < 2 || y->dimensions < 2 || r->model.header.input_count > 2) return 0;
    const uint32_t k = a->sizes[0], rows = a->sizes[1], cols = y->sizes[0];
    const uint8_t *weights = NULL;
    uint32_t shape[6] = {cols,k};
    unsigned nb = b->dimensions;
    int shared_b;
    if (r->model.header.input_count == 1) {
        struct nbg_span table;
        if (!nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &table)) return 0;
        weights = table.data;
        shared_b = 4*((uint64_t)k+bias)*cols == table.bytes;
        nb = y->dimensions;
        for (unsigned i = 2; i < nb; ++i) shape[i] = shared_b ? 1 : y->sizes[i];
        uint64_t size = 4;
        for (unsigned i = 0; i < nb; ++i) {
            if (!shape[i] || shape[i] > table.bytes / size) return 0;
            size *= shape[i];
        }
        if (size + (bias ? 4*cols : 0) != table.bytes) return 0;
    } else shared_b = b->logical_bytes == (uint64_t)4*k*cols;
    if (!matches(r, npu_product(r->canonical, a->dimensions, a->sizes, nb,
                                weights ? shape : b->sizes, weights, a->format, bias))) return 0;
    const uint8_t *right = weights ? weights : r->input + a->logical_bytes;
    uint32_t shared_a = a->logical_bytes == 4*rows*k;
    for (uint32_t i = 0; i < y->logical_bytes / 4; ++i) {
        uint32_t batch = i / cols / rows, row = i / cols % rows, col = i % cols;
        uint32_t pos_a = ((shared_a ? 0 : batch) * rows + row)*k;
        uint32_t pos_b = (shared_b ? 0 : batch) * k * cols + col;
        if (a->format != EX_F32) {
            uint32_t sum = 0;
            for (uint32_t j = 0; j < k; ++j) {
                uint32_t x, z;
                memcpy(&x, r->input + 4*(pos_a + j), 4);
                memcpy(&z, right + 4*(pos_b + j*cols), 4);
                sum += x * z;
            }
            memcpy(r->output + 4*i, &sum, 4);
            continue;
        }
        float sum = 0;
        for (uint32_t j = 0; j < k; ++j) {
            float x, z;
            memcpy(&x, r->input + 4*(pos_a + j), 4);
            memcpy(&z, right + 4*(pos_b + j*cols), 4);
            float term = arithmetic_operand(arithmetic_operand(x) * arithmetic_operand(z));
            sum = arithmetic_operand(sum + term);
        }
        if (!__builtin_isfinite(sum)) return 0;
        if (bias) {
            float c;
            memcpy(&c, right + 4*(k*cols + col), 4);
            sum = arithmetic_operand(sum + arithmetic_operand(c));
            if (!score(sum)) return 0;
        }
        memcpy(r->output + 4*i, &sum, 4);
    }
    return 1;
}

static uint16_t bfloat16(float x)
{
    uint32_t bits;
    memcpy(&bits, &x, 4);
    return (bits + 0x7fffu + ((bits >> 16) & 1)) >> 16;
}

static int cast(const struct run *r)
{
    unsigned src = r->x->format, dst = r->y->format;
    const struct nbg_tensor *byte = r->x->quantization ? r->x : r->y;
    struct npu_affine q = affine(byte);
    if (!matches(r, npu_cast(r->canonical, r->x->dimensions, r->x->sizes, src, dst,
                             byte->quantization ? &q : NULL))) return 0;
    unsigned x = nbg_format_bits(src)/8, y = nbg_format_bits(dst)/8;
    for (size_t i = 0; i < r->x->logical_bytes/x; ++i) {
        const uint8_t *in = r->input + i*x;
        uint8_t *out = r->output + i*y;
        float f;
        if (expression_integer(src)) {
            uint64_t n = 0;
            memcpy(&n, in, x);
            if (src == EX_BOOL || dst == EX_BOOL) n = !!n;
            else if (expression_signed(src) && x < 8 && (n >> (8*x-1))) n |= UINT64_MAX << (8*x);
            if (expression_integer(dst)) {
                memcpy(out, &n, y);
                continue;
            }
            f = src == EX_U32 ? (float)(uint32_t)n : (float)(int32_t)n;
        } else if (src == EX_F16) {
            _Float16 h;
            memcpy(&h, in, 2);
            f = h;
        } else if (src == EX_BF16) {
            uint16_t high;
            memcpy(&high, in, 2);
            uint32_t bits = (uint32_t)high << 16;
            if (dst == EX_F32) { /* Pure widening preserves the NaN payload. */
                memcpy(out, &bits, 4);
                continue;
            }
            memcpy(&f, &bits, 4);
        } else memcpy(&f, in, 4);

        if (dst == EX_BOOL) *out = f != 0;
        else if (expression_integer(dst)) {
            /* F2I truncates and saturates at word width. A narrow store
             * keeps the low bits just like integer-to-integer Cast. */
            uint32_t n;
            if (dst == EX_U32) n = !(f > 0) ? 0 : f >= 0x1p32f ? UINT32_MAX : (uint32_t)f;
            else n = __builtin_isnan(f) ? 0 : f >= 0x1p31f ? INT32_MAX :
                     f <= -0x1p31f ? INT32_MIN : (int32_t)f;
            memcpy(out, &n, y);
        } else {
            if (__builtin_isnan(f)) f = __builtin_copysignf(__builtin_nanf(""), f);
            if (dst == EX_F16) {
                _Float16 h = (_Float16)f;
                memcpy(out, &h, 2);
            } else if (dst == EX_BF16) {
                uint16_t high = bfloat16(f);
                memcpy(out, &high, 2);
            } else memcpy(out, &f, 4);
        }
    }
    return 1;
}

/* Logical element i reads (i / stride) % count. The emitter verified
 * the broadcast against every declared axis when rebuilding the graph. */
struct operand { const uint8_t *data; size_t count, stride; };

static const uint8_t *read_element(struct operand a, size_t i, unsigned bytes)
{
    if (a.stride > 1) i /= a.stride;
    else if (i >= a.count) i %= a.count;
    return a.data + i * bytes;
}

static int integer_expression(const struct run *r, const struct operand *source,
                              unsigned inputs, unsigned count, const struct shader_node *nodes)
{
    unsigned format = r->x->format, cell = expression_cell(format);
    unsigned out = expression_cell(r->y->format), bits = 8*cell;
    uint64_t mask = UINT64_MAX >> (64-bits), sign = expression_signed(format) ? UINT64_C(1) << (bits-1) : 0;
    for (size_t j = 0; j < r->y->logical_bytes / out; ++j) {
        uint64_t value[256];
        for (unsigned i = 0; i < inputs; ++i) {
            const uint8_t *p = read_element(source[i], j, cell);
            value[i] = 0;
            memcpy(value+i, p, cell);
            if (format == EX_BOOL) value[i] = !!value[i];
        }
        for (unsigned i = 0; i < count; ++i) {
            struct shader_node n = nodes[i];
            uint64_t x = value[n.a], y = value[n.b], z;
            /* Compare in signed order by flipping the sign bit. Arithmetic
             * wraps in unsigned storage, including negation of INT_MIN. */
            uint64_t a = x ^ sign, b = y ^ sign;
            int64_t sx = (int64_t)(a - sign);
            switch (n.op) {
            case EX_ADD: z = x+y; break;
            case EX_SUB: z = x-y; break;
            case EX_MUL: z = x*y; break;
            case EX_POW:
                if (y & sign) return 0;
                z = 1;
                while (y) {
                    if (y & 1) z *= x;
                    x *= x;
                    y >>= 1;
                }
                break;
            case EX_DIV: case EX_MOD: case EX_FMOD: {
                if (!y) return 0;
                if (!sign) {
                    z = n.op == EX_DIV ? x / y : x % y;
                    break;
                }
                int64_t sy = (int64_t)(b - sign);
                if (n.op == EX_DIV && x == sign && y == mask) return 0;
                if (n.op == EX_DIV) z = sx / sy;
                else {
                    /* INT64_MIN % -1 would overflow the host quotient. */
                    int64_t rem = sy == -1 ? 0 : sx % sy;
                    if (n.op == EX_MOD && rem && ((rem < 0) != (sy < 0))) rem += sy;
                    z = rem;
                }
                break;
            }
            case EX_MIN: z = a < b ? x : y; break;
            case EX_MAX: z = a > b ? x : y; break;
            case EX_NEG: z = -x; break;
            case EX_ABS: z = sign && sx < 0 ? -x : x; break;
            case EX_RELU: z = sign && sx < 0 ? 0 : x; break;
            case EX_SIGN: z = sign ? (uint64_t)((sx > 0) - (sx < 0)) : x != 0; break;
            case EX_GT: z = a > b; break;
            case EX_LT: z = a < b; break;
            case EX_GE: z = a >= b; break;
            case EX_LE: z = a <= b; break;
            case EX_EQ: z = x == y; break;
            case EX_NE: z = x != y; break;
            case EX_WHERE: z = x ? y : value[n.c]; break;
            case EX_MODSHIFT: {
                /* The two normalized significands have 53 bits. Reduce
                 * in chunks of 11 bits so the host never overflows. */
                if (x >> 52 != 1 || y >> 52 != 1) return 0;
                unsigned shift = value[n.c] & 4095;
                z = x % y;
                while (shift) {
                    unsigned k = shift < 11 ? shift : 11;
                    z = (z << k) % y;
                    shift -= k;
                }
                break;
            }
            case EX_AND: z = x & y; break;
            case EX_OR: z = x | y; break;
            case EX_XOR: z = x ^ y; break;
            case EX_NOT: z = format == EX_BOOL ? !x : ~x; break;
            case EX_SHL: z = y >= bits ? 0 : x << y; break;
            case EX_SHR:
                if (!sign) z = y >= bits ? 0 : x >> y;
                else if (y >= bits) z = sx < 0 ? mask : 0;
                else z = y ? ((uint64_t)sx >> y) | (sx < 0 ? UINT64_MAX << (64 - y) : 0) : (uint64_t)sx;
                break;
            case EX_CLZ: {
                if (format != EX_U64) return 0;
                uint64_t v = x;
                z = 64;
                while (v) { v >>= 1; --z; }
                break;
            }
            default: return 0;
            }
            value[inputs+i] = z & mask;
        }
        memcpy(r->output + j*out, value + inputs + count - 1, out);
    }
    return 1;
}

/* Scale an INT32 accumulator by a positive binary32 gain, keeping
 * the full integer significand product until the one ties-even round. */
static int scale_code(const struct run *r, unsigned runtime, const struct nbg_span *gain)
{
    const struct shader_node op = {EX_MUL,0,1,0};
    if (!matches(r, npu_expression(r->canonical, EX_I32_SCALE, r->y->dimensions, r->y->sizes,
                                    runtime, r->x, 2-runtime, gain, 1, &op))) return 0;
    for (unsigned j = 0; j < r->x->logical_bytes; j += 4) {
        int32_t x;
        uint32_t bits;
        memcpy(&x, r->input+j, 4);
        memcpy(&bits, runtime == 2 ? r->input+r->x->logical_bytes+j : gain->data+j%gain->bytes, 4);
        unsigned e = bits >> 23;
        if (e >= 255) return 0;
        uint64_t product = (x < 0 ? -(int64_t)x : x) * ((bits & 0x7fffff) | 0x800000);
        unsigned shift = e < 94 ? 56 : e > 135 ? 15 : 150-e;
        uint64_t q = product >> shift, half = UINT64_C(1) << (shift-1);
        uint64_t remainder = product - (q << shift);
        q += remainder > half || (remainder == half && (q & 1));
        float value = (x < 0 ? -1 : 1) * (int)(q > 255 ? 255 : q);
        memcpy(r->output+j, &value, 4);
    }
    return 1;
}

/* Double precision covers the full binary32 exponent range, including
 * subnormals. Each subtraction has operands within a factor of two and
 * is exact. Floor rounding may need one final rounded addition.
 * mode: 0 = EX_FMOD (truncated), 1 = EX_MOD (LiteRT floor mod, dividend
 * sign on exact zeros), 2 = EX_FLOOR_MOD (ONNX floor mod, divisor sign). */
static float expression_remainder(float x, float y, int mode)
{
    if (__builtin_isnan(x) || __builtin_isnan(y) || __builtin_isinf(x) || y == 0.f) {
        uint32_t bits = 0x7fc00000;
        float q;
        memcpy(&q, &bits, 4);
        return q;
    }
    if (__builtin_isinf(y)) {
        if (!mode) return x;
        if (x == 0.f) return mode == 2 ? __builtin_copysignf(0.f, y) : x;
        return !__builtin_signbit(x) == !__builtin_signbit(y) ? x : y;
    }
    double r = __builtin_fabsf(x), unit = __builtin_fabsf(y), d = unit;
    while (d <= r) d *= 2;
    while (d > unit) {
        d *= 0.5;
        if (r >= d) r -= d;
    }
    if (!r) return __builtin_copysignf(0.f, mode == 2 ? y : x);
    float result = __builtin_copysignf((float)r, x);
    if (mode && (!__builtin_signbit(result) != !__builtin_signbit(y))) result += y;
    return result;
}

static int expression(const struct run *r)
{
    struct shader_node nodes[256];
    struct nbg_span program;
    if (!nbg_model_table(&r->model, NBG_PPU_INSTR_TABLE, 0, &program)) return 0;
    unsigned runtime = r->model.header.input_count, constants = r->model.sections[NBG_COEFF_TABLE].bytes / 8;
    unsigned format = r->x->format, inputs = runtime + constants, scalars;
    if (format == EX_I32 && r->y->format == EX_F32) {
        struct nbg_span gain = {0};
        if (inputs != 2 || (constants && !nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &gain))) return 0;
        return scale_code(r, runtime, &gain);
    }
    if (format == EX_F32 && r->y->format == EX_BOOL) format = EX_F32_MASK;
    unsigned count = shader_decode_expression(format, r->y->format, inputs, program.data, program.bytes, nodes, &scalars);
    if (!count) return 0;
    struct nbg_span table[8];
    for (unsigned i = 0; i < constants; ++i) {
        if (!nbg_model_table(&r->model, NBG_COEFF_TABLE, i, table+i)) return 0;
        /* A half scalar uses one replicated vector and ZZZZ coordinates. */
        if (format == EX_F16 && table[i].bytes == 16 && (scalars & (1u << (runtime+i))))
            table[i].bytes = 2;
    }
    if (!matches(r, npu_expression(r->canonical, format, r->y->dimensions, r->y->sizes,
                                   runtime, r->x, constants, table, count, nodes))) return 0;
    size_t total = r->y->logical_bytes / expression_cell(r->y->format), cell = expression_cell(format);
    const uint8_t *data = r->input;
    struct operand source[8];
    for (unsigned i = 0; i < runtime; ++i) {
        const struct nbg_tensor *t = &r->x[i];
        size_t n = t->logical_bytes / cell, stride = 1;
        if (n != total && n != 1) {
            unsigned axis = 0;
            while (axis < r->y->dimensions && r->y->sizes[axis] == 1) ++axis;
            if (axis >= t->dimensions || t->sizes[axis] == 1) stride = total/n;
        }
        source[i] = (struct operand){data, n, stride};
        data += t->logical_bytes;
    }
    for (unsigned i = 0; i < constants; ++i)
        source[runtime+i] = (struct operand){table[i].data, table[i].bytes/cell, 1};
    if (expression_integer(format)) return integer_expression(r, source, inputs, count, nodes);
    for (size_t j = 0; j < total * cell; j += cell) {
        float value[256];
        for (unsigned i = 0; i < inputs; ++i) {
            const uint8_t *p = read_element(source[i], j / cell, cell);
            if (format != EX_F16) {
                memcpy(&value[i], p, 4);
            } else {
                uint16_t h = code(p);
                if ((h & 0x7c00) == 0x7c00) return 0;
                value[i] = sp_half(h);
            }
        }
        for (unsigned i = 0; i < count; ++i) {
            struct shader_node n = nodes[i];
            float x = arithmetic_operand(value[n.a]), y = arithmetic_operand(value[n.b]);
            /* Ordered comparisons with NaN are false. NE is unordered.
             * Selection may carry a NaN without doing arithmetic on it. */
            if (!expression_classifies(n.op) && !expression_comparison(n.op) &&
                !expression_remainder_op(n.op) && (__builtin_isnan(x) ||
                (expression_has_b(n.op) && n.op != EX_WHERE && __builtin_isnan(y)))) return 0;
            float z;
            switch (n.op) {
            case EX_ISNAN: z = !!__builtin_isnan(x); break;
            case EX_ISINF: z = !!__builtin_isinf(x); break;
            case EX_ISPOSINF: z = x == __builtin_inff(); break;
            case EX_ISNEGINF: z = x == -__builtin_inff(); break;
            case EX_ADD: z = arithmetic_operand(x + y); break;
            case EX_SUB: z = arithmetic_operand(x - y); break;
            case EX_MUL: z = arithmetic_operand(x * y); break;
            case EX_MOD: case EX_FMOD: case EX_FLOOR_MOD:
                z = expression_remainder(value[n.a], value[n.b],
                                         n.op == EX_FLOOR_MOD ? 2 : n.op == EX_MOD);
                break;
            case EX_DIV_RN:
                if (!value[n.b]) return 0;
                z = value[n.a] / value[n.b];
                break;
            case EX_DIV: if (!y) return 0; z = arithmetic_operand(x / y); break;
            case EX_RECIPROCAL: if (!x) return 0; z = arithmetic_operand(1.f / x); break;
            case EX_SQRT:
                if (x < 0) return 0;
                z = x == 0 || __builtin_isinf(x) ? x : x * npu_inverse_root(x);
                break;
            case EX_RSQRT: if (x <= 0) return 0; z = __builtin_isinf(x) ? 0 : npu_inverse_root(x); break;
            case EX_LOG: if (x <= 0) return 0; z = __builtin_isinf(x) ? x : shader_expression_log(x); break;
            case EX_EXP: z = shader_expression_exp(x); break;
            case EX_ERF: z = shader_expression_erf(x); break;
            case EX_SIN: case EX_COS: case EX_TAN:
                if (!__builtin_isfinite(x)) return 0;
                z = shader_expression_trig(n.op, value[n.a]);
                break;
            case EX_MIN: z = value[x > y ? n.b : n.a]; break;
            case EX_MAX: z = value[x < y ? n.b : n.a]; break;
            case EX_NEG: z = -value[n.a]; break;
            case EX_ABS: z = __builtin_fabsf(value[n.a]); break;
            case EX_RELU: z = x < 0 ? 0 : value[n.a]; break;
            case EX_FLOOR: z = expression_floor(x); break;
            case EX_CEIL: z = -expression_floor(-x); break;
            case EX_SIGN: z = (x > 0) - (x < 0); break;
            case EX_GT: z = x > y; break;
            case EX_LT: z = x < y; break;
            case EX_GE: z = x >= y; break;
            case EX_LE: z = x <= y; break;
            case EX_EQ: z = x == y; break;
            case EX_NE: z = x != y; break;
            case EX_WHERE: z = value[x != 0 ? n.b : n.c]; break;
            default: return 0;
            }
            if (format == EX_F16 ? !__builtin_isfinite(z) :
                n.op != EX_WHERE && !expression_remainder_op(n.op) && __builtin_isnan(z)) return 0;
            value[inputs+i] = format == EX_F16 ? sp_half(shader_narrow(z)) : z;
        }
        float result = value[inputs + count - 1];
        if (format == EX_F32_MASK) r->output[j/4] = (uint8_t)result;
        else if (format == EX_F32) memcpy(r->output + j, &result, 4);
        else {
            uint16_t h = shader_narrow(result);
            memcpy(r->output + j, &h, 2);
        }
    }
    return 1;
}

/* The temporal and context projections add the second input (binary16)
 * and store the quantized result as the first output. */
static int add_residual(const struct run *r, const int16_t *data, int point_fl, int output_fl)
{
    const uint8_t *residual = r->input + r->x[0].logical_bytes;
    for (unsigned i = 0; i < r->y[0].logical_bytes / 2; ++i) {
        int16_t result;
        if (!sp_residual_evaluate(point_fl, output_fl, data[i], code(residual + 2 * i), &result)) return 0;
        memcpy(r->output + 2 * i, &result, 2);
    }
    return 1;
}

/* Rebuild the two kernel streams before trusting any descriptor, scratch
 * span, or tensor shape. The reference layout's middle transposes cancel. */
static int temporal(const struct run *r)
{
    enum { C = NPU_DW_CHANNELS, N = NPU_LINEAR_DFP_ROWS };
    struct npu_temporal t = {.depth.input_fl = r->x[0].fixed_position};
    struct nbg_span desc, dw, pw;
    uint32_t d[48];
    int point;
    if (!nbg_model_section(&r->model, NBG_NN, &desc) ||
        (desc.bytes != 8 * sizeof d && desc.bytes != 10 * sizeof d) ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &dw) || dw.bytes < 4 * SILU_WORDS ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 1, &pw)) return 0;
    const unsigned steps = desc.bytes / sizeof d;
    t.layout = steps == 8 ? NPU_ENCODER_NATIVE : NPU_ENCODER_REFERENCE;
    memcpy(d, desc.data + (steps - 1) * sizeof d, sizeof d);
    if (!sp_residual_fractions(d, &point, &t.output_fl) || point < 0 || point > 30) return 0;
    t.point_fl = point;
    struct npu_decode_workspace *w = r->work;
    if (!npu_depthwise_decode(dw.data, dw.bytes, &t.depth, w->temporal.kernel, w->temporal.offsets) ||
        t.depth.output_fl > 30) return 0;
    struct npu_linear l = {.rows=N,.inputs=C,.outputs=C,
                           .input_scale=1.0f / (1u << t.depth.output_fl),
                           .output_scale=1.0f / (1u << point)};
    memcpy(d, desc.data + (steps - 3) * sizeof d, sizeof d);
    if (!npu_linear_decode(d, pw.data, pw.bytes, &l, w->temporal.point, w->temporal.offsets + C,
                           w->temporal.steps)) return 0;
    t.weights = l.weights;
    t.bias = l.bias;
    t.scales = l.weight_scale;
    if (!matches(r, npu_temporal(r->canonical, &t))) return 0;
    const uint32_t *nn = words(r, NBG_NN);
    const uint32_t *table = words(r, NBG_COEFF) + dw.bytes / 4 - SILU_WORDS;
    int16_t *low = w->temporal.low, *high = w->temporal.high;
    if (!npu_transpose_run(nn, r->input, low) || !npu_depthwise_run(&t.depth, table, low, high) ||
        !npu_linear_run(&l, high, low) || !npu_transpose_run(nn + (steps - 2) * 48, low, high)) return 0;
    return add_residual(r, high, point, t.output_fl);
}

/* The first projection produces one channel per input of the second.
 * Pack their biases and gains consecutively. Encoded gains already
 * include both tensor scales. */
static int fused_linear(struct npu_decode_workspace *w, struct npu_linear *l, unsigned second,
                        const uint8_t *descriptor, struct nbg_span coeff)
{
    uint32_t d[48];
    memcpy(d, descriptor, sizeof d);
    l->input_scale = l->output_scale = 1;
    unsigned offset = second ? l->inputs : 0;
    return npu_linear_decode(d, coeff.data, coeff.bytes, l, w->ffn.weights[second],
                             w->ffn.bias + offset, w->ffn.scales + offset);
}

static int context(const struct run *r)
{
    enum { N = NPU_LINEAR_DFP_ROWS, C = 176, H = 2 * C };
    struct npu_decode_workspace *w = r->work;
    struct npu_context c = {
        .input_fl=r->x[0].fixed_position,.output_fl=r->y[1].fixed_position,.affine=w->ffn.affine,
        .project={.rows=N,.inputs=C,.outputs=C},.gate={.rows=N,.inputs=C,.outputs=H}
    };
    struct nbg_span desc, params, project, gate;
    uint32_t d[48];
    if (!nbg_model_section(&r->model, NBG_NN, &desc) ||
        (desc.bytes != 34 * sizeof d && desc.bytes != 18 * sizeof d) ||
        !nbg_model_section(&r->model, NBG_DYNA_IO, &params) || params.bytes != 2 * C * sizeof(float) ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &project) ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 2, &gate)) return 0;
    memcpy(w->ffn.affine, params.data, params.bytes);
    /* The two schedules differ only up to the first projection. */
    const unsigned steps = desc.bytes / sizeof d, first = steps - 17;
    c.layout = first == 1 ? NPU_ENCODER_NATIVE : NPU_ENCODER_REFERENCE;
    memcpy(d, desc.data + (first + 2) * sizeof d, sizeof d);
    int point;
    if (!sp_residual_fractions(d, &point, &c.residual_fl) || point < 0) return 0;
    c.project_fl = point;
    memcpy(d, desc.data + (steps - 6) * sizeof d, sizeof d);
    c.norm_fl = 1 + (d[23] >> 25);
    memcpy(d, desc.data + (steps - 1) * sizeof d, sizeof d);
    c.gate_fl = npu_glu_projection_fl(d);
    if (!fused_linear(w, &c.project, 0, desc.data + first * sizeof d, project) ||
        !fused_linear(w, &c.gate, 1, desc.data + (steps - 3) * sizeof d, gate) ||
        !matches(r, npu_context(r->canonical, &c))) return 0;

    const uint32_t *nn = words(r, NBG_NN), *variance = words(r, NBG_COEFF) + project.bytes / 4;
    int16_t *low = w->ffn.low, *high = w->ffn.high;
    /* The 704-channel scratch plane holds both layouts of the paired gate. */
    int16_t *paired = high + N * H;
    if (c.layout == NPU_ENCODER_NATIVE) {
        if (!npu_transpose_run(nn, r->input, high)) return 0;
    } else if (!npu_transpose_run(nn, r->input, low) ||
               !npu_transpose_run(nn + (first - 1)*48, low, high)) return 0;
    return npu_linear_run(&c.project, high, low) && npu_transpose_run(nn + (first + 1)*48, low, high) &&
           add_residual(r, high, point, c.residual_fl) &&
           npu_layernorm_evaluate(N, C, variance, c.affine, c.affine + C, r->output, high,
                                   c.residual_fl, c.norm_fl) &&
           npu_transpose_run(nn + (steps - 4)*48, high, low) && npu_linear_run(&c.gate, low, high) &&
           npu_transpose_run(nn + (steps - 2)*48, high, paired) &&
           npu_glu_evaluate(N, H, c.gate_fl, c.output_fl, paired, r->output + r->y[0].logical_bytes);
}

/* The NN writes [head, channel, frame]. Q and V export each head
 * with frames first. K already has the required layout. */
static int export_heads(const uint32_t *store, const int16_t *src, uint8_t *dst,
                        unsigned heads, unsigned width)
{
    if (store) return npu_transpose_run(store, src, dst);
    /* In the reference schedule an intermediate transpose and several
     * tiled stores together implement the same per-head transpose. */
    uint32_t d[48];
    if (!npu_transpose_sram(d, width, 128)) return 0;
    d[4] = heads;
    return npu_transpose_run(d, src, dst);
}

static int project_qkv(const uint32_t *nn, const struct npu_entry *e, int direct,
                       int16_t *low, int16_t *high, uint8_t *output)
{
    /* All three projections read the same normalized rows. */
    enum { K = 2 * 128 * 352, V = K + 2 * 128 * 176 };
    if (!npu_transpose_run(nn, high, low) ||
        !npu_linear_run(&e->q, low, high) ||
        !export_heads(direct ? nn + 2*48 : NULL, high, output, 8, 44) ||
        !npu_linear_run(&e->v, low, high) ||
        !export_heads(direct ? nn + 4*48 : NULL, high, output + V, 4, 45) ||
        !npu_linear_run(&e->k, low, high)) return 0;
    memcpy(output + K, high, V - K);
    return 1;
}

static int feedforward(const struct run *r, int entry)
{
    enum { N = NPU_LINEAR_DFP_ROWS, C = 176, H = 4 * C };
    struct npu_decode_workspace *w = r->work;
    struct npu_feedforward f = {
        .input_fl=r->x[0].fixed_position,.output_fl=r->y[0].fixed_position,.affine=w->ffn.affine,
        .up={.rows=N,.inputs=C,.outputs=H},.down={.rows=N,.inputs=H,.outputs=C}
    };
    struct nbg_span desc, params, up, swish, down;
    uint32_t d[48];
    const unsigned reference = 29 + (entry ? NPU_HEAD_REFERENCE_STEPS : 0);
    const unsigned native = 26 + (entry ? NPU_HEAD_STEPS : 0);
    if (f.input_fl < -15 || f.input_fl > 15 ||
        !nbg_model_section(&r->model, NBG_NN, &desc) ||
        (desc.bytes != reference * sizeof d && desc.bytes != native * sizeof d) ||
        !nbg_model_section(&r->model, NBG_DYNA_IO, &params) || params.bytes != sizeof w->ffn.affine ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 1, &up) ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 2, &swish) || swish.bytes != 4 * ACT_WORDS ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 3, &down)) return 0;
    /* The native layout omits both inverse transposes around Swish
     * and the identity pass between the down projection and the add. */
    f.layout = desc.bytes == reference * sizeof d ? NPU_ENCODER_REFERENCE : NPU_ENCODER_NATIVE;
    const unsigned qkv = f.layout == NPU_ENCODER_REFERENCE ? 29 : 26;
    const unsigned down_step = f.layout == NPU_ENCODER_REFERENCE ? 15 : 13;
    memcpy(w->ffn.affine, params.data, params.bytes);
    memcpy(d, desc.data + 8 * sizeof d, sizeof d);
    f.norm_fl = 1 + (d[23] >> 25);
    memcpy(d, desc.data + (qkv - 11) * sizeof d, sizeof d);
    /* Undo the two right shifts into residual units. Halving the second
     * projection leaves its codes unchanged and adds one fractional bit. */
    f.residual_fl = f.input_fl - (31 - (int)(d[2] >> 27));
    f.linear2_fl = f.residual_fl + (127 - (int)(d[23] >> 25)) - 1;
    if (!activation_swish_fractions(swish.data, &f.linear1_fl, &f.swish_fl)) return 0;
    if (!fused_linear(w, &f.up, 0, desc.data + 11 * sizeof d, up) ||
        !fused_linear(w, &f.down, 1, desc.data + down_step * sizeof d, down)) return 0;
    struct npu_entry e;
    if (entry) {
        memcpy(d, desc.data + (qkv - 2) * sizeof d, sizeof d);
        f.output_fl = 1 + (d[23] >> 25);
        e = (struct npu_entry){.ff=f, .q_fl=r->y[1].fixed_position, .k_fl=r->y[2].fixed_position,
                               .v_fl=r->y[3].fixed_position};
        struct npu_linear *heads[] = {&e.q, &e.v, &e.k};
        const unsigned widths[] = {2*C, C+4, C}, indices[] = {1,8,13};
        unsigned offset = 0;
        for (unsigned i = 0; i < 3; ++i) {
            struct nbg_span coeff;
            *heads[i] = (struct npu_linear){.rows=N, .inputs=C, .outputs=widths[i],
                                            .input_scale=1, .output_scale=1};
            unsigned index = f.layout == NPU_ENCODER_REFERENCE ? indices[i] : 1 + 2*i;
            memcpy(d, desc.data + (qkv + index) * sizeof d, sizeof d);
            if (!nbg_model_table(&r->model, NBG_COEFF_TABLE, 5+i, &coeff) ||
                !npu_linear_decode(d, coeff.data, coeff.bytes, heads[i], w->ffn.heads + C * offset,
                                   w->ffn.bias + H+C+offset, w->ffn.scales + H+C+offset)) return 0;
            offset += widths[i];
        }
    }
    if (!matches(r, entry ? npu_entry(r->canonical, &e) : npu_feedforward(r->canonical, &f))) return 0;

    const uint32_t *nn = words(r, NBG_NN), *variance = words(r, NBG_COEFF);
    const uint32_t *table = variance + (NPU_LN_COEFF + up.bytes) / 4;
    int16_t *low = w->ffn.low, *high = w->ffn.high;
    if (!npu_layernorm_evaluate(N, C, variance, f.affine, f.affine + C, r->input, high,
                                 f.input_fl, f.norm_fl) ||
        !npu_transpose_run(nn + 10 * 48, high, low) || !npu_linear_run(&f.up, low, high)) return 0;
    /* Pointwise Swish commutes with the two inverse transposes. */
    for (unsigned i = 0; i < N * H; ++i)
        if (!activation_evaluate(NPU_SWISH, f.swish_fl, table, high[i], high + i)) return 0;
    if (!npu_linear_run(&f.down, high, low) || !npu_transpose_run(nn + (down_step + 1) * 48, low, high)) return 0;
    for (unsigned i = 0; i < N * C; ++i)
        high[i] = activation_residual_evaluate(f.input_fl, f.linear2_fl, f.residual_fl,
                                                code(r->input + 2 * i), high[i]);
    if (entry) memcpy(r->output, high, 2*N*C);
    if (!npu_layernorm_evaluate(N, C, variance, f.affine + 2 * C, f.affine + 3 * C,
                                entry ? (const void *)r->output : high, entry ? high : (void *)r->output,
                                f.residual_fl, f.output_fl)) return 0;
    if (!entry) return 1;
    return project_qkv(nn + qkv * 48, &e, f.layout == NPU_ENCODER_NATIVE, low, high,
                       r->output + 2*N*C);
}

static int64_t scale_i32(uint32_t x, struct q31_factor f)
{
    int left = f.shift > 0 ? f.shift : 0;
    int64_t d = 1ll << (left - f.shift);
    int64_t product = (int64_t)(int32_t)(x << left) * f.multiplier;
    int64_t y = (product + (1ll << 30)) >> 31;
    return (y + (y < 0 ? -d/2 : d/2)) / d;
}

static int binary_image(const struct run *r, int shader)
{
    struct npu_affine q[] = {affine(r->x), affine(r->x + 1), affine(r->y)};
    int sign = r->x[0].format == 3;
    unsigned count = r->x[0].logical_bytes, rank = r->x[0].dimensions;
    if (!shader) {
        if (!matches(r, npu_encode_add(r->canonical, rank, r->x[0].sizes, q, sign))) return 0;
        npu_add_image(words(r, NBG_NN), r->input, r->input + count, r->output, count);
        return 1;
    }
    int channel = r->x[1].logical_bytes != count;
    struct nbg_span layer;
    if (!nbg_model_section(&r->model, NBG_LAYER, &layer) || layer.bytes < 7) return 0;
    enum image_arithmetic mode = !memcmp(layer.data, "AddQ31", 7) ? ADD_Q31 :
                                 !memcmp(layer.data, "MulQ31", 7) ? MUL_Q31 : MUL_FLOAT;
    if (!matches(r, npu_encode_image(r->canonical, rank, r->x[0].sizes, q, sign, channel, mode))) return 0;
    struct binary_q31 s;
    if (mode != MUL_FLOAT && !binary_scales(q, mode == ADD_Q31, sign, &s)) return 0;
    unsigned plane = channel ? r->x[0].sizes[0] * r->x[0].sizes[1] : count;
    float scale = npu_mul_scale(q);
    const uint8_t *rhs = r->input + count;
    int bias = sign ? 128 : 0;
    for (unsigned i = 0; i < count; ++i) {
        int x = (r->input[i] ^ bias) - bias - q[0].zero;
        int z = (rhs[channel ? i / plane : i] ^ bias) - bias - q[1].zero;
        int64_t y;
        if (mode == MUL_FLOAT) y = npu_output_code((x * z) * scale);
        else if (mode == MUL_Q31) y = scale_i32(x * z, s.output);
        else {
            int large = s.large ? z : x, small = s.large ? x : z;
            y = scale_i32(large * (1 << 19) + scale_i32(small * (1 << 20), s.input), s.output);
        }
        y += q[2].zero + bias;
        r->output[i] = (y < 0 ? 0 : y > 255 ? 255 : y) ^ bias;
    }
    return 1;
}

static int arithmetic_chain(const struct run *r, unsigned op)
{
    struct nbg_patch read;
    struct nbg_span desc;
    uint32_t d[48];
    if (!nbg_model_patch(&r->model, 7, &read) ||
        !nbg_model_section(&r->model, NBG_NN, &desc) || desc.bytes != 2 * sizeof d) return 0;
    memcpy(d, desc.data, sizeof d);
    enum npu_op kind = op == 6 ? NPU_ADD_MUL_RHS : read.source == 8 ? NPU_MUL_ADD_RHS : NPU_MUL_ADD;
    enum sp_op first = kind == NPU_ADD_MUL_RHS ? SP_ADD : SP_MUL;
    int x = r->x[0].fixed_position, z = r->x[1].fixed_position;
    int w = r->x[2].fixed_position, y = r->y->fixed_position;
    /* No port records the SRAM tensor. Invert the producer's scale,
     * then check both its store and the consumer's read by re-encoding. */
    int64_t middle = sp_first_shift(d);
    if (first == SP_MUL) middle += (int64_t)x + z;
    const uint32_t *sizes = r->x->sizes;
    if (middle < INT32_MIN || middle > INT32_MAX ||
        !matches(r, npu_chain(r->canonical, kind, r->x->dimensions, sizes, x, z, w, middle, y))) return 0;
    struct sp_fractions input = {x, z, middle}, product = {w, middle, y};
    size_t plane = r->y->logical_bytes;
    for (size_t i = 0; i < plane; i += 2) {
        const uint8_t *p = r->input + i;
        int16_t stored, result;
        if (!sp_scaled_evaluate(first, input, code(p), code(p + plane), &stored)) return 0;
        uint16_t c = code(p + 2 * plane);
        if (first == SP_MUL) {
            if (!sp_residual_evaluate(middle, y, stored, c, &result)) return 0;
        } else if (!sp_scaled_evaluate(SP_MUL, product, c, stored, &result)) return 0;
        memcpy(r->output + i, &result, 2);
    }
    return 1;
}

static int elementwise(const struct run *r, unsigned op)
{
    const struct nbg_model *m = &r->model;
    enum npu_op kind;
    if (op == 7) {
        struct nbg_span coeff;
        if (!nbg_model_section(m, NBG_COEFF, &coeff) || coeff.bytes < ACT_WORDS * 4) return 0;
        kind = activation_kind(coeff.data, r->x[0].format == 1, r->x[0].fixed_position);
    } else if (op == 1) {
        struct nbg_span layer;
        if (!nbg_model_section(m, NBG_LAYER, &layer) || layer.bytes < 10) return 0;
        kind = r->x[0].format == 5 ? NPU_MUL :
               !memcmp(layer.data, "TensorSub", 10) ? NPU_SUB : NPU_ADD;
    } else if (op == 2) kind = NPU_MUL;
    else if (op == 6) {
        struct nbg_span desc;
        if (!nbg_model_section(m, NBG_NN, &desc) || desc.bytes < 192) return 0;
        /* In a two-pass row broadcast, either single-input pass can
         * negate its source. Paired reads negate the second input. */
        unsigned sign = desc.data[27 * 4 + 3] & 0x30;
        if (desc.bytes == 384) sign |= desc.data[192 + 27 * 4 + 3] & 0x10;
        kind = r->x[0].format == 5 ? NPU_MUL : sign ? NPU_SUB : NPU_ADD;
    } else return 0;
    struct sp_fractions f = {r->x[0].fixed_position, r->x[1].fixed_position, r->y[0].fixed_position};
    unsigned rank = r->x[0].dimensions;
    const uint32_t *sizes = r->x[0].sizes;
    if (op != 7) {
        int half = r->y[0].format == 1;
        const struct nbg_tensor *rhs = r->x + 1;
        size_t bytes = half ? npu_half_binary(r->canonical, kind, rank, sizes, rhs->dimensions, rhs->sizes) :
            npu_binary(r->canonical, kind, rank, sizes, rhs->dimensions, rhs->sizes, f.left, f.right, f.output);
        if (!matches(r, bytes)) return 0;
        enum sp_op mode = kind == NPU_MUL ? SP_MUL : kind == NPU_ADD ? SP_ADD : SP_SUB;
        /* Logical slices are independent of the engine's launch grouping. */
        struct nbg_pointwise p;
        if (!nbg_pointwise(&p, rank, sizes, rhs->dimensions, rhs->sizes)) return 0;
        const uint8_t *right = r->input + r->x[0].logical_bytes;
        for (uint32_t i = 0; i < p.count; ++i) {
            uint32_t a, b;
            nbg_pointwise_offsets(&p, i, &a, &b);
            for (uint32_t j = 0; j < p.bytes; j += 2) {
                int16_t result;
                uint16_t x = code(r->input + a + j), z = code(right + b + j);
                if (!(half ? sp_half_sum(mode, x, z, &result) :
                             sp_scaled_evaluate(mode, f, x, z, &result))) return 0;
                memcpy(r->output + i * p.bytes + j, &result, 2);
            }
        }
        return 1;
    }
    if (kind >= NPU_SIGMOID) {
        if (r->x[0].format == 1) f.left = -1;
        if (r->y[0].format == 1) f.output = -1;
        if (!matches(r, npu_activation(r->canonical, kind, rank, sizes, f.left, f.output))) return 0;
    } else if (!matches(r, npu_pointwise(r->canonical, kind, rank, sizes, f.output))) return 0;
    size_t plane = r->y[0].logical_bytes;
    for (size_t i = 0; i < plane; i += 2) {
        const uint8_t *p = r->input + i;
        int16_t result;
        if (!activation_evaluate(kind, f.output, words(r, NBG_COEFF), code(p), &result)) return 0;
        memcpy(r->output + i, &result, 2);
    }
    return 1;
}

static int subsample(const struct run *r, const struct npu_cancel *cancel)
{
    struct npu_decode_workspace *w = r->work;
    struct npu_subsample_kernel stages[3];
    int16_t *weights = w->subsample.weights;
    for (unsigned i = 0; i < 3; ++i) {
        struct nbg_span coeff;
        if (npu_cancelled(cancel) || !nbg_model_table(&r->model, NBG_COEFF_TABLE, i+1, &coeff) ||
            !npu_subsample_decode(i, coeff.data, coeff.bytes, &stages[i],
                                  weights, w->subsample.bias[i])) return 0;
        weights += npu_subsample_weights(i);
    }
    return matches(r, npu_subsample(r->canonical, stages, cancel)) &&
           npu_subsample_evaluate(stages, r->input, r->output, w->subsample.scratch, cancel);
}

static int dot_bytes(struct run *r, uint32_t kernel)
{
    int sign = r->x->format == 3;
    int out_sign = r->y->format == 3;
    int low = out_sign ? INT8_MIN : 0, high = low + 255;
    struct nbg_span state, table;
    uint32_t w = r->y->sizes[0], h = r->y->sizes[1], c = r->y->sizes[2];
    if (!w || !h || !c || w > UINT16_MAX || h > UINT16_MAX || c > UINT16_MAX ||
        (uint64_t)w*h*c != r->y->logical_bytes ||
        !nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        state.bytes != (kernel == 5 ? DW5_STATE_BYTES : DOT_STATE_BYTES) ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &table)) return 0;
    uint32_t points = w*h, k, groups, pitch;
    struct npu_dw_i8 s = {r->x->sizes[0], r->x->sizes[1], c, w, h, 0, 0, 0, !out_sign};
    if (kernel) {
        /* STEP.w is -top. LANES holds the four horizontal offsets. */
        uint32_t y, offsets[2];
        memcpy(&y, state.data + (6+7*6+4)*4, 4);
        memcpy(offsets, state.data + (6+(kernel == 5 ? 25 : 13)*6+1)*4, 8);
        s.top = -y;
        s.left = -offsets[0];
        s.stride = offsets[1] - offsets[0];
        k = 1;
        groups = c;
        pitch = kernel == 5 ? 64 : 32;
        if (!sign || (uint64_t)c*pitch != table.bytes) return 0;
        if (!matches(r, npu_dw_i8(r->canonical, s, affine(r->x), affine(r->y), table.data, kernel)))
            return 0;
    } else {
        /* The input image pitch is K. Several group layouts can have the
         * same external shape, especially when one axis is a singleton. */
        memcpy(&k, state.data + 8*4, 4);
        groups = k ? r->x->logical_bytes / points / k : 0;
        pitch = dot_pitch(k);
        if ((uint64_t)pitch*c != table.bytes ||
            !matches(r, npu_dot_bytes(r->canonical, w, h, k, c, groups, sign, out_sign, affine(r->x), affine(r->y), table.data)))
            return 0;
    }
    for (uint32_t filter = 0; filter < c; ++filter) {
        const int8_t *row = (const int8_t *)table.data + pitch*filter;
        const int8_t *x = (const int8_t *)r->input;
        if (groups != 1) x += filter * (kernel ? s.w*s.h : points*k);
        int32_t trailer[4];
        memcpy(trailer, row + pitch-16, sizeof trailer);
        struct q31_factor f = {trailer[0], sign ? -trailer[2] : trailer[1]};
        int32_t bias = trailer[sign ? 1 : 2], wz = sign ? 0 : trailer[3];
        for (uint32_t i = 0; i < points; ++i) {
            int32_t sum = 0;
            if (kernel) {
                uint32_t step = kernel == 5 ? 8 : 4;
                for (uint32_t r0 = 0; r0 < kernel; ++r0) {
                    uint32_t v = i/w*s.stride + r0 - s.top;
                    for (uint32_t c0 = 0; c0 < kernel; ++c0) {
                        uint32_t u = i%w*s.stride + c0 - s.left;
                        int a = u < s.w && v < s.h ? x[v*s.w+u] : r->x->zero_point;
                        sum += a * row[r0*step + c0];
                    }
                }
            } else {
                for (uint32_t j = 0; j < k; ++j)
                    sum += (sign ? x[i*k+j] : (uint8_t)x[i*k+j]-128) * (row[j]-wz);
            }
            int64_t y = scale_i32(sum + bias, f) + r->y->zero_point;
            r->output[filter*points+i] = y < low ? low : y > high ? high : y;
        }
    }
    return 1;
}

/* The encoder checks that each record starts where the preceding one
 * ends. A tile holds a whole number of output channels. */
static uint32_t requant_planes(const struct nbg_tensor *y, const uint8_t *table, uint32_t windows,
                               uint32_t channels, uint32_t depth, const uint8_t *input, uint8_t *output)
{
    uint32_t points = y->sizes[0] * y->sizes[1];
    size_t plane = (size_t)points * 2;
    uint32_t ch = 0, used = 0;
    for (; ch < channels && used < depth; ++ch) {
        int32_t row[4];
        memcpy(row, table + (size_t)ch * 16, sizeof row);
        struct q31_factor f = {row[0], row[1]};
        uint32_t count = row[3] ? (uint16_t)row[3] : windows;
        if (!count || count > depth - used) return 0;
        const uint8_t *src = input + (size_t)used * plane;
        uint8_t *dst = output + (size_t)ch * points;
        used += count;
        for (uint32_t i = 0; i < points; ++i) {
            int32_t sum = 0;
            for (uint32_t k = 0; k < count; ++k) {
                int16_t v;
                memcpy(&v, src + (size_t)k * plane + (size_t)i * 2, 2);
                sum += v;
            }
            int64_t value = scale_i32((uint32_t)(sum + row[2]), f) + y->zero_point;
            int low = y->format == 3 ? -128 : 0;
            dst[i] = (uint8_t)(value < low ? low : value > low+255 ? low+255 : value);
        }
    }
    return used == depth ? ch : 0;
}

static int requant_bytes(struct run *r, int sign)
{
    struct nbg_span table;
    uint32_t w = r->y->sizes[0], h = r->y->sizes[1], c = r->y->sizes[2];
    if (r->x->format != 5 || r->x->quantization != 2 ||
        r->x->scale_bits != 0x3f800000 || r->x->zero_point ||
        r->y->format != (sign ? 3u : 2u) || r->y->quantization != 2 ||
        r->x->dimensions != 4 || r->y->dimensions != 4 ||
        r->x->sizes[0] != w || r->x->sizes[1] != h || !c ||
        r->x->sizes[3] != 1 || r->y->sizes[3] != 1)
        return 0;
    if (!nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &table) ||
        table.bytes != (uint64_t)c * 16) return 0;
    uint32_t first;
    memcpy(&first, table.data + 12, sizeof first);
    uint32_t windows = first ? 1 : r->x->sizes[2] / c;
    if (!matches(r, npu_requant_bytes(r->canonical, w, h, c, windows, sign, affine(r->y), table.data)))
        return 0;
    return requant_planes(r->y, table.data, windows, c, r->x->sizes[2], r->input, r->output) == c;
}

static int conv_requant(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_span desc, table;
    uint32_t d[48], channels = y->sizes[2];
    if (x->format != 2 || (y->format != 2 && y->format != 3) ||
        x->quantization != 2 || y->quantization != 2 ||
        x->dimensions != 4 || y->dimensions != 4 || x->sizes[3] != 1 || y->sizes[3] != 1 ||
        !channels || !nbg_model_section(&r->model, NBG_NN, &desc) ||
        !desc.bytes || desc.bytes % sizeof d) return 0;
    unsigned tiles = desc.bytes / sizeof d;
    if (tiles > channels || !nbg_model_table(&r->model, NBG_COEFF_TABLE, tiles, &table) ||
        table.bytes != (uint64_t)channels * 16) return 0;

    struct npu_conv c = conv_shape(x, y, 0);
    c.input_scale = affine(x).scale;
    c.output_scale = 1;
    c.output_zero = 0;
    c.accumulator = 1;
    memcpy(d, desc.data, sizeof d);
    npu_conv_geometry(&c, d);
    c.outputs = 0;
    for (unsigned i = 0; i < tiles; ++i) {
        uint32_t depth;
        memcpy(&depth, desc.data + i * sizeof d + 16, 4);
        depth &= 16383;
        if (!depth || depth > UINT32_MAX - c.outputs) return 0;
        c.outputs += depth;
    }
    uint32_t packed;
    memcpy(&packed, table.data + 12, 4);
    uint32_t windows = packed ? 1 : c.outputs / channels;
    if (!matches(r, npu_conv_requant(r->canonical, &c, channels, windows, y->format == 3,
                                     affine(y), table.data, decode_bank, r))) return 0;

    /* After reconstruction the same scratch can hold each INT16 tile. */
    uint8_t *mid = (uint8_t *)r->work->canonical;
    uint32_t first = 0, points = y->sizes[0] * y->sizes[1];
    for (unsigned i = 0; i < tiles; ++i) {
        memcpy(d, desc.data + i * sizeof d, sizeof d);
        c.outputs = d[4] & 16383;
        if ((uint64_t)points * c.outputs * 2 > sizeof r->work->canonical ||
            !decode_bank(r, i, &c) || !npu_conv_run(&c, r->input, mid)) return 0;
        uint32_t count = requant_planes(y, table.data + (size_t)first * 16, windows,
                                        channels - first, c.outputs, mid, r->output + first * points);
        if (!count) return 0;
        first += count;
    }
    return first == channels;
}

/* Apply updates directly to a copy. This traverses the input once and
 * avoids duplicating the device's output-to-update address calculation. */
static int scatter(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *idx = x+1;
    struct nbg_span state;
    if (r->model.header.input_count != 3 ||
        !nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        state.bytes != SCATTER_STATE_WORDS*4) return 0;
    uint32_t params[2];
    memcpy(params, state.data + (6+8*6+1)*4, sizeof params);
    struct npu_scatter s = {params[0],params[1],x->format,idx->format,x->dimensions,idx->dimensions,
                            x->sizes,idx->sizes,0,0,0};
    if (!matches(r, npu_scatter(r->canonical, s))) return 0;
    const uint8_t *indices = r->input + x->logical_bytes, *updates = indices + idx->logical_bytes;
    memcpy(r->output, r->input, x->logical_bytes);
    int cells = s.axis < s.rank;
    uint32_t depth = cells ? 1 : s.shape[0], width = expression_cell(s.index);
    uint32_t span = 1;
    if (!cells) for (uint32_t d = 0; d < s.rank-depth; ++d) span *= s.sizes[d];
    for (uint32_t i = 0; i < idx->logical_bytes/width/depth; ++i) {
        uint32_t pos = 0, stride = 1, rest = i;
        int valid = 1;
        for (uint32_t d = 0; d < s.rank; ++d) {
            uint32_t at = 0;
            if (cells) {
                at = rest % s.shape[d];
                rest /= s.shape[d];
            }
            if (cells ? d == s.axis : d >= s.rank-depth) {
                uint32_t j = i*depth + (cells ? 0 : s.rank-1-d);
                int64_t v;
                if (width == 8) memcpy(&v, indices + 8*j, 8);
                else {
                    int32_t raw;
                    memcpy(&raw, indices + 4*j, 4);
                    v = raw;
                }
                if (v < 0) v += s.sizes[d];
                if ((uint64_t)v >= s.sizes[d]) { valid = 0; break; }
                at = v;
            }
            pos += stride*at;
            stride *= s.sizes[d];
        }
        if (!valid) continue;
        for (uint32_t j = 0; j < span; ++j) {
            uint8_t *dst = r->output + 4*(pos+j);
            const uint8_t *src = updates + 4*(i*span+j);
            if (s.mode == SCATTER_NONE) memcpy(dst, src, 4);
            else if (s.format == EX_F32) {
                float a, b;
                memcpy(&a, dst, 4);
                memcpy(&b, src, 4);
                if (s.mode == SCATTER_ADD) a = arithmetic_operand(arithmetic_operand(a) + arithmetic_operand(b));
                if (s.mode == SCATTER_MUL) a = arithmetic_operand(arithmetic_operand(a) * arithmetic_operand(b));
                if ((s.mode == SCATTER_MIN && b < a) || (s.mode == SCATTER_MAX && b > a)) a = b;
                if (__builtin_isnan(a) || __builtin_isnan(b)) return 0;
                memcpy(dst, &a, 4);
            } else {
                uint32_t a, b, sign = s.format == EX_I32 ? 0x80000000 : 0;
                memcpy(&a, dst, 4);
                memcpy(&b, src, 4);
                if (s.mode == SCATTER_ADD) a += b;
                if (s.mode == SCATTER_MUL) a *= b;
                if ((s.mode == SCATTER_MIN && (b^sign) < (a^sign)) ||
                    (s.mode == SCATTER_MAX && (b^sign) > (a^sign))) a = b;
                memcpy(dst, &a, 4);
            }
        }
    }
    return 1;
}

static int indexed(struct run *r, int cells)
{
    struct nbg_span state;
    const struct nbg_tensor *x = r->x, *index = x + 1;
    if (r->model.header.input_count != 2 ||
        !nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        state.bytes != INDEX_STATE_BYTES) return 0;
    uint32_t axis;
    memcpy(&axis, state.data + 43 * 4, 4);
    struct gather_layout layout;
    if (!matches(r, npu_encode_index(r->canonical, cells, axis, x->dimensions, x->sizes,
                                     index->dimensions, index->sizes, x->format, index->format, &layout))) return 0;
    shader_index_run(&layout, r->input + x->logical_bytes, r->input, r->output);
    return 1;
}

static int gather(struct run *r)
{
    struct nbg_span table = {0}, state;
    const struct nbg_tensor *x = r->x, *y = r->y;
    enum gather_indices format = GATHER_CONSTANT;
    if (r->model.header.input_count == 2) {
        format = x[1].format;
        if (format != GATHER_I32 && format != GATHER_I64) return 0;
    } else if (!nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &table)) return 0;
    if (!nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        (state.bytes != SHADER_GATHER_STATE_BYTES && state.bytes != INDEX_STATE_BYTES) ||
        y->dimensions + 1 < x->dimensions) return 0;
    /* The descriptor width and per-batch height distinguish the selected
     * axis even when all port dimensions are unchanged. */
    uint32_t image, rows, count;
    memcpy(&image, state.data + 9 * 4, 4);
    memcpy(&rows, state.data + 43 * 4, 4);
    /* The plane shader loads both heights in one uniform packet. */
    memcpy(&count, state.data + (state.bytes == INDEX_STATE_BYTES ? 44 : 45) * 4, 4);
    unsigned cols = image & UINT16_MAX;
    if (!format && table.bytes != (uint64_t)4 * count) return 0;
    unsigned rank = y->dimensions + 1 - x->dimensions;
    unsigned cell = nbg_format_bits(x->format) / 8;
    unsigned width = cell == 8 ? 2 : 1;
    for (unsigned axis = 0; axis < x->dimensions; width *= x->sizes[axis++]) {
        if (width != cols || x->sizes[axis] != rows ||
            (format && memcmp(x[1].sizes, y->sizes + axis, rank * 4)) ||
            memcmp(x->sizes, y->sizes, axis * 4) ||
            memcmp(x->sizes + axis + 1, y->sizes + axis + rank, (x->dimensions - axis - 1) * 4)) continue;
        if (!matches(r, npu_encode_gather(r->canonical, x->dimensions, x->sizes, axis,
                                          rank, y->sizes + axis, count, x->format, format, table.data))) return 0;
        if (cell == 8) cell = 4;
        return shader_gather_run(x->logical_bytes / cell / cols / rows, rows, cols, count, cell, format,
                                 format ? r->input + x->logical_bytes : table.data, r->input, r->output);
    }
    return 0;
}

static int convert_bytes(const struct run *r)
{
    int narrow = r->x->format == 5;
    const struct nbg_tensor *byte = narrow ? r->y : r->x, *fixed = narrow ? r->x : r->y;
    int sign = byte->format == 3, mask = sign*128;
    if (!matches(r, npu_convert_bytes(r->canonical, byte->dimensions, byte->sizes, affine(byte),
                                      sign, fixed->fixed_position, narrow))) return 0;
    uint32_t multiplier = nbg_add_left(words(r, NBG_NN));
    float gain;
    memcpy(&gain, &multiplier, sizeof gain);
    for (size_t i = 0; i < byte->logical_bytes; ++i) {
        if (narrow) {
            int y = npu_output_code((int16_t)code(r->input+2*i) * gain) + byte->zero_point + mask;
            r->output[i] = (y < 0 ? 0 : y > 255 ? 255 : y) ^ mask;
        } else {
            int x = (r->input[i] ^ mask) - mask - byte->zero_point;
            int16_t y = npu_output_code(x * gain);
            memcpy(r->output+2*i, &y, 2);
        }
    }
    return 1;
}

static int convert(const struct run *r)
{
    int src = r->x[0].format == 1 ? -1 : r->x[0].fixed_position;
    int dst = r->y[0].format == 1 ? -1 : r->y[0].fixed_position;
    struct nbg_span desc;
    if (!nbg_model_section(&r->model, NBG_NN, &desc) || desc.bytes < 192) return 0;
    uint32_t lower;
    memcpy(&lower, desc.data + 30 * 4, sizeof lower);
    const struct nbg_tensor *input = r->x;
    size_t bytes = lower ? npu_convert(r->canonical, input->dimensions, input->sizes, src, dst) :
        npu_activation(r->canonical, NPU_RELU, input->dimensions, input->sizes, src, dst);
    if (!matches(r, bytes)) return 0;
    uint32_t bits = (127u + (src < 0 ? dst : -src)) << 23;
    float scale;
    memcpy(&scale, &bits, sizeof scale);
    for (size_t i = 0; i < r->x[0].logical_bytes; i += 2) {
        uint16_t x = code(r->input + i);
        if (src < 0 && (x & 0x7c00) == 0x7c00) return 0;
        if (!lower && (x & 0x8000)) x = 0;
        int16_t result = src < 0 ? npu_output_code(sp_half(x) * scale) :
                         shader_narrow((int16_t)x * scale);
        /* SP stores preserve the sign when flushing tiny halves. */
        if (dst < 0 && !result && (int16_t)x < 0) result = INT16_MIN;
        memcpy(r->output + i, &result, 2);
    }
    return 1;
}

/* Execute external one-column NT tiles only after a canonical match. */
static int copy_tiles(const struct run *r, const uint8_t *fill)
{
    const uint32_t *d = words(r, NBG_NN), *patch = words(r, NBG_PATCH) + 7;
    for (unsigned k = 0; k < r->model.sections[NBG_NN].bytes/192; ++k, d += 48, patch += 21) {
        const uint8_t *src = (patch[9] == 6 ? fill : patch[9] == 2 ? r->output : r->input) + patch[11];
        if (patch[9] == 1)
            for (unsigned i = 0; i < patch[10]; ++i) src += r->x[i].logical_bytes;
        uint8_t *dst = r->output + patch[18];
        unsigned in = (d[16] >> 16) | (d[11] >> 12 << 16);
        unsigned out = (d[8] >> 16) | (d[12] >> 12 << 16);
        unsigned pitch = (d[16] & 65535) | ((d[11] & 4095) << 16);
        for (unsigned c = 0; c < d[4]; ++c)
            for (unsigned i = 0; i < d[1] >> 19; ++i)
                memcpy(dst + c*out + i*d[5], src + c*in + i*pitch, d[5]);
    }
    return 1;
}

static int windows_bytes(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_span row;
    struct npu_sampling s;
    if (x->dimensions != 4 || y->dimensions != 4 ||
        !nbg_model_table(&r->model, NBG_DYNA_IO_TABLE, 0, &row) || row.bytes < sizeof s) return 0;
    memcpy(&s, row.data + row.bytes - sizeof s, sizeof s);
    unsigned w = y->sizes[0], h = y->sizes[1], fill = row.bytes == sizeof s ? 0 : row.data[0];
    if (!matches(r, npu_windows_bytes(r->canonical, x->sizes, w, h, s, affine(x), x->format == 3, fill)))
        return 0;
    return copy_tiles(r, row.data);
}

static int reverse_slice(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_span state;
    if (!nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        state.bytes != SCAN_STATE_WORDS*4) return 0;
    uint32_t params[3];
    memcpy(params, state.data + (6 + 5*6 + 1)*4, sizeof params);
    unsigned axis = params[0], first = params[1];
    int32_t step = params[2];
    struct npu_affine q = affine(x);
    if (axis >= y->dimensions || !matches(r, npu_slice_axis(r->canonical, x->dimensions, x->sizes,
            axis, first, y->sizes[axis], step, x->format, x->quantization ? &q : NULL))) return 0;
    size_t cell = nbg_format_bits(x->format)/8;
    for (unsigned i = 0; i < axis; ++i) cell *= x->sizes[i];
    uint8_t *dst = r->output;
    for (size_t b = 0; b < x->logical_bytes; b += cell*x->sizes[axis])
        for (unsigned i = 0; i < y->sizes[axis]; ++i, dst += cell)
            memcpy(dst, r->input + b + (first + i*step)*cell, cell);
    return 1;
}

static int slice_axis(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_span nn;
    struct nbg_patch src;
    uint32_t d[17];
    if (x->dimensions != y->dimensions || !nbg_model_patch(&r->model, 2, &src) ||
        !nbg_model_section(&r->model, NBG_NN, &nn) || nn.bytes < sizeof d) return 0;
    memcpy(d, nn.data, sizeof d);
    unsigned axis = 0;
    uint32_t cell = nbg_format_bits(x->format) / 8;
    while (axis+1 < x->dimensions && x->sizes[axis] == y->sizes[axis])
        cell *= x->sizes[axis++];
    /* A packed run uses its own length as the source row pitch. */
    uint32_t pitch = (d[16] & 65535) | ((d[11] & 4095) << 16);
    struct npu_affine q = affine(x);
    if (!cell || !matches(r, npu_slice_axis(r->canonical, x->dimensions, x->sizes, axis,
            src.source_offset / cell, y->sizes[axis], pitch == d[5] ? 1 : pitch / cell,
            x->format, x->quantization ? &q : NULL))) return 0;
    return copy_tiles(r, NULL);
}

static int slice_channels(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_patch src;
    if (x->dimensions != 4 || y->dimensions != 4 || !x->logical_bytes ||
        !nbg_model_patch(&r->model, 2, &src)) return 0;
    uint32_t plane = x->sizes[0] * x->sizes[1];
    if (!plane || !matches(r, npu_slice_channels(r->canonical, x->sizes, src.source_offset / plane,
                                                 y->sizes[2], affine(x), x->format == 3))) return 0;
    memcpy(r->output, r->input + src.source_offset, y->logical_bytes);
    return 1;
}

static int pad_channels(const struct run *r)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_span row;
    struct nbg_patch dst;
    if (r->model.header.input_count != 1 || x->dimensions != 4 || y->dimensions != 4 ||
        x->sizes[3] != 1 || !x->logical_bytes || y->sizes[2] < x->sizes[2] ||
        !nbg_model_table(&r->model, NBG_DYNA_IO_TABLE, 0, &row) || !row.bytes ||
        !nbg_model_patch(&r->model, 3, &dst)) return 0;
    uint32_t plane = x->sizes[0] * x->sizes[1], extra = y->sizes[2] - x->sizes[2];
    if (!plane || dst.source_offset / plane > extra) return 0;
    uint32_t before = dst.source_offset / plane;
    struct npu_affine q = {.zero = x->zero_point};
    memcpy(&q.scale, &x->scale_bits, 4);
    if (!matches(r, npu_pad_channels(r->canonical, x->sizes, before, extra-before, q,
                                     x->format == 3, row.data[0]))) return 0;
    memset(r->output, row.data[0], y->logical_bytes);
    memcpy(r->output + dst.source_offset, r->input, x->logical_bytes);
    return 1;
}

static float add_compensated(float a, float b, float *error)
{
    float sum = arithmetic_operand(a + b);
    float v = arithmetic_operand(sum - a);
    float hi = arithmetic_operand(a - arithmetic_operand(sum - v));
    float lo = arithmetic_operand(b - v);
    *error = arithmetic_operand(*error + arithmetic_operand(hi + lo));
    return sum;
}

static float row_round(float x, enum npu_reduction op)
{
    if (op == ROW_SOFTMAX_F16) return (_Float16)x;
    if (op == ROW_SOFTMAX_BF16) {
        uint32_t bits = (uint32_t)bfloat16(x) << 16;
        memcpy(&x, &bits, 4);
    }
    return x;
}

static int softmax_q31(struct run *r)
{
    struct nbg_span state, coeff;
    if (r->model.header.input_count != 1 ||
        !nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) || state.bytes != SOFTMAX_Q31_STATE_BYTES ||
        !nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &coeff) || coeff.bytes != 1024) return 0;
    uint32_t cols, table[256];
    memcpy(&cols, state.data + 8*4, 4);
    int sign = r->x->format == 3;
    int wide = r->y->format == EX_I16;
    int row = r->x->dimensions != r->y->dimensions || r->x->sizes[0] != r->y->sizes[0];
    if (!cols || !matches(r, npu_softmax_q31(r->canonical, r->x->dimensions, r->x->sizes,
                                             affine(r->x), sign, cols, row, wide))) return 0;
    memcpy(table, coeff.data, sizeof table);
    for (size_t i = 0; i < r->x->logical_bytes; i += cols)
        softmax_q31_row(table, cols, sign, wide, r->input + i, r->output + i*(1 + wide));
    return 1;
}

static int softmax_f32(const struct run *r, enum npu_reduction op)
{
    const struct nbg_tensor *x = r->x;
    struct nbg_span state;
    if (!nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        state.bytes != (op == ROW_SOFTMAX ? SHADER_REDUCE_STATE_BYTES : SHADER_ROUND_STATE_BYTES)) return 0;
    uint32_t stride;
    memcpy(&stride, state.data + 8*4, 4); /* input row pitch */
    if (stride % 4 || !matches(r, npu_softmax_f32(r->canonical, op, x->dimensions, x->sizes, stride/4))) return 0;
    for (size_t row = 0; row < x->logical_bytes; row += stride) {
        float peak = -0x1.fffffep127f, sum = 0, error = 0;
        for (size_t j = row; j < row + stride; j += 4) {
            float v;
            memcpy(&v, r->input+j, 4);
            if (!score(v)) return 0;
            if (arithmetic_operand(v) > peak) peak = arithmetic_operand(v);
        }
        for (size_t j = row; j < row + stride; j += 4) {
            float v;
            memcpy(&v, r->input+j, 4);
            v = row_round(arithmetic_operand(arithmetic_operand(v) - peak), op);
            v = row_round(shader_expression_exp(v), op);
            sum = add_compensated(sum, v, &error);
            memcpy(r->output+j, &v, 4);
        }
        sum = row_round(arithmetic_operand(sum + error), op);
        if (sum < 1) sum = 1;
        for (size_t j = row; j < row + stride; j += 4) {
            float v;
            memcpy(&v, r->output+j, 4);
            v = arithmetic_operand(v / sum);
            memcpy(r->output+j, &v, 4);
        }
    }
    return 1;
}

static int topk(const struct run *r)
{
    const struct nbg_tensor *x = r->x;
    struct nbg_span state;
    if (!nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        state.bytes != TOPK_STATE_WORDS*4) return 0;
    uint32_t params[3];
    memcpy(params, state.data + (6 + 5*6 + 1)*4, sizeof params);
    unsigned axis = params[0], largest = params[1], k = params[2];
    if (!matches(r, npu_topk(r->canonical, x->format, x->dimensions, x->sizes, axis, k, largest))) return 0;
    size_t cell = expression_cell(x->format), inner = 1, length = x->sizes[axis];
    for (unsigned i = 0; i < axis; ++i) inner *= x->sizes[i];
    uint64_t sign = UINT64_C(1) << (cell*8-1);
    for (size_t row = 0; row < x->logical_bytes / cell / length; ++row) {
        size_t base = row/inner*length*inner + row%inner;
        uint8_t *out = r->output + (row/inner*k*inner + row%inner)*8;
        uint64_t prior = 0;
        size_t start = 0;
        for (size_t i = 0; i < k; ++i) {
            uint64_t best = UINT64_MAX, index = length;
            for (size_t j = 0; j < length; ++j) {
                uint64_t v = 0;
                memcpy(&v, r->input + (base + j*inner)*cell, cell);
                if (x->format == EX_F32) {
                    if ((v & (sign-1)) > 0x7f800000) return 0;
                    if (v & sign) v = (uint32_t)(sign-v);
                }
                if (expression_signed(x->format) || x->format == EX_F32) v ^= sign;
                if (largest) v = ~v;
                if (v < prior || (v == prior && j < start)) continue;
                if (index == length || v < best) {
                    best = v;
                    index = j;
                }
            }
            memcpy(out + i*inner*8, &index, 8);
            prior = best;
            start = index+1;
        }
    }
    return 1;
}

static int compact(const struct run *r)
{
    uint32_t length = r->x->sizes[0];
    if (!matches(r, npu_compact(r->canonical, length))) return 0;
    uint32_t used = 0;
    for (uint32_t i = 0; i < length; ++i) {
        uint32_t flag;
        memcpy(&flag, r->input + 4*i, sizeof flag);
        if (flag) memcpy(r->output + 4*used++, &i, sizeof i);
    }
    memset(r->output + 4*used, 0, 4*(length - used));
    return 1;
}

static int scan(const struct run *r, int reduce, int product)
{
    const struct nbg_tensor *x = r->x;
    struct nbg_span state;
    if (!nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state) ||
        state.bytes != SCAN_STATE_WORDS*4) return 0;
    /* The final uniform records the axis (or inner > 1 for ReduceSum) and scan flags. */
    uint32_t params[3];
    memcpy(params, state.data + (6 + 5*6 + 1)*4, sizeof params);
    unsigned axis = params[0], reverse = params[1], exclusive = params[2];
    uint32_t inner = axis ? axis : 1;
    if (reduce && (product || axis == 1 || reverse || exclusive)) return 0;
    size_t bytes = reduce ? npu_reduce_sum_inner(r->canonical, x->format, x->dimensions, x->sizes,
                                                 r->y->dimensions, r->y->sizes, inner) :
                            npu_scan(r->canonical, x->format, x->dimensions, x->sizes, axis, reverse, exclusive, product);
    if (!matches(r, bytes)) return 0;
    size_t cell = expression_cell(x->format), stride = cell;
    size_t length = reduce ? x->logical_bytes / r->y->logical_bytes : x->sizes[axis];
    if (reduce) stride *= inner;
    else for (unsigned i = 0; i < axis; ++i) stride *= x->sizes[i];
    for (size_t row = 0; row < x->logical_bytes; row += length*stride) {
        for (size_t col = 0; col < stride; col += cell) {
            uint64_t acc = product ? 1 : 0;
            float value = product ? 1.f : 0.f;
            for (size_t i = 0; i < length; ++i) {
                size_t j = row + col + (reverse ? length-1-i : i)*stride;
                if (x->format == EX_F32) {
                    float a, prior = value;
                    memcpy(&a, r->input+j, 4);
                    value = arithmetic_operand(product ? value * arithmetic_operand(a)
                                                       : value + arithmetic_operand(a));
                    if (!__builtin_isfinite(exclusive ? prior : value)) return 0;
                    memcpy(r->output+j, exclusive ? &prior : &value, 4);
                } else {
                    uint64_t a = 0, prior = acc;
                    memcpy(&a, r->input+j, cell);
                    acc = product ? acc * a : acc + a;
                    if (!reduce) memcpy(r->output+j, exclusive ? &prior : &acc, cell);
                }
            }
            if (reduce) memcpy(r->output + row/length + col, &acc, cell);
        }
    }
    return 1;
}

static int reduce_f32(const struct run *r, enum npu_reduction op)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_span state;
    if (!nbg_model_table(&r->model, NBG_LOAD_STATES_TABLE, 1, &state)) return 0;
    uint32_t inner = 1;
    if (state.bytes == SHADER_REDUCE_INDEX_STATE_BYTES) {
        memcpy(&inner, state.data + (6 + 5*6 + 1)*4, 4);
        if (inner <= 1) return 0;
    } else if (state.bytes != SHADER_REDUCE_STATE_BYTES) return 0;
    if (!matches(r, npu_reduce_f32_inner(r->canonical, op, x->dimensions, x->sizes,
                                         y->dimensions, y->sizes, inner))) return 0;
    int index = op >= REDUCE_ARGMAX;
    size_t rows = y->logical_bytes / (index ? 8 : 4), cols = x->logical_bytes / 4 / rows;
    size_t outer = rows / inner;
    for (size_t o = 0; o < outer; ++o) {
        for (size_t k = 0; k < inner; ++k) {
            uint64_t best = 0;
            float value = 0, error = 0;
            for (size_t i = 0; i < cols; ++i) {
                float input;
                memcpy(&input, r->input + 4*((o*cols + i)*inner + k), 4);
                if (index) {
                    if (__builtin_isnan(input)) return 0;
                    if (!i || (op == REDUCE_ARGMIN || op == REDUCE_ARGMIN_LAST ? input < value : input > value) ||
                        (op >= REDUCE_ARGMAX_LAST && input == value)) {
                        value = input;
                        best = i;
                    }
                    continue;
                }
                if (op == REDUCE_MIN || op == REDUCE_MAX ? !score(input) : !__builtin_isfinite(input)) return 0;
                if (!i) { value = input; continue; }
                float a = arithmetic_operand(value), b = arithmetic_operand(input);
                if (op <= REDUCE_MEAN) {
                    value = add_compensated(a, b, &error);
                } else if (op == REDUCE_PROD) {
                    value = arithmetic_operand(a * b);
                    if (!__builtin_isfinite(value)) return 0;
                } else if (op == REDUCE_MIN ? value > input : value < input) value = input;
            }
            if (cols > 1 && op <= REDUCE_MEAN) {
                value = arithmetic_operand(value + error);
                if (op == REDUCE_MEAN) value = arithmetic_operand(value * (1.f / cols));
                if (!__builtin_isfinite(value)) return 0;
            }
            size_t out = o*inner + k;
            if (index) memcpy(r->output + 8*out, &best, 8);
            else memcpy(r->output + 4*out, &value, 4);
        }
    }
    return 1;
}

static int reduce(const struct run *r, enum npu_reduction op)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    if (!matches(r, npu_reduce(r->canonical, op, x->dimensions, x->sizes, y->dimensions, y->sizes))) return 0;
    unsigned cols = x->logical_bytes / y->logical_bytes;
    float gain = op == REDUCE_MEAN ? 1.f / cols : 1;
    const uint8_t *src = r->input;
    for (unsigned row = 0; row < y->logical_bytes / 2; ++row) {
        float value = 0;
        /* Each 127-column tile starts a new group of 16 lanes. */
        for (unsigned tile = 0; tile < cols; tile += 127) {
            unsigned end = tile + 127 < cols ? tile + 127 : cols;
            for (unsigned start = tile; start < end; start += 16) {
                float lanes[16] = {0};
                float best = 0;
                for (unsigned i = 0; i < 16 && start + i < end; ++i, src += 2) {
                    uint16_t h;
                    memcpy(&h, src, 2);
                    if ((h & 0x7c00) == 0x7c00) return 0;
                    float v = sp_half(h);
                    if (op <= REDUCE_MEAN) lanes[i] = v;
                    else {
                        if (!v && h >> 15) v = -0.f;
                        if (op == REDUCE_MIN) v = -v;
                        if (!i || v > best || (!v && !best && !__builtin_signbit(v))) best = v;
                    }
                }
                /* A733 Max chooses +0 on a signed-zero tie. Min applies
                 * the same comparison to negated operands. */
                if (op <= REDUCE_MEAN) value += sp_sum16(lanes);
                else if (!start || best > value || (!best && !value && !__builtin_signbit(best))) value = best;
            }
        }
        uint16_t result = sp_narrow(op == REDUCE_MIN ? -value : value * gain);
        memcpy(r->output + 2*row, &result, 2);
    }
    return 1;
}

static int mean_bytes(const struct run *r, int away)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    int sign = x->format == 3;
    if (!matches(r, npu_mean_bytes(r->canonical, x->sizes, affine(x), affine(y), sign, away))) return 0;
    unsigned area = x->sizes[0]*x->sizes[1];
    if (away && !r->model.sections[NBG_NN].bytes) {
        const uint8_t *src = r->input;
        int half = area/2;
        for (unsigned c = 0; c < x->sizes[2]; ++c) {
            int sum = 0;
            for (unsigned i = 0; i < area; ++i, ++src) sum += sign ? (int8_t)*src : *src;
            r->output[c] = (sum < 0 ? sum - half : sum + half) / (int)area;
        }
        return 1;
    }
    /* The store pass packs its scale in the same fields as Add input A. */
    uint32_t multiplier = nbg_add_left(words(r, NBG_NN) + 48);
    float gain;
    memcpy(&gain, &multiplier, sizeof gain);
    const uint8_t *src = r->input;
    int mask = 128*sign, xz = away ? 0 : x->zero_point, yz = away ? 0 : y->zero_point;
    for (unsigned c = 0; c < x->sizes[2]; ++c) {
        int sum = 0;
        for (unsigned i = 0; i < area; ++i) sum += (*src++ ^ mask) - mask - xz;
        int value = npu_output_code(sum * gain) + yz + mask;
        r->output[c] = (value < 0 ? 0 : value > 255 ? 255 : value) ^ mask;
    }
    return 1;
}

static int transpose_bytes(const struct run *r)
{
    struct nbg_span nn;
    uint32_t d[17];
    if (!nbg_model_section(&r->model, NBG_NN, &nn) || nn.bytes < sizeof d) return 0;
    memcpy(d, nn.data, sizeof d);
    /* Every tile records the row and plane strides of the full matrix. */
    uint32_t src = (d[16] & 65535) | ((d[11] & 4095) << 16);
    uint32_t plane = (d[16] >> 16) | (d[11] >> 12 << 16), cell = d[5];
    const struct nbg_tensor *x = r->x, *y = r->y;
    uint32_t bytes = nbg_format_bits(x->format) / 8;
    struct npu_affine q = affine(x);
    if (!plane || x->logical_bytes % plane || !cell || src % cell || !bytes || cell % bytes ||
        !matches(r, npu_transpose(r->canonical, x->dimensions, x->sizes,
                                  x->logical_bytes / plane, src / cell, cell / bytes,
                                  y->dimensions, y->sizes, x->format, x->quantization ? &q : NULL))) return 0;
    const uint32_t *tile = words(r, NBG_NN), *patch = words(r, NBG_PATCH) + 7;
    for (unsigned k = 0; k < nn.bytes/192; ++k, tile += 48, patch += 21) {
        uint32_t dst = (tile[17] & 65535) | ((tile[12] & 4095) << 16);
        for (uint32_t p = 0; p < tile[4]; ++p)
            for (uint32_t i = 0; i < tile[1] >> 19; ++i)
                for (uint32_t j = 0; j < ((tile[1] >> 6) & 8191); ++j)
                    memcpy(r->output + patch[18] + p*plane + j*dst + i*cell,
                           r->input + patch[11] + p*plane + i*src + j*cell, cell);
    }
    return 1;
}

static int unary_bytes(const struct run *r, int lookup)
{
    const struct nbg_tensor *x = r->x, *y = r->y;
    struct nbg_span table;
    uint8_t codes[256];
    if (!nbg_model_table(&r->model, NBG_COEFF_TABLE, 0, &table) || table.bytes != 4 * ACT_WORDS ||
        !activation_byte_decode(table.data, codes)) return 0;
    /* Lookup codes are model data. Sigmoid must match its input affine. */
    size_t bytes = lookup ?
        npu_lookup_bytes(r->canonical, x->dimensions, x->sizes, affine(x), x->format == 3,
                         affine(y), y->format == 3, codes) :
        npu_sigmoid_bytes(r->canonical, x->dimensions, x->sizes, affine(x), x->format == 3);
    if (!matches(r, bytes)) return 0;
    for (uint32_t i = 0; i < x->logical_bytes; ++i) r->output[i] = codes[r->input[i]];
    return 1;
}

static int concat(const struct run *r)
{
    const struct nbg_tensor *y = r->y;
    unsigned rank = y->dimensions, count = r->model.header.input_count, axis = 0;
    uint32_t shapes[6 * NPU_CONCAT_INPUTS];
    /* The first live tensor identifies the axis even when constants precede it. */
    while (axis + 1 < rank && r->x->sizes[axis] == y->sizes[axis]) ++axis;
    struct nbg_span section, data = {0};
    uint32_t embedded[NPU_CONCAT_INPUTS] = {0}, mask = 0;
    if (r->model.sections[NBG_DYNA_IO].bytes) {
        if (!nbg_model_section(&r->model, NBG_DYNA_IO, &section) || section.bytes < sizeof embedded ||
            !nbg_model_table(&r->model, NBG_DYNA_IO_TABLE, 0, &data)) return 0;
        memcpy(embedded, section.data, sizeof embedded);
    }
    for (unsigned i = 0, port = 0; i < NPU_CONCAT_INPUTS; ++i) {
        uint32_t *s = shapes + i*rank;
        if (embedded[i]) {
            memcpy(s, y->sizes, rank * sizeof *s);
            s[axis] = embedded[i];
            mask |= 1u << i;
            ++count;
        } else {
            if (port == r->model.header.input_count) break;
            if (r->x[port].dimensions != rank) return 0;
            memcpy(s, r->x[port++].sizes, rank * sizeof *s);
        }
    }
    if (data.data) {
        struct npu_affine q = affine(y);
        if (!matches(r, npu_concat_data(r->canonical, rank, axis, count, shapes, y->format,
                                        y->quantization ? &q : NULL, mask, data))) return 0;
        return copy_tiles(r, data.data);
    }
    struct npu_affine q[NPU_CONCAT_INPUTS + 1];
    int sign = y->format == 3;
    size_t encoded;
    switch (y->quantization) {
    case 0: encoded = npu_concat_typed(r->canonical, rank, axis, count, shapes, y->format); break;
    case 1: encoded = npu_concat_q(r->canonical, rank, axis, count, shapes, y->fixed_position); break;
    case 2:
        for (unsigned i = 0; i < count; ++i) q[i] = affine(r->x + i);
        q[count] = affine(y);
        encoded = npu_concat_affine(r->canonical, rank, axis, count, shapes, q, sign);
        break;
    default: return 0;
    }
    if (!matches(r, encoded)) return 0;
    if (r->model.sections[NBG_COEFF].bytes) {
        /* A changed affine consumes a contiguous run. The hardware
         * multiplies the centered code and rounds once before adding zy. */
        unsigned mask = sign ? 128 : 0;
        size_t pos = 0;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t weight, gain;
            if (!npu_affine_gain(q[i].scale, q[count].scale, sign, &weight, &gain)) return 0;
            for (uint32_t j = 0; j < r->x[i].logical_bytes; ++j, ++pos) {
                int x = (int)(r->input[pos] ^ mask) - (int)mask - q[i].zero;
                int64_t v = npu_rescale(x * (int)weight, gain) + q[count].zero + mask;
                r->output[pos] = (v < 0 ? 0 : v > 255 ? 255 : v) ^ mask;
            }
        }
        return 1;
    }
    size_t outer = 1;
    for (unsigned i = axis + 1; i < rank; ++i) outer *= y->sizes[i];
    size_t written = 0;
    for (size_t j = 0; j < outer; ++j) {
        const uint8_t *src = r->input;
        for (unsigned i = 0; i < count; ++i) {
            size_t bytes = r->x[i].logical_bytes / outer;
            memcpy(r->output + written, src + j * bytes, bytes);
            written += bytes;
            src += r->x[i].logical_bytes;
        }
    }
    return 1;
}

int npu_emulate_buffer(struct npu_workspace *work, struct npu_buffer canonical,
                       const void *graph, size_t bytes, const void *input, size_t in_bytes,
                       void *output, size_t out_bytes, const struct npu_cancel *cancel, enum npu_sin_mode mode)
{
    if (!work || (!input && in_bytes) || !output || !canonical.words) return 0;
    struct npu_buffer standalone = {work->standalone, sizeof work->standalone};
    if (canonical.bytes > standalone.bytes) standalone = canonical;
    if (bytes > standalone.bytes) return 0;
    struct run r = {.work=&work->decoded,.canonical=canonical,.input=input,.output=output};
    const struct nbg_model_header *h = &r.model.header;
    struct nbg_operation op;
    if (npu_emulator_open(graph, bytes, &r.model) != NBG_DECODE_OK ||
        h->input_count > 8 || !h->output_count || h->output_count > 4 ||
        !tensors(&r.model, NBG_INPUT, r.x, h->input_count, in_bytes) ||
        !tensors(&r.model, NBG_OUTPUT, r.y, h->output_count, out_bytes) ||
        !nbg_model_operation(&r.model, 1, &op)) return 0;

    /* Only canonical constant transfers can execute without inputs. */
    if (!h->input_count) {
        struct nbg_span data;
        struct npu_affine q = affine(r.y);
        r.canonical = standalone;
        return h->output_count == 1 && nbg_model_table(&r.model, NBG_DYNA_IO_TABLE, 0, &data) &&
               matches(&r, npu_constant(standalone, r.y->dimensions, r.y->sizes, r.y->format,
                                        r.y->quantization ? &q : NULL, data)) && copy_tiles(&r, data.data);
    }

    /* Network names select a candidate. Each path still checks a full
     * canonical rebuild before evaluating the input. */
    struct nbg_span network;
    if (h->version == NBG_MODEL_DIRECTORY_VERSION && h->output_count == 1 &&
        nbg_model_section(&r.model, NBG_NETWORK_INFO, &network) && network.bytes >= 16) {
        struct nbg_span layer;
        if (op.kind == 2 && h->input_count == 1 && h->layer_count == 1 &&
            nbg_model_section(&r.model, NBG_LAYER, &layer) && layer.bytes >= sizeof "ConvRequant" &&
            !memcmp(layer.data, "ConvRequant", sizeof "ConvRequant")) return conv_requant(&r);
        r.canonical = standalone;
        if (op.kind == 1 && nbg_model_section(&r.model, NBG_LAYER, &layer) &&
            layer.bytes >= sizeof "TensorGather") {
            if (!memcmp(layer.data, "Cast", sizeof "Cast")) return cast(&r);
            if (!memcmp(layer.data, "RequantU8", sizeof "RequantU8")) return requant_bytes(&r, 0);
            if (!memcmp(layer.data, "RequantI8", sizeof "RequantI8")) return requant_bytes(&r, 1);
            if (!memcmp(layer.data, "AveragePool", sizeof "AveragePool")) return mean_bytes(&r, 1);
            if (!memcmp(layer.data, "Spatial", sizeof "Spatial")) return spatial(&r);
            if (!memcmp(layer.data, "Product", sizeof "Product")) return product(&r, 0);
            if (!memcmp(layer.data, "ProductBias", sizeof "ProductBias")) return product(&r, 1);
            if (!memcmp(layer.data, "SoftmaxQ31", sizeof "SoftmaxQ31")) return softmax_q31(&r);
            if (!memcmp(layer.data, "TopK", sizeof "TopK")) return topk(&r);
            if (!memcmp(layer.data, "Slice", sizeof "Slice")) return reverse_slice(&r);
            if (!memcmp(layer.data, "Compact", sizeof "Compact")) return compact(&r);
            if (!memcmp(layer.data, "CumSum", sizeof "CumSum")) return scan(&r, 0, 0);
            if (!memcmp(layer.data, "CumProd", sizeof "CumProd")) return scan(&r, 0, 1);
            if (!memcmp(layer.data, "ReduceSum", sizeof "ReduceSum")) return scan(&r, 1, 0);
            if (!memcmp(layer.data, "Expression", sizeof "Expression")) return expression(&r);
            if (!memcmp(layer.data, "Scatter", sizeof "Scatter")) return scatter(&r);
            if (!memcmp(layer.data, "GatherCells", sizeof "GatherCells")) return indexed(&r, 1);
            if (!memcmp(layer.data, "GatherND", sizeof "GatherND")) return indexed(&r, 0);
            if (!memcmp(layer.data, "TensorGather", sizeof "TensorGather")) return gather(&r);
            if (h->input_count == 1 && r.x->format == EX_F32)
                for (unsigned i = 0; i <= ROW_SOFTMAX_BF16; ++i)
                    if (!memcmp(layer.data, npu_reductions[i], sizeof npu_reductions[i]))
                        return i >= ROW_SOFTMAX ? softmax_f32(&r, i) : reduce_f32(&r, i);
        }
        if (!memcmp(network.data, "concat_NCHW", sizeof "concat_NCHW")) return concat(&r);
        if (h->input_count == 1 && !memcmp(network.data, "windows_NCHW", sizeof "windows_NCHW"))
            return windows_bytes(&r);
        if (h->input_count == 1 && !memcmp(network.data, "slice_axis_NCHW", sizeof "slice_axis_NCHW"))
            return slice_axis(&r);
        if (h->input_count == 1 && !memcmp(network.data, "slice_NCHW", sizeof "slice_NCHW"))
            return slice_channels(&r);
        if (h->input_count == 1 && !memcmp(network.data, "bitcast_NCHW", sizeof "bitcast_NCHW"))
            return matches(&r, npu_bitcast(r.canonical, r.x->dimensions, r.x->sizes,
                                           r.x->format, r.y->format)) && copy_tiles(&r, NULL);
        if (h->input_count == 1 && !memcmp(network.data, "expand_NCHW", sizeof "expand_NCHW"))
            return matches(&r, npu_expand(r.canonical, r.x->dimensions, r.x->sizes,
                                          r.y->dimensions, r.y->sizes, r.x->format)) && copy_tiles(&r, NULL);
        if (h->input_count == 1 && !memcmp(network.data, "transpose_NCHW", sizeof "transpose_NCHW"))
            return transpose_bytes(&r);
        if (h->input_count == 1 && r.x->format == 1)
            for (unsigned i = 0; i <= REDUCE_MIN; ++i)
                if (!memcmp(network.data, npu_reductions[i], sizeof npu_reductions[i])) return reduce(&r, i);
        if (h->input_count == 1 && !memcmp(network.data, "mean_NCHW", sizeof "mean_NCHW"))
            return mean_bytes(&r, 0);
        if (h->input_count == 1 && !memcmp(network.data, "avgpool_NCHW", sizeof "avgpool_NCHW"))
            return mean_bytes(&r, 1);
        if (h->input_count == 1 && !memcmp(network.data, "sigmoid_NCHW", sizeof "sigmoid_NCHW"))
            return unary_bytes(&r, 0);
        if (h->input_count == 1 && !memcmp(network.data, "lookup_NCHW", sizeof "lookup_NCHW"))
            return unary_bytes(&r, 1);
        r.canonical = canonical;
    }
    /* An external NT copy patches the command and two pointers. GLU
     * and projection loads also patch an SRAM ring end. */
    if (h->version == NBG_MODEL_DIRECTORY_VERSION && op.kind == 8 &&
        op.patch_count == 3 && h->output_count == 1) {
        r.canonical = standalone;
        if (r.model.sections[NBG_DYNA_IO].bytes) return pad_channels(&r);
        return concat(&r);
    }
    if (h->input_count > 3 && (h->input_count != 8 || h->output_count != 3)) return 0;
    if (h->version != NBG_MODEL_DIRECTORY_VERSION ||
        ((r.x->format == 2 || r.x->format == 3) && r.model.sections[NBG_MEMORY_POOL].bytes))
        return npu_legacy(work, &r.model, input, output, cancel);
    unsigned rows = r.x[0].sizes[1], cols = r.x[0].sizes[0], fraction = r.y[0].fixed_position;
    if (h->input_count == 8) return attention(&r);
    if (h->output_count > 2)
        return h->output_count == 4 && h->input_count == 1 && feedforward(&r, 1);
    /* GLU can read the two halves directly or through two NT slices. */
    if (h->input_count == 1 && r.x[0].dimensions == 2 && r.x[0].format == 5 &&
        !r.model.sections[NBG_COEFF_TABLE].bytes &&
        (op.kind == 8 || (op.kind == 6 && h->operation_count == 2 && op.patch_count == 4)))
        return matches(&r, npu_glu(r.canonical, rows, cols, r.x[0].fixed_position, fraction)) &&
               npu_glu_evaluate(rows, cols, r.x[0].fixed_position, fraction, input, output);
    if (op.kind == 6 && h->input_count == 1 && h->layer_count == 1) {
        /* Softmax may need multiple blocks. LayerNorm also needs the
         * coefficient scratch that overlaps the larger standalone span. */
        int bytes = r.x->format == 2 || r.x->format == 3;
        if (r.x->format != r.y->format || r.x->format == 1 || bytes) r.canonical = standalone;
        if ((bytes && r.y->format == 5) ||
            ((r.y->format == 2 || r.y->format == 3) && r.x->format == 5)) return convert_bytes(&r);
        if (r.x->format != r.y->format && !bytes) return convert(&r);
        return normalize(&r);
    }
    /* A resize may preserve the pixel count. Distinguish it by layer
     * before checking the whole canonical graph. */
    if (op.kind == 1 && h->input_count == 1 && r.x->dimensions == 4) {
        struct nbg_span layer;
        if (!nbg_model_section(&r.model, NBG_LAYER, &layer) || layer.bytes < 12) return 0;
        int kernel = !memcmp(layer.data, "Depthwise3", sizeof "Depthwise3") ? 3 :
                     !memcmp(layer.data, "Depthwise5", sizeof "Depthwise5") ? 5 : 0;
        if (kernel || !memcmp(layer.data, "DotProduct", sizeof "DotProduct")) {
            r.canonical = standalone;
            return dot_bytes(&r, kernel);
        }
        int bilinear = !memcmp(layer.data, "Bilinear2x", sizeof "Bilinear2x");
        if (bilinear || !memcmp(layer.data, "TensorScale", 12)) {
            unsigned channels = r.x->sizes[2], ow = r.y->sizes[0], oh = r.y->sizes[1];
            int half = r.x->format == 1;
            int sign = r.x->format == 3;
            enum resize_mode mode = bilinear ? (sign ? BILINEAR_I8 : BILINEAR_U8) :
                                    half ? NEAREST_HALF : NEAREST_BYTE;
            size_t bytes = bilinear ?
                npu_bilinear_bytes(r.canonical, cols, rows, channels, ow, oh, affine(r.x), sign) :
                half ? npu_resize_to(r.canonical, cols, rows, channels, ow, oh) :
                npu_resize_bytes(r.canonical, cols, rows, channels, ow, oh, affine(r.x), sign);
            return matches(&r, bytes) &&
                   shader_resize_evaluate(cols, rows, channels, ow, oh, mode, input, output);
        }
    }
    if ((r.x[0].format == 2 || r.x[0].format == 3) && h->input_count == 2 &&
        h->output_count == 1 && h->layer_count == 1)
        return binary_image(&r, op.kind == 1);
    if (r.x[0].format == 2 || r.x[0].format == 3) return convolution(&r);
    if (h->input_count == 3 && h->operation_count == 3) return arithmetic_chain(&r, op.kind);
    if (h->layer_count == 1 && (op.kind == 7 ||
        (h->input_count == 2 && (op.kind == 1 || op.kind == 2 || op.kind == 6)))) {
        r.canonical = standalone;
        /* MatMul uses input 0 as the dynamic kernel. Mul uses input 1.
         * Multi-layer networks can begin with the same operation. */
        if (op.kind == 2 && op.patch_count == 4) {
            struct nbg_patch kernel;
            if (!nbg_model_patch(&r.model, 2, &kernel)) return 0;
            if (kernel.index == 0) return matmul(&r);
        }
        return elementwise(&r, op.kind);
    }
    if (op.kind == 1 && h->input_count == 1 && r.model.sections[NBG_DYNA_IO].bytes) {
        int f = r.x[0].format == 1 ? -1 : r.x[0].fixed_position;
        return matches(&r, npu_reciprocal(r.canonical, r.x[0].dimensions, r.x[0].sizes, f)) &&
               shader_division_run(in_bytes / 2, f, input, output);
    }
    if (op.kind == 1 && h->input_count == 1 && r.x[0].format == 1) {
        if (in_bytes != out_bytes) return 0;
        struct nbg_span span;
        if (!nbg_model_table(&r.model, NBG_PPU_INSTR_TABLE, 0, &span)) return 0;
        enum shader_op op = span.bytes == shader_code_bytes(SHADER_FLOOR) ? SHADER_FLOOR :
                            span.bytes == shader_code_bytes(SHADER_REFERENCE_EXP) ? SHADER_REFERENCE_EXP :
                            span.bytes == shader_code_bytes(SHADER_EXP) ? SHADER_EXP :
                            span.bytes == shader_code_bytes(SHADER_SIN) ? SHADER_SIN : SHADER_REFERENCE_SIN;
        if (!matches(&r, npu_unary(r.canonical, op, r.x[0].dimensions, r.x[0].sizes))) return 0;
        for (size_t i = 0; i < out_bytes; i += 2) {
            int16_t result;
            if (!shader_evaluate(op, code(r.input + i), &result, mode)) return 0;
            memcpy(r.output + i, &result, 2);
        }
        return 1;
    }
    if (r.x[0].dimensions == 4) {
        if (h->input_count == 2) return subsample(&r, cancel);
        unsigned channels = r.x[0].sizes[2];
        struct nbg_span desc;
        uint32_t d[48];
        if (!nbg_model_section(&r.model, NBG_NN, &desc) || desc.bytes != sizeof d) return 0;
        memcpy(d, desc.data, sizeof d);
        if (r.x[0].format == 1 || (d[8] >> 12 & 15)) {
            int max = r.x[0].format == 1;
            unsigned k = 2 + (d[0] >> 29 & 1);
            struct npu_pool2d p = {max ? NPU_MAX_POOL : NPU_AVERAGE_POOL,cols,rows,channels,
                                 max ? k : d[0] >> 2 & 15, max ? k : d[8] >> 12 & 15,
                                 1 + (max ? d[31] >> 2 & 1 : d[20] >> 30 & 1),
                                 r.x[0].fixed_position, r.y[0].fixed_position, {0}};
            return matches(&r, npu_pool2d(r.canonical, p)) && npu_pool_evaluate(p, input, output);
        }
        struct npu_border b = {
            .left = (int)(d[18] >> 29 & 1) * 16 - (int)(d[4] >> 16 & 1) * 8 - (int)(d[2] & 7),
            .top = (int)(d[18] >> 30 & 1) * 16 - (int)(d[4] >> 17 & 1) * 8 - (int)(d[2] >> 3 & 7),
            .code = (int16_t)(d[15] >> 2)
        };
        b.right = (int)(d[3] >> 6 & 8191) - (int)(d[1] >> 6 & 8191) - b.left;
        b.bottom = (int)(d[3] >> 19) - (int)(d[1] >> 19) - b.top;
        return matches(&r, npu_pad_edges(r.canonical, cols, rows, channels, r.x[0].fixed_position, b)) &&
               npu_pad_evaluate(cols, rows, channels, b, input, output);
    }
    if (r.x[0].format == 0) {
        unsigned heads = r.x[0].sizes[2];
        return matches(&r, npu_relative_shift(r.canonical, heads, rows)) &&
               relative_run(heads, rows, input, output);
    }
    if (r.x[0].dimensions == 3) return op.kind == 8 && context(&r);
    if (r.x[0].dimensions != 2) return 0;
    if (op.kind == 8) {
        if (h->input_count == 2) return temporal(&r);
        return r.model.sections[NBG_COEFF_TABLE].bytes && projection(&r);
    }
    if (op.kind == 6 && h->input_count == 1)
        return (h->operation_count == 28 || h->operation_count == 30) && feedforward(&r, 0);
    if (op.kind == 2 && h->input_count == 3 && h->operation_count == 5)
        return matches(&r, npu_deep(r.canonical, rows, cols)) &&
               npu_deep_evaluate(rows, cols, words(&r, NBG_COEFF), input, output);
    return 0;
}

int npu_emulate_with_sin(struct npu_workspace *work, const void *graph, size_t bytes,
                         const void *input, size_t in_bytes, void *output, size_t out_bytes,
                         const struct npu_cancel *cancel, enum npu_sin_mode mode)
{
    if (!work) return 0;
    struct npu_buffer canonical = {work->decoded.canonical, sizeof work->decoded.canonical};
    return (mode == NPU_SIN_SDK || mode == NPU_SIN_DEVICE) && !npu_cancelled(cancel) &&
           npu_emulate_buffer(work, canonical, graph, bytes, input, in_bytes, output, out_bytes, cancel, mode) &&
           !npu_cancelled(cancel);
}

int npu_emulate(struct npu_workspace *work, const void *graph, size_t bytes, const void *input, size_t in_bytes,
                void *output, size_t out_bytes, const struct npu_cancel *cancel)
{
    return npu_emulate_with_sin(work, graph, bytes, input, in_bytes, output, out_bytes, cancel, NPU_SIN_SDK);
}
