#ifndef SUNSTONE_NPU_SOFTMAX_H
#define SUNSTONE_NPU_SOFTMAX_H

#include <stdint.h>

enum {
    SOFTMAX_STEPS = 5,
    SOFTMAX_PATCHES = 14,
    SOFTMAX_SLOTS = 23,
    SOFTMAX_PROGRAM_BYTES = 8 * SOFTMAX_STEPS + 16 * SOFTMAX_SLOTS,
    SOFTMAX_TABLE_WORDS = 1024 + 3, /* Interpolation grid and extrapolation controls. */
    SOFTMAX_TABLE_BYTES = (SOFTMAX_TABLE_WORDS * 4 + 63) & ~63,
    SOFTMAX_COEFF_BYTES = 2 * SOFTMAX_TABLE_BYTES
};

/* Split the rows evenly across 64-entry reduction vectors. */
uint32_t softmax_blocks(uint32_t rows, uint32_t cols);

/* Last-axis Softmax on UINT8 or finite binary16 (scale = 0) rows. Supply five 48-word descriptors
 * and 14 patches per block, one setup patch and both padded tables. */
int softmax_lower(uint32_t rows, uint32_t cols, float scale, unsigned zero, uint32_t *descriptor,
                  uint32_t *patch, uint32_t *coeff, uint32_t *sram);

/* Write one SP prefix before the execute packets. Return its byte count. */
uint32_t softmax_program(uint32_t *state, uint32_t step);

/* Either row may be unaligned. Input scale is positive for UINT8
 * logits and zero for binary16. The output is always binary16. */
int softmax_evaluate(const uint32_t *coeff, uint32_t cols, const void *input, void *output,
                     float input_scale, int zero);
#endif
