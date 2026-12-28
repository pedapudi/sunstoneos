#ifndef SUNSTONE_NPU_SUBSAMPLE_H
#define SUNSTONE_NPU_SUBSAMPLE_H

#include "depthwise.h"

enum npu_subsample_stage { NPU_SUB_FOLD, NPU_SUB_CONV, NPU_SUB_PROJ };

struct npu_subsample_kernel {
    const int16_t *weights;  /* OIHW, 176 outputs with 20, 1584 or 3520 taps each */
    const int32_t *bias;     /* 176 entries in input times weight units */
    struct npu_depthwise_dict dict;  /* Zero selects dense codes ranked by tap frequency. */
};

uint32_t npu_subsample_weights(enum npu_subsample_stage stage);

/* Decode borrows caller storage. Compare a full re-encoding before use. */
int npu_subsample_encode(enum npu_subsample_stage stage, const struct npu_subsample_kernel *kernel,
                         uint8_t *coeff, uint32_t capacity, uint32_t *bytes);
int npu_subsample_decode(enum npu_subsample_stage stage, const uint8_t *coeff, uint32_t bytes,
                         struct npu_subsample_kernel *kernel, int16_t *weights, int32_t *bias);

#endif
