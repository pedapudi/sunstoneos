#ifndef SUNSTONE_NPU_ATTENTION_H
#define SUNSTONE_NPU_ATTENTION_H
#include <stdint.h>

/* Whole, zero-initialized section bases. Counts and offsets are in the
 * original section units. The shader occupies step 49 but no NN row. */
struct attn_sections {
    uint32_t *d, *operations, *patches, *ranges, *states, *coeff;
};
struct npu_attention {
    int q, k, position, v, context, previous_sum;
    int maximum, sum, output;
    int content, relative, combined, mask, diff, weight, weighted;
    int delta, prior_delta, gain, numerator, history;
    /* The reference shader rounds the approximate hardware quotient.
     * For fresh graphs, check the midpoint against the original mass. */
    int check_midpoint;
};
#endif
