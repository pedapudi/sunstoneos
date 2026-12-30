#ifndef SUNSTONE_NPUCC_H
#define SUNSTONE_NPUCC_H
#include "conv.h"
#include "pad.h"
#include "attention.h"
#include "shader.h"
#include "linear.h"
#include "layernorm.h"
#include "subsample.h"
#include "subsample_eval.h"
#include <stddef.h>

enum npu_op { NPU_RELU, NPU_ADD, NPU_SUB, NPU_MUL, NPU_CONV,
              NPU_MUL_ADD, NPU_MUL_ADD_RHS, NPU_ADD_MUL_RHS,
              NPU_SIGMOID, NPU_TANH, NPU_SWISH };

/* npu_pointwise defaults to a Q12 intermediate. Mul-Add takes Q13,
 * Q12, half. Add-Mul takes half, half, Q13. All planes have the same shape.
 * For sigmoid (half to Q15), tanh (half to half) and Swish (Q13 to Q13),
 * pass the output fraction 15, 0 and 13 respectively.
 * Emit a native graph. Zero means unsupported, otherwise the result
 * is the byte length of the graph in out->words. Inputs and output must be disjoint.
 * Storage belongs to the caller. Discard partial contents on failure.
 * NPU_PROJECTION_BYTES covers one NN pass with its transpose tiles.
 * Larger graphs need space for all banks and repeated strip commands. */
enum { NPU_SMALL_BYTES = 11744, NPU_PROJECTION_BYTES = 5248 + NPU_LINEAR_COEFF_MAX + 392 };
struct npu_buffer { uint32_t *words; size_t bytes; };
/* Extents are innermost first, like the NBG ports. Add/Sub take two
 * binary16 inputs. Mul defaults to Q13 and Q12 inputs. For all three,
 * fraction is the signed output position. */
size_t npu_pointwise(struct npu_buffer, enum npu_op, unsigned rank, const uint32_t *sizes, int fraction);
/* Swish, Sigmoid and Tanh accept independent Q0..Q15 positions.
 * Sigmoid and Tanh also accept binary16 input with binary16 or
 * fixed output. ReLU accepts the same conversions as npu_convert.
 * Use -1 for binary16. */
size_t npu_activation(struct npu_buffer, enum npu_op, unsigned rank, const uint32_t *sizes,
                      int input, int output);
/* Convert between binary16 (-1) and signed 16-bit fixed point.
 * Fixed inputs use Q0..Q126, fixed outputs Q0..Q112. */
size_t npu_convert(struct npu_buffer, unsigned rank, const uint32_t *sizes, int input, int output);
struct npu_affine { float scale; int zero; };
/* Copy each complete element bit for bit. Both unquantized formats
 * must have the same byte width. */
size_t npu_bitcast(struct npu_buffer, unsigned rank, const uint32_t *shape, unsigned input, unsigned output);
/* Cast raw values between distinct formats. An optional affine describes
 * every UINT8 or INT8 port and requires at least one such port.
 * Integer casts keep the low bits.
 * Float results round to nearest even, with signed canonical quiet NaNs.
 * INT32 truncates and saturates, NaN maps to zero. BOOL tests nonzero. */
size_t npu_cast(struct npu_buffer, unsigned rank, const uint32_t *sizes, unsigned input, unsigned output,
                const struct npu_affine *q);
/* Add, Sub and Mul broadcast singleton and missing axes. Only Mul uses
 * the two input positions. Supply each operand once in its original shape. */
size_t npu_binary(struct npu_buffer, enum npu_op, unsigned na, const uint32_t *a,
                  unsigned nb, const uint32_t *b, int left, int right, int output);
/* All three inputs and both rounded INT16 results have the same
 * packed shape. The innermost axis selects columns.
 * Mul-Add ignores w's position (binary16). Add-Mul ignores x and z's
 * positions (both binary16). RHS places the intermediate on the right. */
