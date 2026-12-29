#ifndef SUNSTONE_NPU_ATTN_H
#define SUNSTONE_NPU_ATTN_H
#include "attention.h"
#include "transpose.h"

/* One cursor for the score, reduction, history and normalization stages.
 * A shader consumes a step but no neural descriptor. Layers retain their
 * original identities when a view removes a copy or a vector load. */
enum { ATTN_LAYERS = 24, ATTN_NATIVE_NN = 36, ATTN_REFERENCE_NN = 57 };
/* The weights overwrite the low score matrix. Reserve the store's
 * scratch above it, then keep the maximum until both differences finish. */
enum { ATTN_MAXIMUM = 96 * 1024 + 4 * 64 * 128 * 2 + NPU_TRANSPOSE_SCRATCH };
struct attn_sections {
    uint32_t *d, *operations, *patches, *ranges, *states, *coeff, *shader;
    uint32_t layer[ATTN_LAYERS], first[ATTN_LAYERS];
    uint32_t step, neural, patch, offset, slot;
    int direct;
};

void attn_emit(struct attn_sections *s, uint32_t layer, uint32_t sub, uint32_t kind,
               const uint32_t data[][7], uint32_t count, uint32_t slots, int more);
int attn_dot_lower(struct attn_sections *s, const struct npu_attention *f);
int attn_reduce_lower(struct attn_sections *s, const struct npu_attention *f);
int attn_rescale_lower(struct attn_sections *s, const struct npu_attention *f);
void attn_broadcast(uint32_t *d, unsigned cols, unsigned shift);
int attn_weighted_lower(struct attn_sections *s, const struct npu_attention *f);
int attn_finish_lower(struct attn_sections *s, const struct npu_attention *f);

/* Four 64-query heads. The packed products retain all 128 content and
 * 191 position columns. Scratch first holds 256 rows of 44 query codes. */
int attn_scores_run(const uint32_t *d, const void *query, const void *key,
                    const void *position, void *content, void *relative, void *scratch);
int attn_weighted_run(const uint32_t *d, const void *weight, const void *v, void *weighted);

/* Four heads with 64 queries each. Content and masked scores have 128
 * columns and may alias. Relative scores keep their original pitch.
 * Mask and previous maximum hold 128 and 256 finite binary16 values.
 * Maximum receives 256 signed codes in graph output 0. */
int attn_reduce_evaluate(const struct npu_attention *f, const int16_t *content,
                         const int16_t *relative, const void *mask, const void *previous,
                         int16_t *masked, void *maximum);

/* Pass the validated coefficient section. Each of 4 heads has 64 rows
 * of 128 scores. Weight can overwrite masked. Maximum (signed codes),
 * previous (half) and gain (signed codes) contain one value per row. */
int attn_rescale_evaluate(const struct npu_attention *f, const uint32_t *coeff,
                          const int16_t *masked, const void *maximum, const void *previous,
                          int16_t *weight, int16_t *gain);

/* Four heads of 64 queries. Each weighted row ends in the weight sum.
 * Context and output have 44 codes per row, both sums one per row. */
int attn_finish_run(const struct npu_attention *f, const int16_t weighted[256 * 45],
                    const int16_t gain[256], const void *context, const void *previous_sum,
                    void *sum, void *output);
#endif
