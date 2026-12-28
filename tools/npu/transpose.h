#ifndef SUNSTONE_NPU_TRANSPOSE_H
#define SUNSTONE_NPU_TRANSPOSE_H

#include <stdint.h>

/* Transpose one packed INT16 matrix. Eight frames by K features goes to
 * SRAM. N features by eight frames returns to external memory. K and N
 * are multiples of 16 through 176. Both functions return 1 on success.
 *
 * sram_offset is the 256-byte aligned byte offset of the SRAM matrix. Leave
 * space for scratch between the input and output matrices. The two NT
 * passes and the intervening NN kernel cache can share this space. */
enum { NPU_TRANSPOSE_SCRATCH = 8192 };
int npu_transpose_lower(uint32_t descriptor[48], uint32_t rows, uint32_t cols,
                        uint32_t sram_offset);

/* The caller verifies the unpatched graph and supplies disjoint buffers
 * of rows * cols * 2 bytes each. Neither buffer needs alignment. */
int npu_transpose_run(const uint32_t descriptor[48], const void *input, void *output);

#endif
