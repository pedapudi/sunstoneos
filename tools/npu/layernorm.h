#ifndef SUNSTONE_NPU_LAYERNORM_H
#define SUNSTONE_NPU_LAYERNORM_H
#include <stdint.h>

enum { NPU_LN_TABLE = 4108, NPU_LN_COEFF = 4160 };

/* Each block of up to 64 rows runs moments, statistics and normalization.
 * The parameter and affine passes split columns into equal groups that
 * each fit the seven-bit tile width. */
static inline unsigned npu_layernorm_blocks(uint32_t rows) { return (rows + 63) / 64; }
static inline unsigned npu_layernorm_groups(uint32_t cols) { return (cols + 126) / 127; }

static inline unsigned npu_layernorm_steps(uint32_t rows, uint32_t cols)
{
    if (!(rows == 16 && (cols == 64 || cols == 176)) && !(rows == 128 && cols == 176)) return 0;
    return 3 * npu_layernorm_blocks(rows) + 2 * npu_layernorm_groups(cols);
}

static inline unsigned npu_layernorm_patches(uint32_t rows, uint32_t cols)
{
    return 1 + 11 * npu_layernorm_blocks(rows) + 7 * npu_layernorm_groups(cols);
}

static inline unsigned npu_layernorm_states(uint32_t rows, uint32_t cols)
{
    return 40 + (120 + 168 + 104) * npu_layernorm_blocks(rows) + 2 * 120 * npu_layernorm_groups(cols);
}

/* Each beta and gamma must remain finite in output code units. */
int npu_layernorm_parameters(uint32_t cols, const float *beta, const float *gamma, unsigned output_fl);

/* After checking steps, pass disjoint sections sized for steps descriptors,
 * steps + 1 operations and state ranges, the patch count and state bytes
 * above, NPU_LN_COEFF bytes of coefficients and one SRAM size word. */
int npu_layernorm_lower(uint32_t rows, uint32_t cols, uint32_t *descriptors,
                        uint32_t *operations, uint32_t *patches, uint32_t *ranges,
                        uint32_t *states, uint32_t *coeff, uint32_t *sram,
                        unsigned input_fl, unsigned output_fl);

/* Canonical table and one binary32 offset and gain per column.
 * The packed Q1 through Q15 buffers may be unaligned. For nearly constant
 * rows, rounding in E[x*x] - E[x]^2 can invert the gain. */
int npu_layernorm_evaluate(uint32_t rows, uint32_t cols, const uint32_t *coeff,
                           const float *beta, const float *gamma,
                           const void *input, void *output, unsigned input_fl, unsigned output_fl);
#endif
