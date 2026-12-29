#ifndef NPU_CONV_H
#define NPU_CONV_H

#include <stddef.h>
#include <stdint.h>

/* One NCHW image, square kernel and symmetric padding.
 * Zero kernel or stride selects 3 or 1 respectively.
 * Zero or one group selects ordinary convolution. For depthwise UINT8
 * set groups = inputs = outputs and supply [outputs,1,K,K] weights.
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
    uint32_t kernel, pad, stride, groups;
};

/* Keep two branches in the projection decoder scratch and bound the
 * temporary bias and multiplier arrays to 2 KiB on the compiler stack. */
enum { NPU_CONV_OUTPUTS = 256, NPU_CONV_WEIGHTS = (512 - 96) * 1024 * 4 / 3 };

/* Return the coefficient byte count or zero. The descriptor and coefficients
 * go directly into the caller's graph. Discard partial results on failure. */
uint32_t npu_conv_lower(const struct npu_conv *, uint32_t descriptor[48],
                        uint8_t *coeff, uint32_t capacity, uint32_t *sram);
unsigned npu_conv_extent(const struct npu_conv *, unsigned input);
int npu_conv_run(const struct npu_conv *, const uint8_t *input, uint8_t *output);

/* Decode into caller-owned scratch. The caller must re-encode and compare
 * the complete graph before using the weights and combined multipliers. */
int npu_conv_unpack(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *, uint8_t *weights, int32_t *bias, float *channel_scale);
#endif
