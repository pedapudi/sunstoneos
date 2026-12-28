#ifndef SUNSTONE_NPU_ATTN_RESCALE_H
#define SUNSTONE_NPU_ATTN_RESCALE_H
#include "attention.h"

/* Steps 21..30 and 35..37 share the maximum in output 0. The intervening
 * matrix products consume the weights and leave their results in SRAM. */
int attn_rescale_lower(struct attn_sections *s, const struct npu_attention *f);

/* Pass the validated coefficient section. Each of 4 heads has 64 rows
 * of 128 scores. Weight can overwrite masked. Maximum (signed codes),
 * previous (half) and gain (signed codes) contain one value per row. */
int attn_rescale_evaluate(const struct npu_attention *f, const uint32_t *coeff,
                          const int16_t *masked, const void *maximum, const void *previous,
                          int16_t *weight, int16_t *gain);
#endif
