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

#endif
