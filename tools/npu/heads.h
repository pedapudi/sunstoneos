#ifndef SUNSTONE_NPU_HEADS_H
#define SUNSTONE_NPU_HEADS_H

#include "linear.h"

/* Where the feed-forward prefix ends in each section. */
struct npu_head_site {
    uint32_t layer, step, patch, state_bytes;
    enum npu_encoder_layout layout;
};
enum { NPU_HEAD_STEPS = 19, NPU_HEAD_PATCHES = 88 };

/* Append three projections of the same 128 by 176 normalized matrix.
 * Output 1 holds eight Q heads of width 44, output 3 four V heads of
 * width 45 and output 2 four transposed K heads of width 44.
 *
 * Pass section bases for the full entry block including eight coefficient
 * ranges. The heads append 19 descriptors, operations and state ranges
 * and 88 patches. Start and capacity count bytes from the coefficient base.
 * Return the total coefficient bytes or zero on error. Emit commands
 * once the state section is placed. */
uint32_t npu_heads_lower(uint32_t *descriptors, uint32_t *operations,
                         uint32_t *patches, uint32_t *ranges,
                         const struct npu_linear *q, const struct npu_linear *v,
                         const struct npu_linear *k, uint32_t *coeff,
                         uint32_t *coeff_range, uint32_t start, uint32_t capacity,
                         struct npu_head_site site);

/* Write the final 19 commands, starting at the supplied word. */
void npu_heads_states(uint32_t *states);
#endif
