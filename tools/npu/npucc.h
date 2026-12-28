#ifndef SUNSTONE_NPUCC_H
#define SUNSTONE_NPUCC_H
#include "conv.h"
#include <stddef.h>

enum npu_op { NPU_RELU, NPU_ADD, NPU_SUB, NPU_MUL, NPU_CONV };

/* Emit a single native graph. Zero means unsupported, otherwise the result
 * is the number of bytes in words. Inputs and output must be disjoint.
 * The largest profile includes a 4 KiB activation table. */
struct npu_binary { uint32_t words[1458]; };
size_t npu_matrix(struct npu_binary *out, enum npu_op op,
                  uint32_t rows, uint32_t cols, unsigned fraction);
size_t npu_convolution(struct npu_binary *out, const struct npu_conv *conv);

/* Two matrix inputs are concatenated in operand order. The emulator reads
 * unpatched graphs and raw codes, with exact byte counts. Discard the output
 * on error. All buffers must be disjoint. */
int npu_emulate(const void *graph, size_t bytes, const void *input, size_t in_bytes,
                void *output, size_t out_bytes);
#endif