size_t npu_chain(struct npu_buffer, enum npu_op, unsigned rank, const uint32_t *sizes,
                 int x, int z, int w, int middle, int output);
/* Ordinary convolution may use several launches. Supply the full OIHW
 * weights, biases and any per-output scales across all banks. */
size_t npu_convolution(struct npu_buffer out, const struct npu_conv *conv);

/* Two padded 3x3 stride-two ReLU stages, UINT8 NCHW.
 * Each stage halves both axes, rounding up. Both output zero points must be zero. */
size_t npu_subsample2(struct npu_buffer, const struct npu_conv stages[2]);
size_t npu_projection(struct npu_buffer out, const struct npu_linear *linear);

/* Runtime operand shapes include the two matrix axes, innermost first.
 * Broadcast singleton and missing batch axes. Fractions describe INT16 codes. */
size_t npu_matmul(struct npu_buffer, unsigned na, const uint32_t *a, unsigned nb, const uint32_t *b,
                  int left, int right, int result, int relu);
size_t npu_dual(struct npu_buffer, const struct npu_conv branches[2]);
size_t npu_deep(struct npu_buffer, uint32_t rows, uint32_t cols);
size_t npu_glu(struct npu_buffer, uint32_t rows, uint32_t cols, unsigned input_fl, unsigned output_fl);
/* Reductions operate on the innermost axis. Keep every logical dimension
 * on both graph ports so adjacent operators can share the device buffer. */
size_t npu_softmax(struct npu_buffer, unsigned rank, const uint32_t *sizes);
/* Affine UINT8 input, binary16 probabilities, same last-axis reduction. */
size_t npu_softmax_u8(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                      float scale, unsigned zero);
/* Same affine input, UINT8 probabilities with scale 1/256 and zero point 0. */
size_t npu_softmax_u8_codes(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                            float scale, unsigned zero);
size_t npu_layernorm(struct npu_buffer, unsigned rank, const uint32_t *sizes, const float *beta, const float *gamma,
                     unsigned input_fl, unsigned output_fl);
/* Broadcast singleton and missing axes to a resolved output shape.
 * Both ports use the same unquantized NBG format, innermost axis first. */
size_t npu_expand(struct npu_buffer, unsigned rank, const uint32_t *shape,
                  unsigned out_rank, const uint32_t *result, unsigned format);
/* Fraction -1 selects binary16 input and output. Otherwise Q0..Q15 to Q15. */
size_t npu_reciprocal(struct npu_buffer, unsigned rank, const uint32_t *sizes, int fraction);
size_t npu_unary(struct npu_buffer, enum shader_op, unsigned rank, const uint32_t *sizes);
/* Binary16 row selection with signed INT32 selectors, packed little endian. */
size_t npu_gather(struct npu_buffer, uint32_t rows, uint32_t cols, uint32_t count, const void *indices);
/* Axis and extents are innermost first. Scalar indices have rank zero. */
size_t npu_gather_axis(struct npu_buffer, unsigned rank, const uint32_t *sizes, unsigned axis,
                       unsigned index_rank, const uint32_t *shape, uint32_t count, const void *indices);
/* Packed tensors, rank extents per input. Axis and extents
 * are innermost first. The emulator has eight input slots. */
enum { NPU_CONCAT_INPUTS = 8 };
/* Last-axis Softmax on UINT8 (sign=0) or INT8 (sign=1). By default
 * probabilities are binary16. With codes=1 they share the input type
 * and have scale 1/256 and the lowest code as zero point. */
size_t npu_softmax_bytes(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                         struct npu_affine x, int sign, int codes);
/* Byte tensors use the same signedness on both sides. For a join, q
 * holds each input's affine in order and then the output's affine.
 * Shapes and axis count from the fastest dimension. */
size_t npu_concat_affine(struct npu_buffer, unsigned rank, unsigned axis, unsigned count,
                         const uint32_t *shapes, const struct npu_affine *q, int sign);
