#ifndef SUNSTONE_NPU_LAYERNORM_H
#define SUNSTONE_NPU_LAYERNORM_H
#include <stdint.h>

enum { NPU_LN_MAX_AXIS = 8191, NPU_LN_TABLE = 4108, NPU_LN_COEFF = 4160 };

/* Each block of up to 64 rows runs moments, statistics and normalization.
 * The parameter and affine passes split columns into groups that
 * each fit the seven-bit tile width. */
static inline unsigned npu_layernorm_blocks(uint32_t rows) { return (rows + 63) / 64; }
static inline unsigned npu_layernorm_groups(uint32_t cols) { return (cols + 126) / 127; }

static inline unsigned npu_layernorm_steps(uint32_t rows, uint32_t cols)
{
    /* Both axes must fit their 13-bit fields. Check the padded SRAM
     * allocation, including the shared image cache, during lowering. */
    if (!rows || !cols || rows > NPU_LN_MAX_AXIS || cols > NPU_LN_MAX_AXIS) return 0;
    return 3 * npu_layernorm_blocks(rows) + 2 * npu_layernorm_groups(cols);
}

static inline unsigned npu_layernorm_patches(uint32_t rows, uint32_t cols)
{
    return 1 + 11 * npu_layernorm_blocks(rows) + 7 * npu_layernorm_groups(cols);
}

static inline unsigned npu_layernorm_states(uint32_t rows, uint32_t cols)
{
    return 40 + (120 + 168 + 104) * npu_layernorm_blocks(rows) + 2 * 120 * npu_layernorm_groups(cols)
           + 16 * ((cols <= 16) + (cols <= 32));
}

/* Each beta and gamma must remain finite in output code units. */
int npu_layernorm_parameters(uint32_t cols, const float *beta, const float *gamma, unsigned output_fl);

/* Standalone input Q1 to Q15, output Q1 to Q31.
 * After checking steps, pass disjoint sections sized for steps descriptors,
 * steps + 1 operations and state ranges, the patch count and state bytes
 * above, NPU_LN_COEFF bytes of coefficients and one SRAM size word. */
int npu_layernorm_lower(uint32_t rows, uint32_t cols, uint32_t *descriptors,
                        uint32_t *operations, uint32_t *patches, uint32_t *ranges,
                        uint32_t *states, uint32_t *coeff, uint32_t *sram,
                        unsigned input_fl, unsigned output_fl);

/* Each 128 x 176 normalization uses ten descriptors, ten operations
 * and ranges, 38 patches, 1264 state bytes and one NPU_LN_COEFF buffer.
 * Setup adds one operation, range and patch plus 40 state bytes.
 * Pass the graph section bases, the local coefficient buffer and the
 * exclusive SRAM limit. For OUTPUT and QKV, supply the number of passes
 * between the normalizations. For GLU, pass the number of steps already
 * emitted through the residual add. Input codes represent code * 2^-input_fl with
 * input_fl in [-15,15]. */
enum npu_ln_site {
    NPU_LN_INPUT,  /* Emit setup and descriptors 0..9 from graph input 0. */
    NPU_LN_OUTPUT, /* Normalize from SRAM to graph output 0. */
    NPU_LN_QKV,    /* Normalize from output 0 to the QKV projections. */
    NPU_LN_GLU     /* Normalize output 0 for the GLU projection. */
};

int npu_layernorm_embedded(enum npu_ln_site site, unsigned middle, uint32_t sram_end, int input_fl, unsigned output_fl,
                           uint32_t *descriptors, uint32_t *operations, uint32_t *patches,
                           uint32_t *ranges, uint32_t *states, uint32_t *coeff);

/* Canonical table and one binary32 offset and gain per column.
 * Packed inputs (Q-15 to Q15) and outputs (Q1 to Q31) may be unaligned. For nearly constant
 * rows, rounding in E[x*x] - E[x]^2 can invert the gain. */
int npu_layernorm_evaluate(uint32_t rows, uint32_t cols, const uint32_t *coeff,
                           const float *beta, const float *gamma,
                           const void *input, void *output, int input_fl, unsigned output_fl);
#endif
