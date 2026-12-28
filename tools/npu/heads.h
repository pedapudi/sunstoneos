#ifndef SUNSTONE_NPU_HEADS_H
#define SUNSTONE_NPU_HEADS_H

#include "linear.h"

/* Append three projections of the same 128 by 176 normalized matrix.
 * Output 1 holds eight Q heads of width 44, output 3 four V heads of
 * width 45 and output 2 four transposed K heads of width 44.
 *
 * Supply the section bases for 48 descriptors, 49 operations and state
 * ranges, 213 patches and eight coefficient ranges. Start and capacity
 * count bytes from the coefficient base. Return the total coefficient
 * bytes or zero on error. Emit commands once the state section is placed. */
uint32_t npu_heads_lower(uint32_t *descriptors, uint32_t *operations,
                         uint32_t *patches, uint32_t *ranges,
                         const struct npu_linear *q, const struct npu_linear *v,
                         const struct npu_linear *k, uint32_t *coeff,
                         uint32_t *coeff_range, uint32_t start, uint32_t capacity);

/* Write bytes [2928,3536) of the full command section. */
void npu_heads_states(uint32_t *states);
#endif
