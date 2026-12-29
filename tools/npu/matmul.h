#ifndef SUNSTONE_NPU_MATMUL_H
#define SUNSTONE_NPU_MATMUL_H

#include <stdint.h>

/* One of four attention heads with 64 query rows. Left and output
 * occupy SRAM rings spanning all heads. Patch the ends at words 35
 * and 19 respectively. Supported (inner, cols) pairs are (44, 128),
 * (44, 191) and (128, 45). */
int npu_matmul_head(uint32_t descriptor[48], uint32_t inner, uint32_t cols, unsigned shift, int native);

/* The caller verifies the unpatched graph and supplies disjoint buffers
 * for an external BatchGemm or a single head. Tensor pointers may be unaligned. */
int npu_matmul_run(const uint32_t descriptor[48], const void *left,
                   const void *right, void *output);

/* The relative shift consumes only width columns starting at rows-1-r.
 * Preserve the full output pitch. Zero width requests the whole product. */
int npu_matmul_window(const uint32_t descriptor[48], const void *left,
                      const void *right, void *output, uint32_t width);

#endif
