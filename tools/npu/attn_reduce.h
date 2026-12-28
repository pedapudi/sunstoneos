#ifndef SUNSTONE_NPU_ATTN_REDUCE_H
#define SUNSTONE_NPU_ATTN_REDUCE_H
#include "attention.h"

/* Attention steps 11..20, including the first activation table. */
int attn_reduce_lower(struct attn_sections *s, const struct npu_attention *f);

/* Four heads with 64 queries each. Content and masked scores have 128
 * columns and may alias. The shifted relative scores have stride 190.
 * Mask and previous maximum hold 128 and 256 finite binary16 values.
 * Maximum receives 256 signed codes in graph output 0. */
int attn_reduce_evaluate(const struct npu_attention *f, const int16_t *content,
                         const int16_t *relative, const void *mask, const void *previous,
                         int16_t *masked, void *maximum);
#endif
