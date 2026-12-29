#ifndef NPU_CONV_H
#define NPU_CONV_H

#include <stddef.h>
#include <stdint.h>

struct npu_conv_pads { uint32_t top, left, bottom, right; };

/* One NCHW image, square kernel and zero padding up to half its size per side.
 * Zero kernel or stride selects 3 or 1 respectively.
 * Zero or one group selects ordinary convolution. For depthwise UINT8
 * set groups = inputs = outputs and supply [outputs,1,K,K] weights.
 * Set max_pool = 1 for ordinary UINT8 convolution with stride one
 * followed by non-overlapping 2x2 maxima. Drop incomplete windows.
 * Weights are OIHW. Bias units are input scale times weight scale.
 * UINT8 uses one weight_scale and weight_zero for the whole kernel bank.
 * For INT8, pass one positive weight scale per output in channel_scale,
 * set weight_zero and weight_scale to zero and supply signed codes and
 * tensor zero points as their raw bytes. */
struct npu_conv {
    uint32_t width, height, inputs, outputs;
    float input_scale, weight_scale, output_scale;
    uint8_t input_zero, weight_zero, output_zero;
    const uint8_t *weights;
    const int32_t *bias;
    const float *channel_scale;
    uint32_t kernel;
    struct npu_conv_pads pads;
    uint32_t stride, groups, max_pool;
};

/* NN word 0 selects max pooling (bits 27–28 = 1) with a 2x2
 * window (bit 29 clear). Word 31 bit 2 selects its two-pixel step. */
static inline int npu_conv_max_pool(const uint32_t d[48])
{
    return (d[0] & 0xf8000003) == 0xc8000002 && (d[31] & 4);
}

/* Descriptor word 4 has 14 output bits. Keep two weight banks in
 * the projection decoder's weight budget. */
enum { NPU_CONV_OUTPUTS = (1 << 14) - 1, NPU_CONV_WEIGHTS = (512 - 96) * 1024 * 4 / 3,
       /* A single UINT8 launch borrows both weight arrays, the unused
        * bias array and both unused scale arrays. */
       NPU_CONV_SINGLE = 2 * NPU_CONV_WEIGHTS + 3 * 4 * NPU_CONV_OUTPUTS };

/* Return the coefficient byte count or zero. The descriptor and coefficients
 * go directly into the caller's graph. Discard partial results on failure. */
uint32_t npu_conv_lower(const struct npu_conv *, uint32_t descriptor[48],
                        uint8_t *coeff, uint32_t capacity, uint32_t *sram);
/* Retain the filter stream when only the image geometry changes. */
int npu_conv_layout(const struct npu_conv *, uint32_t descriptor[48], uint32_t bytes, uint32_t *sram);
/* Guaranteed UINT8 channels per independent bank, or zero. */
unsigned npu_conv_block(const struct npu_conv *);
unsigned npu_conv_width(const struct npu_conv *);
unsigned npu_conv_height(const struct npu_conv *);
void npu_conv_geometry(struct npu_conv *, const uint32_t descriptor[48]);
int npu_conv_run(const struct npu_conv *, const uint8_t *input, uint8_t *output);

/* Decode into caller-owned scratch. The caller must re-encode and compare
 * the complete graph before using the weights and combined multipliers. */
int npu_conv_unpack(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *, uint8_t *weights, size_t capacity, int32_t *bias, float *channel_scale);
#endif
