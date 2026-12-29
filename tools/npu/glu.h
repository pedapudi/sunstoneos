#ifndef SUNSTONE_NPU_GLU_H
#define SUNSTONE_NPU_GLU_H

#include <stdint.h>

/* Each fixed-point input row holds equal halves A and B. Return A * sigmoid(B)
 * with input and output fractions from 0 through 15. Rows and cols are positive
 * 13-bit dimensions. cols must be even. Keep the two-slice encoding when
 * the input fits its NT stride and SRAM alignment requirements. */
int npu_glu_sliced(uint32_t rows, uint32_t cols);

/* With slices, provide 144 descriptor, 32 operation, 105 patch, 8 range
 * and 72 state words. Direct reads need 48, 16, 35, 4 and 56 words. */
int npu_glu_lower(uint32_t rows, uint32_t cols, unsigned input_fl, unsigned output_fl,
                  uint32_t *descriptors, uint32_t *operations, uint32_t *patches,
                  uint32_t *ranges, uint32_t *states, uint32_t *sram);

/* Disjoint, possibly unaligned buffers of 2 * rows * cols input bytes
 * and rows * cols output bytes. */
int npu_glu_evaluate(uint32_t rows, uint32_t cols, unsigned input_fl, unsigned output_fl,
                     const void *input, void *output);

/* Projection rows hold A then B in one SRAM ring. Patch the second
 * operand at the ring base and the first at base + cols bytes. Both
 * share the same end. cols includes both halves and is a multiple
 * of 16. The output is external, in whole 256-byte blocks.
 * Fractional positions range from 0 through 15. */
enum { NPU_GLU_PREFIX_WORDS = 38 };
int npu_glu_projection(uint32_t rows, uint32_t cols, unsigned input_fl, unsigned output_fl,
                       uint32_t slot, uint32_t descriptor[48], uint32_t prefix[NPU_GLU_PREFIX_WORDS]);
/* Decode the input fraction before checking the rebuilt graph. */
int npu_glu_projection_fl(const uint32_t descriptor[48]);

#endif
