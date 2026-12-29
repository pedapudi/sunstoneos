#ifndef NPU_LINEAR_H
#define NPU_LINEAR_H

#include <stdint.h>

enum {
    NPU_LINEAR_DFP_ROWS = 128, NPU_LINEAR_FEATURES = 8191,
    /* Even a zero weight has a three-bit prefix. This bounds the
     * decoder's destination before looking at the encoded stream. */
    NPU_LINEAR_COEFF_MAX = (512 - 96) * 1024,
    NPU_LINEAR_WEIGHTS = NPU_LINEAR_COEFF_MAX * 8 / 3
};

/* Signed INT16 activations and signed INT8 weights [outputs, inputs].
 * Each output has one weight scale and one bias in accumulator units.
 * Standalone projections use packed matrices. The shared read window
 * double-buffers pitched tiles. Each launch keeps both transposed
 * row strips and one bank of output kernels in 416 KiB. */
struct npu_linear {
    uint32_t rows, inputs, outputs;
    float input_scale, output_scale;
    const int8_t *weights;
    const int32_t *bias;
    const float *weight_scale;
};

/* Given valid feature counts, return the output channels per bank
 * and rows per strip. Every bank consumes the entire reduction. */
unsigned npu_linear_block(const struct npu_linear *, unsigned *rows);
/* Retain the kernel grouping and update the pitches and full ring sizes. */
void npu_linear_extent(uint32_t d[48], unsigned rows, unsigned outputs);

/* Caller-owned disjoint buffers. Return one on success, zero on error. */
int npu_linear_lower(const struct npu_linear *, uint32_t descriptor[48],
                     uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t *sram);

/* The reference layout reproduces deployed command streams. Both layouts
 * use the same tensor order, quantization and coefficient grouping. */
enum npu_encoder_layout { NPU_ENCODER_NATIVE, NPU_ENCODER_REFERENCE };

/* The 128-row fixed-point pass consumes and produces transposed SRAM
 * matrices in the encoder blocks (176 inputs to 176, 180, 352 or 704
 * outputs, or 704 to 176). Input and output scales are positive normal
 * powers of two. For fused channel multipliers, supply
 * them as weight_scale and use unit input and output scales.
 *
 * The caller places both tensor rings and provides a 256-byte aligned
 * cache start in SRAM. The descriptor returns the exclusive cache end
 * in word 12. Keep both rings outside the cache during this pass. */
int npu_linear_dfp_lower(const struct npu_linear *, uint32_t descriptor[48],
                         uint8_t *coeff, uint32_t capacity, uint32_t *bytes, uint32_t cache_start,
                         enum npu_encoder_layout);

/* Supply dimensions and tensor scales in linear, inputs * outputs weights,
 * and outputs elements each for the bias and weight scale arrays. On success,
 * linear borrows the scratch arrays. Multiple channel scales can give the
 * same multiplier. Re-encode and compare before using the result. */
int npu_linear_decode(const uint32_t descriptor[48], const uint8_t *coeff, uint32_t bytes,
                      struct npu_linear *linear, int8_t *weights, int32_t *bias, float *weight_scale);

/* Between the two transpose operations, the NN sees [inputs, rows] and
 * writes [outputs, rows]. */
int npu_linear_run(const struct npu_linear *, const int16_t *input, int16_t *output);
#endif