/* Select count blocks starting at first, with a nonzero signed step. Axis
 * and extents count from the fastest dimension. Format as for transpose. */
size_t npu_slice_axis(struct npu_buffer, unsigned rank, const uint32_t *shape, unsigned axis,
                      uint32_t first, uint32_t count, int32_t step, unsigned format, const struct npu_affine *q);
/* Exchange rows and columns of [planes, rows, cols, cell]. Cell counts
 * elements of the NBG wire format. Infer rows from the tensor shape.
 * Only the byte formats accept an optional affine. */
size_t npu_transpose(struct npu_buffer, unsigned rank, const uint32_t *shape,
                     uint32_t planes, uint32_t cols, uint32_t cell,
                     unsigned out_rank, const uint32_t *result, unsigned format, const struct npu_affine *q);
size_t npu_transpose_blocks(struct npu_buffer, unsigned rank, const uint32_t *shape,
                            uint32_t planes, uint32_t cols, uint32_t cell,
                            unsigned out_rank, const uint32_t *result, struct npu_affine q, int sign);
/* codes[raw input byte] is the raw output byte, including for signed
 * ports. Each sign flag is 0 for UINT8 or 1 for INT8. */
size_t npu_lookup_bytes(struct npu_buffer, unsigned rank, const uint32_t *shape,
                        struct npu_affine x, int x_signed, struct npu_affine y, int y_signed,
                        const uint8_t codes[256]);
/* The probability output has scale 1/256 and the lowest code as zero. */
size_t npu_sigmoid_bytes(struct npu_buffer, unsigned rank, const uint32_t *shape,
                         struct npu_affine q, int sign);
/* Unquantized, byte-addressable NBG wire format. The axis shorthand uses binary16. */
size_t npu_concat_typed(struct npu_buffer, unsigned rank, unsigned axis, unsigned count,
                        const uint32_t *shapes, unsigned format);
size_t npu_concat_axis(struct npu_buffer, unsigned rank, unsigned axis, unsigned count,
                       const uint32_t *shapes);
/* The copy preserves codes. All ports share one signed INT16 position
 * or one byte type, scale and zero point. */
size_t npu_concat_q(struct npu_buffer, unsigned rank, unsigned axis, unsigned count,
                    const uint32_t *shapes, int32_t position);
size_t npu_concat_u8(struct npu_buffer, unsigned rank, unsigned axis, unsigned count,
                     const uint32_t *shapes, float scale, unsigned zero);
size_t npu_concat_i8(struct npu_buffer, unsigned rank, unsigned axis, unsigned count,
                     const uint32_t *shapes, float scale, int zero);
/* Concatenate two batch-one binary16 NCHW tensors along the channel axis. */
size_t npu_concat(struct npu_buffer out, uint32_t width, uint32_t height, uint32_t left, uint32_t right);
/* FP32 score alignment using one shader and three transpose commands. */
size_t npu_relative_shift(struct npu_buffer, uint32_t heads, uint32_t frames);
/* NCHW, batch one. Nearest binary16 with asymmetric coordinates and floor rounding.
 * The short form doubles both spatial dimensions. */
size_t npu_resize(struct npu_buffer, uint32_t width, uint32_t height, uint32_t channels);
size_t npu_resize_to(struct npu_buffer, uint32_t width, uint32_t height, uint32_t channels,
                     uint32_t out_width, uint32_t out_height);
/* Same sampling on packed bytes. The two ports share a single affine. */
size_t npu_resize_bytes(struct npu_buffer, uint32_t width, uint32_t height, uint32_t channels,
                        uint32_t out_width, uint32_t out_height, struct npu_affine q, int sign);
/* Double both axes with half-pixel coordinates, clamped borders and
 * nearest rounding of the interpolated code, ties away from zero. */
size_t npu_bilinear_bytes(struct npu_buffer, uint32_t width, uint32_t height, uint32_t channels,
                          uint32_t out_width, uint32_t out_height, struct npu_affine q, int sign);
