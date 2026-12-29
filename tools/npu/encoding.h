#ifndef SUNSTONE_NPU_ENCODING_H
#define SUNSTONE_NPU_ENCODING_H
#include "npucc.h"

struct npu_vision_step {
    uint32_t src, dst, bytes;
    /* Zero pitches mean packed planes. A strip only overrides the
     * vertical extent and the leading halo of a convolution. */
    uint32_t src_pitch, dst_pitch, height, skip_top;
    int encoded; /* The decoder compares the entire placed graph at the end. */
    uint32_t words[48];
    const uint8_t *coeff;
};
struct npu_vision_layout {
    uint32_t steps, kernels, links, input_scale, output_scale, output_rank;
};
size_t npu_vision(struct npu_decode_workspace *, struct npu_vision_layout layout,
                  int (*next)(void *, struct npu_vision_step *), void *);

size_t npu_encode_projection(struct npu_buffer, const struct npu_linear *, int fixed);

/* cols selects a contiguous reduction. A row view flattens only the output. */
size_t npu_encode_softmax(struct npu_buffer, unsigned rank, const uint32_t *sizes,
                          float scale, unsigned zero, unsigned cols, int row);

/* Only the fused multiplier survives coefficient encoding. The emulator
 * preserves the original external scales when checking the decoded graph. */
size_t npu_reencode_conv(struct npu_buffer, const struct npu_conv *, uint32_t, uint32_t, const uint32_t *);
size_t npu_reencode_subsample2(struct npu_buffer, const struct npu_conv stages[2], uint32_t, uint32_t);
size_t npu_reencode_dual(struct npu_buffer, const struct npu_conv branches[2],
                         const uint32_t input[2], const uint32_t output[2]);
/* Shared depthwise window encoder for Pad and pooling. On entry bytes
 * is the coefficient capacity. Evaluation follows a canonical rebuild. */
int npu_window_lower(struct npu_pool2d p, const struct npu_border *border,
                     uint32_t descriptor[48], uint32_t *coeff, uint32_t *sram,
                     uint32_t *bytes, uint32_t *width, uint32_t *height);
int npu_pool_evaluate(struct npu_pool2d p, const void *input, void *output);
int npu_pad_evaluate(uint32_t width, uint32_t height, uint32_t channels, struct npu_border border,
                     const void *input, void *output);
#endif
