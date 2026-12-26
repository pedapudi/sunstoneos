/* SPDX-License-Identifier: MIT
 * Render context fields and initialization follow pvr_queue.c, pvr_context.c,
 * pvr_stream_defs.c and the firmware ABI headers.
 * Copyright (c) 2023 Imagination Technologies Ltd. See LICENSE.pvr.
 */
#include "pvr_render_context.h"
#include "pvr_internal.h"
#include <string.h>

int pvr_render_context_build(const struct pvr_render_context_config *c,
    const struct pvr_compute_buffer b[PVR_RENDER_CONTEXT_REGIONS])
{
    if (!a733_span_excl_nonempty(c, sizeof(*c)) ||
        !a733_span_excl_nonempty(b, sizeof(*b) * PVR_RENDER_CONTEXT_REGIONS) ||
        c->bvnc != PVR_FW_A733_BVNC || c->priority > 2 || !c->callstack ||
        (c->callstack & 63) || c->callstack >= (UINT64_C(1) << 40)) return 0;
    static const uint32_t required[] = {680, 160, 32, 32, 0, 32, 0, 32};
    for (unsigned i = 0; i < PVR_RENDER_CONTEXT_REGIONS; ++i) {
        const struct pvr_compute_buffer *x = b + i;
        if (!a733_span_excl_nonempty(x->cpu, x->bytes) ||
            !a733_extents_disjoint_prechecked((uintptr_t)x->cpu, x->bytes, (uintptr_t)c, sizeof(*c)) ||
            !a733_extents_disjoint_prechecked((uintptr_t)x->cpu, x->bytes, (uintptr_t)b, sizeof(*b) * PVR_RENDER_CONTEXT_REGIONS)) return 0;
        if (i == PVR_RENDER_GEOM_RING || i == PVR_RENDER_FRAG_RING) {
            if (x->bytes < 2048 || x->bytes > PVR_CCCB_MAX_BYTES || (x->bytes & (x->bytes - 1))) return 0;
        } else if (x->bytes != required[i]) return 0;
        if (!pvr_fw_heap_valid(x->address, x->bytes, 8)) return 0;
        for (unsigned j = 0; j < i; ++j)
            if (!a733_extents_disjoint_prechecked((uintptr_t)x->cpu, x->bytes, (uintptr_t)b[j].cpu, b[j].bytes) ||
                !((uint64_t)x->address + x->bytes <= b[j].address ||
                  (uint64_t)b[j].address + b[j].bytes <= x->address)) return 0;
    }
    if (!pvr_fw_vm_record_valid(b[PVR_RENDER_VM].cpu, c->live_root)) return 0;
    unsigned char *context = b[PVR_RENDER_CONTEXT].cpu;
    memset(context, 0, PVR_RENDER_CONTEXT_BYTES);
    memset(b[PVR_RENDER_GEOM_STATE].cpu, 0, PVR_RENDER_GEOM_STATE_BYTES);
    memset(b[PVR_RENDER_FRAG_STATE].cpu, 0, PVR_RENDER_FRAG_STATE_BYTES);
    for (unsigned q = 0; q < 2; ++q) {
        pvr_fw_common_context_fill(context + 152 * q,
            b[q ? PVR_RENDER_FRAG_CONTROL : PVR_RENDER_GEOM_CONTROL].address,
            b[q ? PVR_RENDER_FRAG_RING : PVR_RENDER_GEOM_RING].address,
            b[q ? PVR_RENDER_FRAG_STATE : PVR_RENDER_GEOM_STATE].address,
            c->priority, q ? 3 : 2, b[PVR_RENDER_VM].address, c->context_id, c->process_id);
    }
    pvr_put64((unsigned char *)b[PVR_RENDER_GEOM_STATE].cpu + 8, c->callstack);
    for (unsigned i = 0; i < PVR_RENDER_SWITCH_WORDS; ++i)
        pvr_put64(context + 304 + 8 * i, c->switch_registers[i]);
    return 1;
}
