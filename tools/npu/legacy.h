#ifndef NPU_LEGACY_H
#define NPU_LEGACY_H

#include "nbg_model.h"
#include "npucc.h"

/* CPU evaluation of the pinned legacy UINT8 graph. The caller checks
 * exact external tensor sizes and disjoint buffers before entry. */
int npu_legacy(struct npu_workspace *work, const struct nbg_model *model,
               const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel);
#endif
