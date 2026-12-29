#ifndef NPU_LEGACY_H
#define NPU_LEGACY_H

#include "nbg_model.h"
#include "npucc.h"

/* Check the compiler's own output with NPU_GRAPH_BYTES of disjoint scratch. */
int npu_vision_ready(const struct nbg_model *, uint8_t *memory);
/* CPU evaluation of native and pinned legacy UINT8 image graphs. The caller checks
 * exact external tensor sizes and disjoint buffers before entry. */
int npu_legacy(struct npu_workspace *work, const struct nbg_model *model,
               const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel);
/* Return the number of bytes of recovered parameters in decoded.canonical
 * or zero on failure. shufflenet.py reads each header, OIHW bank and bias. */
size_t npu_legacy_parameters(struct npu_workspace *, const struct nbg_model *);
#endif
