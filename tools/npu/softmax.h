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

void softmax_exp_table(float scale, uint32_t *table);
void softmax_q31_row(const uint32_t *table, uint32_t cols, int sign, int wide, const uint8_t *src, uint8_t *dst);

/* Split rows evenly within the reduction vector and SRAM limits. */
uint32_t softmax_blocks(uint32_t rows, uint32_t cols, int affine);

/* Last-axis Softmax on byte or finite binary16 (scale = 0) rows. Supply five 48-word descriptors
 * and 14 patches per block, one setup patch and both padded tables. */
int softmax_lower(uint32_t rows, uint32_t cols, float scale, int zero, int sign, int codes,
                  uint32_t *descriptor, uint32_t *patch, uint32_t *coeff, uint32_t *sram);

/* Write one SP prefix before the execute packets. Return its byte count. */
uint32_t softmax_program(uint32_t *state, uint32_t step);

#ifdef NBG_MODEL_OFFLINE
struct nbg_model;
/* With output NULL, check the SDK program and prepare the two tables.
 * With output supplied, evaluate the same graph using the prepared tables. */
int softmax_sdk(const struct nbg_model *, uint32_t first, uint32_t src, uint32_t cols,
                float scale, uint32_t zero, uint32_t tile, uint32_t *coeff,
                const uint8_t *logits, uint8_t *output);
/* Emulate a standalone five-dispatch-per-block SP Softmax graph directly from
 * its ports, descriptors, patches, SP programs and lookup tables. Enforce a
 * per-dispatch element-cycle budget of steps. */
int softmax_binary(const struct nbg_model *, const void *input, void *output, uint32_t steps);
#endif

/* Either row may be unaligned. Input scale is positive for byte
 * logits and zero for binary16. Byte output uses the 256/sum table. */
int softmax_evaluate(const uint32_t *coeff, uint32_t cols, const void *input, void *output,
                     float input_scale, int zero, int sign, int codes);
#endif
