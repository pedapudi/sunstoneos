#ifndef SUNSTONE_NPU_DEEP_H
#define SUNSTONE_NPU_DEEP_H
#include <stdint.h>

/* ReLU(w * (x * z + w)). The three signed input planes x, z, w have
 * 13, 12, 13 fractional bits. The passes store Q12, Q12, Q10 and Q10.
 * Dimensions are 1..8191, with a tile height of at most 127 under
 * the sp_descriptor tile rule. Two 256-byte-aligned
 * planes plus the tile cache and reserved 96 KiB must fit in 512 KiB.
 * Return 0 on failure. The caller provides disjoint section buffers. */
int npu_deep_lower(uint32_t rows, uint32_t cols, uint32_t descriptors[4 * 48],
                   uint32_t patches[23 * 7], uint32_t coeff[1040], uint32_t *sram);

/* After canonical graph validation, pass the same dimensions and table.
 * Each plane occupies 2 * rows * cols bytes. The input concatenates
 * three planes and the output holds one. Neither needs alignment. */
int npu_deep_evaluate(uint32_t rows, uint32_t cols, const uint32_t *coeff,
                      const void *input, void *output);
#endif
