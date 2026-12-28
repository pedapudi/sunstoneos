#ifndef SUNSTONE_NPU_MATMUL_H
#define SUNSTONE_NPU_MATMUL_H

#include <stdint.h>

/* One packed, row-major INT16 product [rows,inner] x [inner,cols].
 * The output is 8x8 or 16x16. Each input occupies whole 64-byte lines.
 * Support up to 64 reduction terms and right shifts from 0 through 30.
 * Shift is the sum of the input fractions minus the output fraction.
 * The caller patches the left operand at word 34, right at 6 and output
 * at 7. Repeat this operation with new offsets for each batch member.
 * Both functions return 1 on success and 0 for unsupported arguments. */
int npu_matmul_lower(uint32_t descriptor[48], uint32_t rows, uint32_t inner,
                     uint32_t cols, unsigned shift);

/* One of four attention heads with 64 query rows. Left and output
 * occupy SRAM rings spanning all heads. Patch the ends at words 35
 * and 19 respectively. Supported (inner, cols) pairs are (44, 128),
 * (44, 191) and (128, 45). */
int npu_matmul_head(uint32_t descriptor[48], uint32_t inner, uint32_t cols, unsigned shift);

/* The caller verifies the unpatched graph and supplies disjoint buffers
 * with the dimensions above. Tensor pointers may be unaligned. */
int npu_matmul_run(const uint32_t descriptor[48], const void *left,
                   const void *right, void *output);

#endif
