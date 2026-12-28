#ifndef SUNSTONE_NPU_SLICE_H
#define SUNSTONE_NPU_SLICE_H

#include <stdint.h>

/* Copy packed INT16 query heads from external memory into SRAM. Patch the
 * input at the selected head group. The output ring starts at sram_offset
 * and spans 2 * heads * rows * cols bytes. The read window follows it. */
int npu_slice_load(uint32_t descriptor[48], uint32_t heads, uint32_t rows, uint32_t cols,
                   uint32_t sram_offset);

/* For a validated GLU shape, patch the input at either half row and
 * reserve NPU_TRANSPOSE_SCRATCH bytes at scratch_offset for both loads. */
void npu_slice_half(uint32_t descriptor[48], uint32_t rows, uint32_t half_bytes,
                   uint32_t scratch_offset);

/* Align relative scores in SRAM. Patch the source at 2 * (rows - 1) bytes
 * into the [heads, rows, positions] ring and keep its original end.
 * The packed destination has positions - 1 columns. */
int npu_slice_shift(uint32_t descriptor[48], uint32_t heads, uint32_t rows, uint32_t positions);

/* External NT copy for a validated tile. A row is one block. The caller
 * supplies source and destination plane strides and patches both bases. */
void npu_slice_external(uint32_t descriptor[48], uint32_t planes, uint32_t rows,
                        uint32_t bytes, uint32_t pitch, uint32_t src, uint32_t dst);

/* Execute a verified slice using disjoint buffers at the patched starts. */
int npu_slice_run(const uint32_t descriptor[48], const void *input, void *output);

#endif
