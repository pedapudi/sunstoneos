#ifndef NPU_SUBSAMPLE2_H
#define NPU_SUBSAMPLE2_H

#include "conv.h"

enum { SUBSAMPLE2_RING = 256 };

/* Two padded 3x3 stride-two convolutions with ReLU. UINT8, NCHW,
 * 1x8x8 -> 2x4x4 -> 2x2x2. Both output zero points must be zero. */
int npu_subsample2_lower(const struct npu_conv stages[2], uint32_t descriptors[96],
                         uint8_t coeff[512], uint32_t *sram);
int npu_subsample2_run(const struct npu_conv stages[2], const uint8_t input[64], uint8_t output[8]);

#endif