size_t npu_pool2d(struct npu_buffer, struct npu_pool2d);
/* Equal affine parameters on both ports. Use NPU_MAX_POOL_U8 or
 * NPU_MAX_POOL_I8 and set the missing samples on each edge. */
struct npu_border npu_pool_same(struct npu_pool2d);
size_t npu_maxpool_bytes(struct npu_buffer, struct npu_pool2d, struct npu_affine q);
size_t npu_maxpool_u8(struct npu_buffer, struct npu_pool2d, float scale, unsigned zero);
/* Zero-pad by one (signed QF). */
size_t npu_pad(struct npu_buffer, uint32_t width, uint32_t height, uint32_t channels, int32_t position);

/* The NN reads at signed five-bit offsets (-left, -top). Spatial extents
 * fit 13 bits. Each of eight cores encodes up to 255 channels. */
size_t npu_pad_edges(struct npu_buffer, uint32_t width, uint32_t height, uint32_t channels,
                     int32_t position, struct npu_border border);

/* One temporal window [158,176] and a binary16 residual [128,176].
 * The projection consumes the quantized SiLU result. Pointwise weights
 * are [176,176] INT8 with one bias and one scale per output channel. */
struct npu_temporal {
    struct npu_depthwise depth;
    const int8_t *weights;
    const int32_t *bias;
    const float *scales;
    unsigned point_fl;
    int output_fl;
    enum npu_encoder_layout layout;
};
size_t npu_temporal(struct npu_buffer, const struct npu_temporal *);

size_t npu_attention(struct npu_buffer, const struct npu_attention *);

/* Attention heads [4,128,44], half residual [128,176]. Publish the
 * projected sum and the normalized, gated convolution input. */
struct npu_context {
    unsigned input_fl, project_fl, norm_fl, gate_fl, output_fl;
    int residual_fl;
    const float *affine; /* beta, gamma */
    struct npu_linear project, gate;
    enum npu_encoder_layout layout;
};
size_t npu_context(struct npu_buffer, const struct npu_context *);

/* A 128-frame residual block expands 176 channels to 704, applies Swish
 * and projects back. The two LayerNorms use beta, gamma, beta, gamma in
 * that order. Projections take the activation scales in their own structs.
 * Use unit scales when the channel gains already include the ratio. */
struct npu_feedforward {
    int input_fl, residual_fl, linear2_fl;
    unsigned norm_fl, linear1_fl, swish_fl, output_fl;
    const float *affine;
    struct npu_linear up, down;
    enum npu_encoder_layout layout;
};
size_t npu_feedforward(struct npu_buffer, const struct npu_feedforward *);

/* Feed-forward with a second normalization driving three heads. The
 * residual is output 0, followed by Q, K, V. Q has two positional biases.
 * Each value head has a constant channel for attention normalization. */
struct npu_entry {
    struct npu_feedforward ff;
    unsigned q_fl, k_fl, v_fl;
    struct npu_linear q, v, k;
};
size_t npu_entry(struct npu_buffer, const struct npu_entry *);

size_t npu_subsample(struct npu_buffer, const struct npu_subsample_kernel stages[3],
                     const struct npu_cancel *cancel);

/* The subsampler is the largest encoder graph. Each of its three kernels
 * stores groups of nine INT16 taps, at most 21 bits per symbol. Allow
 * 64-byte alignment per core and separate headers and bias planes. */
enum {
    NPU_SUB_WEIGHTS = 176 * (20 + 1584 + 3520),
    NPU_GRAPH_BYTES = 6480 + 192 + 1664 + 3 * (64 + 1088 + 8 * 128)
                      + (176 * (27 + 1584 + 3528) * 21 + 31) / 32 * 4,
    NPU_ENCODER_INPUT_BYTES = 3 * (44 + 176 * 4) + NPU_SUB_WEIGHTS * 2
};

