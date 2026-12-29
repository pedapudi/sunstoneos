#ifndef SUNSTONE_NPU_TRANSPOSE_H
#define SUNSTONE_NPU_TRANSPOSE_H

#include <stdint.h>

/* The projection shares NT scratch with the NN kernel cache.
 * Packed INT16 tensor strides exclude the final ring padding. */
enum { NPU_TRANSPOSE_SCRATCH = 8192 };
uint32_t npu_transpose_ring(uint32_t rows, uint32_t cols);
unsigned npu_transpose_stores(uint32_t rows, uint32_t cols);
uint32_t npu_projection_window(uint32_t rows, uint32_t inputs, uint32_t outputs);
uint32_t npu_transpose_scratch(uint32_t rows, uint32_t cols);
int npu_transpose_store_tile(uint32_t descriptor[48], uint32_t rows, uint32_t cols,
                             uint32_t sram_offset, uint32_t tile, uint32_t *first_row);

/* Transpose one packed byte matrix between disjoint external buffers.
 * For NCHW to NHWC, rows = channels and cols = height * width.
 * Patch each base with its byte offset. Invalid shapes return zero. */
uint32_t npu_transpose_byte_tiles(uint32_t rows, uint32_t cols);
int npu_transpose_byte_tile(uint32_t descriptor[48], uint32_t rows, uint32_t cols,
                            uint32_t tile, uint32_t *src_offset, uint32_t *dst_offset);

/* Split a packed load to fit the read window after the SRAM ring.
 * Apply the returned byte offsets to the input and output patches.
 * All tiles share the full matrix ring, rounded up to 256 bytes.
 * Unsupported shapes return zero. */
unsigned npu_transpose_tiles(uint32_t rows, uint32_t cols, uint32_t scratch_bytes);
int npu_transpose_load_tile(uint32_t descriptor[48], uint32_t rows, uint32_t cols,
                            uint32_t sram_offset, uint32_t scratch_bytes,
                            uint32_t tile, uint32_t *src_offset, uint32_t *dst_offset);

/* Merge four attention heads [4][128][44] into frames [128][176].
 * Add src_offset to the external input and dst_offset to sram_offset.
 * The read window starts immediately after the 45056-byte output. */
enum { NPU_TRANSPOSE_HEAD_TILES = 16 };
int npu_transpose_head_tile(uint32_t descriptor[48], uint32_t sram_offset,
                            uint32_t tile, uint32_t *src_offset, uint32_t *dst_offset);

/* Transpose packed INT16 matrices independently, keeping the head axis
 * outermost. Use the free window immediately below the SRAM tensor. */
int npu_transpose_heads(uint32_t descriptor[48], uint32_t heads, uint32_t features,
                        uint32_t sram_offset, int store);

/* The graph writer patches two disjoint SRAM rings for this pass. */
int npu_transpose_sram(uint32_t descriptor[48], uint32_t rows, uint32_t cols);

/* After verifying the unpatched graph, pass the first descriptor for the
 * entire transpose. Supply disjoint buffers of two bytes per INT16 value.
 * The buffers may be unaligned. */
int npu_transpose_run(const uint32_t descriptor[48], const void *input, void *output);

#endif
