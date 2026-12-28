#ifndef SUNSTONE_NPU_ATTN_DOT_H
#define SUNSTONE_NPU_ATTN_DOT_H
#include "attention.h"

/* Populate steps 0 through 10 and 31 through 34 of the attention graph. */
int attn_dot_lower(struct attn_sections *s, const struct npu_attention *f);

/* Pass the verified descriptor section and disjoint packed INT16 buffers.
 * Query holds two groups of four [64][44] heads. Key and position have
 * four [44][128] and [44][191] heads. Content and relative have four
 * [64][128] and [64][190] heads. Scratch holds four [64][191] heads. */
int attn_scores_run(const uint32_t *d, const void *query, const void *key,
                    const void *position, void *content, void *relative, void *scratch);

/* Four products [64][128] x [128][45] yield [64][45] per head. */
int attn_weighted_run(const uint32_t *d, const void *weight, const void *v, void *weighted);
#endif
