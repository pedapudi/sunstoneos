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
    uint32_t residual; /* Add output zero + 1. All nonfilters then add a band. */
    uint32_t pieces; /* Partial SRAM stores without an immediate consumer. */
    uint32_t rgb; /* Interleave the three channels of the external input only. */
};
size_t npu_vision(struct npu_buffer out, struct npu_decode_workspace *, struct npu_vision_layout layout,
                  int (*next)(void *, struct npu_vision_step *), void *);

/* One byte port and one fixed INT16 port. Narrowing puts bytes at the output. */
size_t npu_convert_bytes(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                         struct npu_affine q, int sign, int fraction, int narrow);
int npu_affine_gain(float src, float dst, int sign, uint32_t *weight, uint32_t *gain);
size_t npu_pad_channels(struct npu_buffer, const uint32_t size[3], uint32_t before, uint32_t after,
                        struct npu_affine q, int sign, unsigned fill);
size_t npu_slice_channels(struct npu_buffer, const uint32_t size[3], uint32_t first, uint32_t count,
                          struct npu_affine q, int sign);
size_t npu_mean_bytes(struct npu_buffer, const uint32_t size[3], struct npu_affine input,
                      struct npu_affine output, int sign);
size_t npu_encode_add(struct npu_buffer, const uint32_t size[3], const struct npu_affine q[3], int sign);

size_t npu_encode_mul(struct npu_buffer, const uint32_t size[3], const struct npu_affine q[3],
                      int sign, int channel);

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
size_t npu_encode_softmax(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                          float scale, unsigned zero, unsigned cols, int row, int u8);

/* Only the fused multiplier survives coefficient encoding. The emulator
 * preserves the original external scales when checking the decoded graph. */
size_t npu_encode_conv(struct npu_buffer, const struct npu_conv *, const uint32_t *shape);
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
