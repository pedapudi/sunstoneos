/* SPDX-License-Identifier: MIT
 * Compute context fields and initialization follow pvr_queue.c, pvr_context.c,
 * pvr_stream_defs.c and the firmware ABI headers.
 * Copyright (c) 2023 Imagination Technologies Ltd. See LICENSE.pvr.
 */
#include "pvr_compute_context.h"
#include "pvr_internal.h"
#include <string.h>

int pvr_compute_context_build(const struct pvr_compute_config *c,
    const struct pvr_compute_buffer b[PVR_COMPUTE_REGIONS])
{
    if (!a733_span_excl_nonempty(c, sizeof(*c)) || !a733_span_excl_nonempty(b, sizeof(*b) * PVR_COMPUTE_REGIONS) ||
        c->bvnc != PVR_FW_A733_BVNC || c->priority > 2) return 0;
    static const uint32_t required[] = {PVR_COMPUTE_CONTEXT_BYTES, PVR_COMPUTE_STATE_BYTES,
        PVR_CCCB_CONTROL_BYTES, 0, PVR_GPU_VM_CONTEXT_BYTES};
    for (unsigned i = 0; i < PVR_COMPUTE_REGIONS; ++i) {
        const struct pvr_compute_buffer *x = &b[i];
        if (!a733_span_excl_nonempty(x->cpu, x->bytes) ||
            !a733_extents_disjoint_prechecked((uintptr_t)x->cpu, x->bytes, (uintptr_t)c, sizeof(*c)) ||
            !a733_extents_disjoint_prechecked((uintptr_t)x->cpu, x->bytes, (uintptr_t)b, sizeof(*b) * PVR_COMPUTE_REGIONS)) return 0;
        if (i == PVR_COMPUTE_COMMANDS) {
            if (x->bytes < 256 || x->bytes > PVR_CCCB_MAX_BYTES || (x->bytes & (x->bytes - 1))) return 0;
        } else if (x->bytes != required[i]) return 0;
        unsigned align = i == PVR_COMPUTE_STATE ? 4 : 8;
        if (!pvr_fw_heap_valid(x->address, x->bytes, align)) return 0;
        for (unsigned j = 0; j < i; ++j) {
            if (!a733_extents_disjoint_prechecked((uintptr_t)x->cpu, x->bytes, (uintptr_t)b[j].cpu, b[j].bytes) ||
                !((uint64_t)x->address + x->bytes <= b[j].address ||
                  (uint64_t)b[j].address + b[j].bytes <= x->address)) return 0;
        }
    }
    if (!pvr_fw_vm_record_valid(b[PVR_COMPUTE_VM].cpu, c->live_root)) return 0;

    unsigned char *context = b[PVR_COMPUTE_CONTEXT].cpu;
    memset(context, 0, PVR_COMPUTE_CONTEXT_BYTES);
    memset(b[PVR_COMPUTE_STATE].cpu, 0, PVR_COMPUTE_STATE_BYTES);
    pvr_fw_common_context_fill(context, b[PVR_COMPUTE_CONTROL].address,
        b[PVR_COMPUTE_COMMANDS].address, b[PVR_COMPUTE_STATE].address, c->priority, 4,
        b[PVR_COMPUTE_VM].address, c->context_id, c->process_id);
    for (unsigned i = 0; i < PVR_COMPUTE_SWITCH_REGISTERS; ++i)
        pvr_put64(context + 152 + 8 * i, c->switch_registers[i]);
    return 1;
}
