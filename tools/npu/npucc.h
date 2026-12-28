#ifndef SUNSTONE_NPUCC_H
#define SUNSTONE_NPUCC_H
#include "conv.h"
#include <stddef.h>

enum npu_op { NPU_RELU, NPU_ADD, NPU_SUB, NPU_MUL, NPU_CONV,
              NPU_MUL_ADD, NPU_MUL_ADD_RHS, NPU_ADD_MUL_RHS,
              NPU_SIGMOID, NPU_TANH, NPU_SWISH };

/* RHS puts the Q12 intermediate on the right of the second operation.
 * Mul-Add takes Q13, Q12, half and emits Q12. Add-Mul takes half, half,
 * Q13 and emits Q11. All planes have the same shape.
 * For sigmoid (half to Q15), tanh (half to half) and Swish (Q13 to Q13),
 * pass the output fraction 15, 0 and 13 respectively.
 * Emit a native graph. Zero means unsupported, otherwise the result
 * is the byte length of the graph in out->words. Inputs and output must be disjoint.
 * The largest profile includes a 4 KiB activation table. */
struct npu_binary { uint32_t words[1458]; };
size_t npu_matrix(struct npu_binary *out, enum npu_op op,
                  uint32_t rows, uint32_t cols, unsigned fraction);
size_t npu_convolution(struct npu_binary *out, const struct npu_conv *conv);

/* Matrix inputs are concatenated in operand order. The emulator reads
 * unpatched graphs and raw codes, with exact byte counts. Discard the output
 * on error. All buffers must be disjoint. */
int npu_emulate(const void *graph, size_t bytes, const void *input, size_t in_bytes,
                void *output, size_t out_bytes);
#endif
