#ifndef SUNSTONE_NPUCC_H
#define SUNSTONE_NPUCC_H
#include "conv.h"
#include "linear.h"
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
 * Storage belongs to the caller. Discard partial contents on failure.
 * A projection uses 2496 header and descriptor bytes, compressed
 * coefficients and 136 command bytes. Other graphs fit in 5832 bytes. */
enum { NPU_SMALL_BYTES = 5832, NPU_PROJECTION_BYTES = 2496 + NPU_LINEAR_COEFF_MAX + 136 };
struct npu_buffer { uint32_t *words; size_t bytes; };
size_t npu_matrix(struct npu_buffer out, enum npu_op op,
                  uint32_t rows, uint32_t cols, unsigned fraction);
size_t npu_convolution(struct npu_buffer out, const struct npu_conv *conv);

size_t npu_projection(struct npu_buffer out, const struct npu_linear *linear);

/* Emulator scratch is separate from compilation. Keep it off task stacks. */
struct npu_workspace {
    uint32_t canonical[NPU_PROJECTION_BYTES / 4];
    int8_t weights[NPU_LINEAR_FEATURES * NPU_LINEAR_FEATURES];
    int32_t bias[NPU_LINEAR_FEATURES];
    float scales[NPU_LINEAR_FEATURES];
    int16_t input[NPU_LINEAR_FEATURES * NPU_LINEAR_ROWS], output[NPU_LINEAR_FEATURES * NPU_LINEAR_ROWS];
};

/* Matrix inputs are concatenated in operand order. The emulator reads
 * unpatched graphs and raw codes, with exact byte counts. Discard the output
 * on error. All buffers must be disjoint. */
int npu_emulate(struct npu_workspace *work, const void *graph, size_t bytes, const void *input, size_t in_bytes,
                void *output, size_t out_bytes);
#endif
