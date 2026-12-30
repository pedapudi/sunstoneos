#ifndef SUNSTONE_NPU_ENCODING_H
#define SUNSTONE_NPU_ENCODING_H
#include "npucc.h"

enum { VISION_INPUT = 16, VISION_OUTPUT = 32, VISION_PROJECTION = 64 };
struct npu_vision_step {
    uint32_t src, dst, bytes;
    /* Zero pitches mean packed planes. The low four bits hold two
     * row counts, top then bottom, for clipped kernels up to 7x7. */
    uint32_t src_pitch, dst_pitch, height, halo;
    uint32_t ring_bytes; /* Shared allocation for channel banks or the result of several strips. */
    int encoded; /* The decoder compares the entire placed graph at the end. */
    uint32_t words[48];
    const uint8_t *coeff;
};
struct npu_vision_layout {
    uint32_t steps, kernels, links, input_scale, output_scale, output_rank;
    uint32_t residual; /* Add output zero + 1 for bands, UINT32_MAX for internal signed Adds. */
    uint32_t pieces; /* Partial SRAM stores without an immediate consumer. */
    uint32_t rgb; /* Interleave the three channels of the external input only. */
};
size_t npu_vision(struct npu_buffer out, struct npu_decode_workspace *, struct npu_vision_layout layout,
                  int (*next)(void *, struct npu_vision_step *), void *);

/* Host graphs can use a larger canonical buffer while decoding one bank at a time. */
int npu_emulate_buffer(struct npu_workspace *, struct npu_buffer canonical, const void *graph, size_t bytes,
                       const void *input, size_t in_bytes, void *output, size_t out_bytes,
                       const struct npu_cancel *, enum npu_sin_mode);

/* Up to eight sources precede the results. Equal-shape runtime inputs
 * come first, then packed constant spans in the same input format.
 * A constant supplies a scalar, a repeated row or the full image. All
 * repeated rows share one width and fit a 16-bit width and row count.
 * Each operand indexes an earlier value. Repeat the first index for unused operands.
 * EX_F16 rounds each node, saturates overflow and flushes subnormals
 * to +0. EX_F32 keeps finite binary32 values. Comparisons yield 0 or 1.
 * Div and reciprocal require nonzero denominators, sqrt nonnegative
 * inputs and rsqrt and log positive inputs after flushing subnormals.
 * Exp and log use native base-2 math and binary32 conversion constants.
 * Binary32 EX_FMOD (truncated), EX_MOD (LiteRT floor mod, keeping dividend
 * sign on exact zeros) and EX_FLOOR_MOD (ONNX floor mod, taking divisor
 * sign on exact zeros) handle NaN, infinite operands and zero divisors.
 * Where takes a comparison followed by the true and false alternatives.
 * EX_F32_MASK takes binary32 inputs and stores a final comparison as BOOL8.
 * Integer operands wrap to their declared width after each operation.
 * Integer comparisons store BOOL8. EX_BOOL takes boolean inputs.
 * EX_I32_SCALE multiplies an INT32 sum by a nonnegative finite FP32
 * gain and returns the ties-even integer clipped to [-255,255] as FP32. */
struct nbg_span;
struct nbg_tensor;
size_t npu_constant(struct npu_buffer, unsigned rank, const uint32_t *shape, unsigned format,
                    const struct npu_affine *q, struct nbg_span data);
/* Bit i selects an embedded tensor. Its bytes follow the earlier selected tensors. */
size_t npu_concat_data(struct npu_buffer, unsigned rank, unsigned axis, unsigned count,
                       const uint32_t *shapes, unsigned format, const struct npu_affine *q,
                       unsigned mask, struct nbg_span data);
size_t npu_spatial(struct npu_buffer, struct npu_spatial, const void *weights, size_t bytes);
/* 32-bit MatMul. A shared binary32 right matrix can include a final bias row. */
size_t npu_product(struct npu_buffer, unsigned na, const uint32_t *a, unsigned nb, const uint32_t *b,
                   const void *weights, unsigned format, int bias);
size_t npu_expression(struct npu_buffer, unsigned format, unsigned rank, const uint32_t *sizes,
                      unsigned runtime, const struct nbg_tensor *sources, unsigned constants,
                      const struct nbg_span *data, unsigned count, const struct shader_node *nodes);

