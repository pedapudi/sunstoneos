#ifndef NPU_CONV_H
#define NPU_CONV_H

#include <stddef.h>
#include <stdint.h>

/* One NCHW image, valid 3x3 cross-correlation at stride 1.
 * Full-image cache, 13-bit axes, 1..4 input and 1..8 output
 * channels. Weights are OIHW. Bias units are input scale times weight scale.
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
uint32_t npu_conv_tile(unsigned width, unsigned height);
/* Subsampling uses one cell of zero padding and stride two. */
int npu_conv_subsample(const struct npu_conv *conv, const uint8_t *input, uint8_t *output);

/* Supply the tensor dimensions, scales and zero points in conv. Decode the
 * unpatched descriptor and coefficients into caller-owned scratch. Pass
 * channel_scale scratch for INT8 and NULL for UINT8. On success conv borrows
 * the arrays and contains combined multipliers as weight scales. Both
 * tensor scales become one. Keep the original metadata for serialization. */
int npu_conv_decode(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *conv, uint8_t weights[288], int32_t bias[8],
                    float channel_scale[8]);
/* Unpack only the kernel and multiplier. The caller must re-encode and
 * compare the complete graph for the chosen padding and stride. */
int npu_conv_unpack(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t coeff_bytes,
                    struct npu_conv *conv, uint8_t weights[288], int32_t bias[8],
                    float channel_scale[8]);
#endif
