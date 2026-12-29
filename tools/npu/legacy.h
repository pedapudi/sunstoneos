#ifndef NPU_LEGACY_H
#define NPU_LEGACY_H

#include "nbg_model.h"
#include "npucc.h"

/* Only the host emulator can read the extended fixed format. */
#ifdef NBG_MODEL_OFFLINE
/* Host only, after nbg_assembly_layout and exact port length checks. */
int npu_host_vision(struct npu_workspace *, const struct nbg_model *, const uint8_t *, uint8_t *,
                    struct npu_buffer graph, int sdk);
#define npu_emulator_open nbg_model_inspect
#define npu_extended_model(m) ((m)->header.version == NBG_MODEL_EXTENDED_VERSION)
#else
#define npu_emulator_open nbg_model_open
#define npu_extended_model(m) 0
#endif

int npu_published_model(const struct nbg_model *);

/* Check the compiler's own output with NPU_GRAPH_BYTES of disjoint scratch. */
int npu_vision_ready(const struct nbg_model *, uint8_t *memory);
/* CPU evaluation of native and pinned legacy UINT8 image graphs. The caller checks
 * exact external tensor sizes and disjoint buffers before entry. */
int npu_legacy(struct npu_workspace *work, const struct nbg_model *model,
               const uint8_t *input, uint8_t *output, const struct npu_cancel *cancel);
/* Return the number of bytes of recovered parameters in decoded.canonical
 * or zero on failure. shufflenet.py reads each header, OIHW bank and bias.
 * lenet.py also reads per-bank image geometry and the two port scales. */
size_t npu_legacy_parameters(struct npu_workspace *, const struct nbg_model *);
#endif
