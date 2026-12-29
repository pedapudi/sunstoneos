#ifndef NPU_SUBSAMPLE2_H
#define NPU_SUBSAMPLE2_H

#include "conv.h"

/* Padded 3x3 stride-two UINT8 stages with ReLU. Return the intermediate
 * ring size in bytes, or zero if either stage cannot be encoded. */
uint32_t npu_subsample2_lower(const struct npu_conv stages[2], uint32_t descriptors[96],
                              uint8_t *coeff, uint32_t capacity, uint32_t ranges[4], uint32_t *sram);
/* Share SRAM between consecutive UINT8 descriptors with a single-use
 * intermediate. Both image allocations and the larger kernel cache must fit. */
uint32_t npu_conv_pair(uint32_t descriptors[96], uint32_t *sram);
#endif
