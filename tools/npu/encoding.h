#ifndef SUNSTONE_NPU_ENCODING_H
#define SUNSTONE_NPU_ENCODING_H
#include "npucc.h"

/* Only the fused multiplier survives coefficient encoding. The emulator
 * preserves the original external scales when checking the decoded graph. */
size_t npu_reencode_conv(struct npu_buffer, const struct npu_conv *, uint32_t, uint32_t);
size_t npu_reencode_linear(struct npu_buffer, const struct npu_linear *, uint32_t, uint32_t);
#endif
