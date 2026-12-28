#ifndef SUNSTONE_NPU_GLU_H
#define SUNSTONE_NPU_GLU_H

#include <stdint.h>

/* Each Q13 input row holds equal halves A and B. Return A * sigmoid(B)
 * in Q13 or Q14. Rows and cols are positive 13-bit dimensions. Each half
 * row spans a multiple of 16 bytes and each half plane a multiple of
 * 256 bytes. The input plane must fit a 16-bit byte stride.
 * Both functions return 1 on success and 0 for unsupported arguments. */
int npu_glu_lower(uint32_t rows, uint32_t cols, uint32_t fraction,
                  uint32_t descriptors[144], uint32_t operations[32],
                  uint32_t patches[105], uint32_t ranges[8], uint32_t states[72],
                  uint32_t *sram);

/* Disjoint, possibly unaligned buffers of 2 * rows * cols input bytes
 * and rows * cols output bytes. */
int npu_glu_evaluate(uint32_t rows, uint32_t cols, uint32_t fraction,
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
int npu_glu_projection_run(uint32_t rows, uint32_t cols, unsigned input_fl, unsigned output_fl,
                           const void *input, void *output);

#endif
