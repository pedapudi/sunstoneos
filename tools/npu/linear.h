#ifndef NPU_LINEAR_H
#define NPU_LINEAR_H

#include <stdint.h>

enum { NPU_LINEAR_ROWS = 8, NPU_LINEAR_FEATURES = 176, NPU_LINEAR_COEFF_MAX = 49472 };

/* Signed INT16 activations and signed INT8 weights [outputs, inputs].
 * Each output has one weight scale and one bias in accumulator units.
 * One tile covers 8 rows of a 176 by 176 projection. */
struct npu_linear {
    uint32_t rows, inputs, outputs;
    float input_scale, output_scale;
    const int8_t *weights;
    const int32_t *bias;
    const float *weight_scale;
};

/* Caller-owned disjoint buffers. Return one on success, zero on error. */
int npu_linear_lower(const struct npu_linear *, uint32_t descriptor[48],
                     uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t *sram);

/* Supply dimensions in linear and scratch arrays sized as above. On success,
 * linear borrows the scratch arrays. The scales become 1, 1 and the decoded
 * multipliers. Re-encode with the original tensor metadata to check the graph. */
int npu_linear_decode(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t bytes,
                      struct npu_linear *linear, int8_t *weights, int32_t *bias, float *weight_scale);

/* Between the two transpose operations, the NN sees [inputs, rows] and
 * writes [outputs, rows]. */
int npu_linear_run(const struct npu_linear *, const int16_t *input, int16_t *output);
#endif
