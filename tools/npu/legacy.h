#ifndef NPU_LEGACY_H
#define NPU_LEGACY_H

#include "nbg_model.h"
#include "npucc.h"

enum { NPU_SDK_SOFTMAX = 1, NPU_SDK_LOGITS, NPU_SDK_PLANAR };

/* Only the host emulator can read the extended fixed format. */
#ifdef NBG_MODEL_OFFLINE
/* After host inspection and exact port length checks. Reuse the graph
 * reconstruction space for live tensors. NULL work checks only the
 * initialized addresses of a freshly compiled native graph. */
int npu_host_vision(struct npu_workspace *, const struct nbg_model *, const uint8_t *, uint8_t *,
                    struct npu_buffer graph, int sdk, uint32_t steps);
/* One packed INT16 tile in VIP SRAM, consumed by the next shader. */
int npu_host_accumulate(struct npu_workspace *, const struct nbg_model *, const struct nbg_operation *,
                        uint8_t *input, uint8_t *sram, uint32_t steps);
#define npu_emulator_open nbg_model_inspect
#define npu_extended_model(m) ((m)->header.version == NBG_MODEL_EXTENDED_VERSION)
#else
#define npu_emulator_open nbg_model_open
#define npu_extended_model(m) 0
#endif

int npu_published_model(const struct nbg_model *);

/* CPU evaluation of native image graphs and pinned legacy UINT8 graphs. The caller checks
 * exact external tensor sizes and disjoint buffers before entry. */
int npu_legacy(struct npu_workspace *work, const struct nbg_model *model,
               const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel);
/* Return the number of bytes of recovered parameters in decoded.canonical
 * or zero on failure. shufflenet.py reads each header, OIHW bank and bias.
 * lenet.py also reads per-bank image geometry and the two port scales. */
size_t npu_legacy_parameters(struct npu_workspace *, const struct nbg_model *);
#endif
