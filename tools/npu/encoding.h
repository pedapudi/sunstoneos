#ifndef SUNSTONE_NPU_ENCODING_H
#define SUNSTONE_NPU_ENCODING_H
#include "npucc.h"

/* Only the fused multiplier survives coefficient encoding. The emulator
 * preserves the original external scales when checking the decoded graph. */
size_t npu_reencode_conv(struct npu_buffer, const struct npu_conv *, uint32_t, uint32_t);
size_t npu_reencode_subsample2(struct npu_buffer, const struct npu_conv stages[2], uint32_t, uint32_t);
size_t npu_reencode_dual(struct npu_buffer, const struct npu_conv branches[2],
                         const uint32_t input[2], const uint32_t output[2]);
#endif