/* Unit input scales and a binary16 store for Add and Sub. */
size_t npu_half_binary(struct npu_buffer, enum npu_op, unsigned na, const uint32_t *a,
                       unsigned nb, const uint32_t *b);

/* One byte port and one fixed INT16 port. Narrowing puts bytes at the output. */
size_t npu_convert_bytes(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                         struct npu_affine q, int sign, int fraction, int narrow);
int npu_affine_gain(float src, float dst, int sign, uint32_t *weight, uint32_t *gain);
/* Output planes run in (kernel row, kernel column, input channel) order.
 * A single tap also covers spatial padding and cropping. */
struct npu_sampling { uint32_t kw, kh, sx, sy, dx, dy; int32_t left, top; };
size_t npu_windows_bytes(struct npu_buffer, const uint32_t size[3], uint32_t width, uint32_t height,
                         struct npu_sampling, struct npu_affine, int sign, unsigned fill);

size_t npu_pad_channels(struct npu_buffer, const uint32_t size[3], uint32_t before, uint32_t after,
                        struct npu_affine q, int sign, unsigned fill);
size_t npu_slice_channels(struct npu_buffer, const uint32_t size[3], uint32_t first, uint32_t count,
                          struct npu_affine q, int sign);
/* Finite binary16. Each output consumes 1..8191 adjacent inputs.
 * Sum in binary32, multiply by the binary32 reciprocal for Mean, then
 * round to binary16. The SP flushes subnormals. Shapes are innermost first. */
extern const char npu_reductions[][sizeof "argmax-last"];
size_t npu_reduce(struct npu_buffer, enum npu_reduction, unsigned rank, const uint32_t *sizes,
                  unsigned out_rank, const uint32_t *result);
/* Finite binary32. Sum and Mean accumulate rounded addition errors
 * separately. Like expression-f32, arithmetic flushes subnormals.
 * ArgMax and ArgMin compare binary32 values (including subnormals
 * and infinities) and return one INT64 index per row. Exclude NaNs.
 * With inner > 1, view the input as [outer, length, inner] and reduce
 * along length into [outer, inner] (input index (o*length+k)*inner+i). */
size_t npu_reduce_f32(struct npu_buffer, enum npu_reduction, unsigned rank, const uint32_t *sizes,
                      unsigned out_rank, const uint32_t *result);
size_t npu_reduce_f32_inner(struct npu_buffer, enum npu_reduction, unsigned rank, const uint32_t *sizes,
                            unsigned out_rank, const uint32_t *result, uint32_t inner);
/* Stable INT64 indices. Equal keys prefer smaller indices in either direction. */
size_t npu_topk(struct npu_buffer, unsigned format, unsigned rank, const uint32_t *sizes,
                unsigned axis, uint32_t k, unsigned largest);
size_t npu_scatter(struct npu_buffer out, struct npu_scatter);
/* Axis zero is innermost. Accumulate sums (product=0) or products
 * (product=1) in order, wrapping integer arithmetic. */
size_t npu_compact(struct npu_buffer, uint32_t length);
size_t npu_scan(struct npu_buffer, unsigned format, unsigned rank, const uint32_t *sizes,
                unsigned axis, unsigned reverse, unsigned exclusive, unsigned product);
/* One wrapping integer sum per [outer, inner] slice (contiguous when inner=1). */
size_t npu_reduce_sum(struct npu_buffer, unsigned format, unsigned rank, const uint32_t *sizes,
                      unsigned out_rank, const uint32_t *result);
size_t npu_reduce_sum_inner(struct npu_buffer, unsigned format, unsigned rank, const uint32_t *sizes,
                            unsigned out_rank, const uint32_t *result, uint32_t inner);
/* Each packed row has cols logits. Negative infinity masks a score.
 * A row consisting entirely of masks returns zeros. ROW_SOFTMAX_F16
 * and ROW_SOFTMAX_BF16 round the differences, exponentials and row sum.
 * The input and output ports remain binary32. */
size_t npu_softmax_f32(struct npu_buffer, enum npu_reduction, unsigned rank, const uint32_t *sizes, uint32_t cols);
size_t npu_mean_bytes(struct npu_buffer, const uint32_t size[3], struct npu_affine input,
                      struct npu_affine output, int sign, int away);
size_t npu_encode_add(struct npu_buffer, unsigned rank, const uint32_t *shape, const struct npu_affine q[3], int sign);

