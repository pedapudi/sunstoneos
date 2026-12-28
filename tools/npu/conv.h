#ifndef NPU_CONV_H
#define NPU_CONV_H

#include <stddef.h>
#include <stdint.h>

/* One NCHW image, UINT8 affine codes, valid 3x3 cross-correlation at stride 1.
 * One tile covers 3..16 pixels per input axis, 1..4 input and 1..8 output
 * channels. Weights are OIHW. Bias is in units of input_scale * weight_scale. */
struct npu_conv {
    uint32_t width, height, inputs, outputs;
    float input_scale, weight_scale, output_scale;
    uint8_t input_zero, weight_zero, output_zero;
    const uint8_t *weights;
    const int32_t *bias;
};

/* One 64-byte stream per core, plus header and bias blocks. */
struct npu_conv_code {
    uint32_t descriptor[48];
    uint8_t coeff[64 * (8 + 2)];
    uint32_t coeff_bytes, sram_bytes;
};

/* Return 1 on success and 0 for an unsupported configuration. Inputs, weights,
 * biases and outputs are caller-owned, disjoint and sized to the dimensions. */
int npu_conv_lower(const struct npu_conv *conv, struct npu_conv_code *code);
int npu_conv_run(const struct npu_conv *conv, const uint8_t *input, uint8_t *output);

/* Supply the tensor dimensions, scales and zero points in conv. Decode the
 * unpatched descriptor and coefficient block into caller-owned scratch. On
 * success conv borrows both arrays. The descriptor stores only the combined
 * scale, so weight_scale becomes that multiplier and both tensor scales
 * become one. Keep the original tensor metadata for serialization. */
int npu_conv_decode(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *conv, uint8_t weights[288], int32_t bias[8]);

struct npu_binary;
size_t npu_reencode_conv(struct npu_binary *, const struct npu_conv *, uint32_t in_scale, uint32_t out_scale);
#endif
