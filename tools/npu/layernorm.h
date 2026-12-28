#ifndef SUNSTONE_NPU_LAYERNORM_H
#define SUNSTONE_NPU_LAYERNORM_H
#include <stdint.h>

/* One 16-row Q13 matrix. The last two programs process one or two
 * equal groups of columns, each fitting a single horizontal tile. */
enum { NPU_LN_ROWS = 16, NPU_LN_TABLE = 4108, NPU_LN_COEFF = 4160 };

static inline unsigned npu_layernorm_steps(uint32_t rows, uint32_t cols)
{
    if (rows != NPU_LN_ROWS || (cols != 64 && cols != 176)) return 0;
    return 3 + 2 * ((cols + 126) / 127);
}

static inline unsigned npu_layernorm_patches(unsigned steps)
{
    return 12 + 7 * ((steps - 3) / 2);
}

static inline unsigned npu_layernorm_states(unsigned steps)
{
    return 40 + 120 + 168 + 104 + (steps - 3) * 120;
}

/* Each beta and gamma must remain finite in Q13 output units. */
int npu_layernorm_parameters(uint32_t cols, const float *beta, const float *gamma);

/* After checking steps, pass disjoint sections sized for steps descriptors,
 * steps + 1 operations and state ranges, the patch count and state bytes
 * above, NPU_LN_COEFF bytes of coefficients and one SRAM size word. */
int npu_layernorm_lower(uint32_t rows, uint32_t cols, uint32_t *descriptors,
                        uint32_t *operations, uint32_t *patches, uint32_t *ranges,
                        uint32_t *states, uint32_t *coeff, uint32_t *sram);

/* Canonical table and one binary32 offset and gain per column.
 * The packed Q13 input and output buffers may be unaligned. The model
 * approximates the sum engine. Near-constant rows can differ substantially. */
int npu_layernorm_evaluate(uint32_t rows, uint32_t cols, const uint32_t *coeff,
                           const float *beta, const float *gamma,
                           const void *input, void *output);
#endif
