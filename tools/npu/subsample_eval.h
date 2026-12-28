#ifndef SUNSTONE_NPU_SUBSAMPLE_EVAL_H
#define SUNSTONE_NPU_SUBSAMPLE_EVAL_H
#include "subsample.h"
#include "cancel.h"

/* Three folded rows, one 3x3 patch and one projection input, in INT16s. */
enum { NPU_SUBSAMPLE_SCRATCH = 176 * (3 * 40 + 9 + 20) };

/* Disjoint buffers. Input packs [515,80] features followed by the
 * [258,41] mask. Output holds [128,176] codes. Both can be unaligned. */
int npu_subsample_evaluate(const struct npu_subsample_kernel stages[3],
                           const void *input, void *output, int16_t *scratch, const struct npu_cancel *cancel);
#endif
