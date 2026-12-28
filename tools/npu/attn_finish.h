#ifndef SUNSTONE_NPU_ATTN_FINISH_H
#define SUNSTONE_NPU_ATTN_FINISH_H
#include "attention.h"

/* Operations 38..48 and 50..57. The enclosing graph emits the reciprocal
 * shader at 49, with its result immediately above the numerator ring. */
int attn_finish_lower(struct attn_sections *s, const struct npu_attention *f);

/* Four heads of 64 queries. Each weighted row ends in the weight sum.
 * Context and output have 44 codes per row, both sums one per row. */
int attn_finish_run(const struct npu_attention *f, const int16_t weighted[256 * 45],
                    const int16_t gain[256], const void *context, const void *previous_sum,
                    void *sum, void *output);
#endif
