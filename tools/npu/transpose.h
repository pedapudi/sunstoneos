#ifndef SUNSTONE_NPU_TRANSPOSE_H
#define SUNSTONE_NPU_TRANSPOSE_H

#include <stdint.h>

/* Transpose a packed INT16 matrix between external memory and SRAM.
 * A load maps eight rows to columns. A store reverses that operation.
 * The two transposes share scratch with the intervening NN kernel cache.
 * Unsupported dimensions return zero. */
enum { NPU_TRANSPOSE_SCRATCH = 8192 };
unsigned npu_transpose_loads(uint32_t inputs);
uint32_t npu_transpose_scratch(uint32_t rows, uint32_t cols);

/* Supply the full matrix shape and its 256-byte aligned SRAM base.
 * All tiles of a split load use the same descriptor. The graph writer
 * offsets each tile's external and SRAM addresses in the patch table. */
int npu_transpose_lower(uint32_t descriptor[48], uint32_t rows, uint32_t cols,
                        uint32_t sram_offset);

/* After verifying the unpatched graph, pass one descriptor for the
 * entire transpose. Supply disjoint buffers of rows * cols * 2 bytes. */
int npu_transpose_run(const uint32_t descriptor[48], const void *input, void *output);

#endif
