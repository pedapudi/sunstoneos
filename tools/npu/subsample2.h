#ifndef NPU_SUBSAMPLE2_H
#define NPU_SUBSAMPLE2_H

#include "conv.h"

/* Padded 3x3 stride-two UINT8 stages with ReLU. Return the intermediate
 * ring size in bytes, or zero if either stage cannot be encoded. */
uint32_t npu_subsample2_lower(const struct npu_conv stages[2], uint32_t descriptors[96],
                              uint8_t *coeff, uint32_t capacity, uint32_t ranges[4], uint32_t *sram);
/* Alternate private images between opposite ends of VIP SRAM.
 * The live input and output must leave space for the kernel cache. */
uint32_t npu_conv_link(uint32_t descriptors[96], uint32_t bytes, int high,
                       uint32_t limit, uint32_t *sram);
#endif
