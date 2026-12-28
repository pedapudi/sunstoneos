#ifndef SUNSTONE_NPU_TRANSPOSE_H
#define SUNSTONE_NPU_TRANSPOSE_H

#include <stdint.h>

/* The eight-row projection shares NT scratch with the NN kernel cache.
 * Supply the full INT16 shape and a 256-byte aligned SRAM base. Equal
 * load tiles can share the first descriptor with distinct patch offsets. */
enum { NPU_TRANSPOSE_SCRATCH = 8192 };
unsigned npu_transpose_loads(uint32_t inputs);
uint32_t npu_transpose_scratch(uint32_t rows, uint32_t cols);
int npu_transpose_lower(uint32_t descriptor[48], uint32_t rows, uint32_t cols,
                        uint32_t sram_offset);

/* Split a packed load to fit the read window after the SRAM ring.
 * For tile i, add 2*first_row*cols to the external input patch and
 * 2*first_row to the output patch. All tiles share the full matrix
 * ring, rounded up to 256 bytes. Unsupported shapes return zero. */
unsigned npu_transpose_tiles(uint32_t rows, uint32_t cols, uint32_t scratch_bytes);
int npu_transpose_load_tile(uint32_t descriptor[48], uint32_t rows, uint32_t cols,
                            uint32_t sram_offset, uint32_t scratch_bytes,
                            uint32_t tile, uint32_t *first_row);

/* The graph writer patches two disjoint SRAM rings for this pass. */
int npu_transpose_sram(uint32_t descriptor[48], uint32_t rows, uint32_t cols);

/* After verifying the unpatched graph, pass the first descriptor for the
 * entire transpose. Supply disjoint buffers of rows * cols * 2 bytes. */
int npu_transpose_run(const uint32_t descriptor[48], const void *input, void *output);

#endif