/* Pass NULL for uninterrupted operation. npu_encoder_block and npu_emulate
 * check before starting and before returning success. The subsampler also
 * checks between kernels and emulated frames. Cancellation returns zero.
 * Discard partial output. Reuse buffers only after the call returns. */

/* Compile one encoder block from its CLI name, fractional positions and
 * exact little-endian parameter bytes. The word-aligned span is borrowed only
 * during this call. The largest input contains three subsampler kernels. */
size_t npu_encoder_block(struct npu_buffer, enum npu_encoder_layout, const char *name,
                         const int *fractions, size_t count,
                         const void *data, size_t bytes, const struct npu_cancel *cancel);

/* Emulator scratch is separate from compilation. Keep it off task stacks. */
struct npu_decode_workspace {
    uint32_t canonical[NPU_GRAPH_BYTES / 4];
    union {
        struct npu_conv_bank {
            uint8_t weights[NPU_CONV_WEIGHTS];
            int32_t bias[NPU_CONV_OUTPUTS];
            float scales[NPU_CONV_OUTPUTS];
        } conv[2];
        struct {
            uint8_t weights[NPU_CONV_SINGLE];
            int32_t bias[NPU_CONV_OUTPUTS];
        } single;
        float layernorm[2 * NPU_LN_MAX_AXIS];
        struct {
            int8_t weights[NPU_LINEAR_WEIGHTS];
            int32_t bias[NPU_LINEAR_FEATURES];
            float scales[NPU_LINEAR_FEATURES];
            int16_t rings[NPU_LINEAR_COEFF_MAX / 2];
        };
        struct {
            int16_t kernel[NPU_DW_WEIGHTS];
            int8_t point[NPU_DW_CHANNELS * NPU_DW_CHANNELS];
            int32_t offsets[2 * NPU_DW_CHANNELS];
            float steps[NPU_DW_CHANNELS];
            int16_t low[NPU_DW_CHANNELS * (NPU_LINEAR_DFP_ROWS + NPU_DW_TAPS - 1)];
            int16_t high[NPU_DW_CHANNELS * NPU_LINEAR_DFP_ROWS];
        } temporal;
        struct {
            int8_t weights[2][176 * 704];
            int8_t heads[176 * (352 + 180 + 176)];
            int32_t bias[704 + 176 + 352 + 180 + 176];
            float scales[704 + 176 + 352 + 180 + 176], affine[4 * 176];
            int16_t low[128 * 176], high[128 * 704];
        } ffn;
        struct {
            int16_t score[256 * 128], relative[256 * 191], scratch[256 * 46];
        } attention;
        struct {
            int16_t weights[NPU_SUB_WEIGHTS], scratch[NPU_SUBSAMPLE_SCRATCH];
            int32_t bias[3][176];
        } subsample;
    };
};

/* Softmax and pointwise graphs can reuse the entire workspace for
 * reconstruction because they have no separate decoded parameters. */
struct npu_workspace {
    union {
        struct npu_decode_workspace decoded;
        uint32_t standalone[sizeof(struct npu_decode_workspace) / sizeof(uint32_t)];
    };
};

/* Matrix inputs are concatenated in operand order. The emulator reads
 * unpatched graphs and raw codes, with exact byte counts. Rebuilding a dense
 * projection uses at most NPU_GRAPH_BYTES of canonical scratch, even if the
 * compiler was given a larger output buffer. Discard the output
 * on error. All buffers must be disjoint. */
int npu_emulate(struct npu_workspace *work, const void *graph, size_t bytes, const void *input, size_t in_bytes,
                void *output, size_t out_bytes, const struct npu_cancel *cancel);
/* npu_emulate uses NPU_SIN_SDK. NPU_SIN_DEVICE changes only the Sin
 * arithmetic, leaving Exp and the other graphs unchanged. */
int npu_emulate_with_sin(struct npu_workspace *work, const void *graph, size_t bytes,
                         const void *input, size_t in_bytes, void *output, size_t out_bytes,
                         const struct npu_cancel *cancel, enum npu_sin_mode mode);
#endif