enum image_arithmetic { MUL_FLOAT, MUL_Q31, ADD_Q31 };
/* Each output filter has k signed bytes padded at its zero code to a DP16
 * fetch, then four words. Unsigned inputs use (multiplier, shift, bias,
 * weight zero). Signed inputs use (multiplier, bias, -shift, rounding offset). */
static inline uint32_t dot_pitch(uint32_t k)
{
    return k && k <= (UINT16_MAX & ~15u)-16 ? ((k+15) & ~15u) + 16 : 0;
}
/* Pad a 3x3 depthwise filter to 4x4 and a 5x5 filter to 6x8 with zeros. */
size_t npu_dw_i8(struct npu_buffer, struct npu_dw_i8, struct npu_affine x, struct npu_affine y,
                 const void *table, uint32_t kernel);
size_t npu_dot_bytes(struct npu_buffer, uint32_t w, uint32_t h, uint32_t k, uint32_t outputs,
                     uint32_t groups, int sign, int out_sign, struct npu_affine x, struct npu_affine y, const void *table);
/* Each channel row holds four int32 words: (multiplier, shift, K_const, 0).
 * Multi-window inputs stack B consecutive signed int16 planes per output channel.
 * For variable counts use windows=1 and replace each last word with the
 * first plane in the high 16 bits and its nonzero count in the low 16. */
size_t npu_requant_bytes(struct npu_buffer, uint32_t w, uint32_t h, uint32_t c,
                         uint32_t windows, int sign, struct npu_affine y, const void *table);
size_t npu_encode_image(struct npu_buffer, unsigned rank, const uint32_t *shape, const struct npu_affine q[3],
                        int sign, int channel, enum image_arithmetic);

/* Beyond 256 every nonzero integer product saturates. Bound the
 * multiplier there to keep conversion and output-zero addition in range. */
static inline float npu_mul_scale(const struct npu_affine q[3])
{
    double scale = (double)q[0].scale * q[1].scale / q[2].scale;
    return scale >= 256 ? 256 : (float)scale;
}

size_t npu_reencode_projection(struct npu_buffer, const struct npu_linear *, int fixed,
                               int (*decode)(const void *, unsigned, unsigned, struct npu_linear *),
                               const void *);
size_t npu_encode_projection(struct npu_buffer, const struct npu_linear *, int fixed);

/* cols selects a contiguous reduction. A row view flattens only the output. */
size_t npu_softmax_q31(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                       struct npu_affine x, int sign, uint32_t cols, int row, int wide);
size_t npu_encode_softmax(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                          const struct npu_affine *x, int sign, unsigned cols, int row, int codes);

/* Only the fused multiplier survives coefficient encoding. The emulator
 * preserves the original external scales when checking the decoded graph. */
size_t npu_encode_conv(struct npu_buffer, const struct npu_conv *, const uint32_t *shape);
size_t npu_conv_requant(struct npu_buffer, const struct npu_conv *, uint32_t channels, uint32_t windows,
                        int sign, struct npu_affine y, const void *table,
                        int (*decode)(const void *, unsigned, struct npu_conv *), const void *);
size_t npu_conv_banks(struct npu_buffer, const struct npu_conv *, uint32_t, uint32_t, const uint32_t *shape,
                      int (*decode)(const void *, unsigned, struct npu_conv *), const void *);
size_t npu_reencode_conv(struct npu_buffer, const struct npu_conv *, uint32_t, uint32_t, const uint32_t *);
size_t npu_reencode_subsample2(struct npu_buffer, const struct npu_conv stages[2], uint32_t, uint32_t);
size_t npu_reencode_dual(struct npu_buffer, const struct npu_conv branches[2],
                         const uint32_t input[2], const uint32_t output[2]);
/* Shared depthwise window encoder for Pad and pooling. On entry bytes
 * is the coefficient capacity. Evaluation follows a canonical rebuild. */
int npu_window_lower(struct npu_pool2d p, const struct npu_border *border,
                     uint32_t descriptor[48], uint32_t *coeff, uint32_t *sram,
                     uint32_t *bytes, uint32_t *width, uint32_t *height);
int npu_decode_maxpool_bytes(const uint32_t descriptor[48], struct npu_pool2d *p);
int npu_pool_evaluate(struct npu_pool2d p, const void *input, void *output);
int npu_pad_evaluate(uint32_t width, uint32_t height, uint32_t channels, struct npu_border border,
                     const void *input, void *output);
#endif
