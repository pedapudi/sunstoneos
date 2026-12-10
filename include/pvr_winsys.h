/* SPDX-License-Identifier: Apache-2.0
 * Minimal kernel-side interface for Mesa's PowerVR Vulkan winsys layer
 * (docs/designs/gpu-graphics.md). Mesa builds command streams and allocates
 * GPU VAs from leases; SunstoneOS owns firmware, VM/TLB, CCCB/KCCB, fences,
 * power and display handoff. */
#ifndef SUNSTONE_PVR_WINSYS_H
#define SUNSTONE_PVR_WINSYS_H
#include "pvr_cccb.h"
#include "pvr_firmware.h"
#include "pvr_gpu_flush.h"
#include "pvr_gpu_vm.h"
#include "pvr_render_target.h"
#include <stddef.h>
#include <stdint.h>

enum pvr_winsys_status {
    PVR_WINSYS_OK = 0, PVR_WINSYS_BUSY = 1, PVR_WINSYS_TIMEOUT = 2,
    PVR_WINSYS_REFUSED = 3, PVR_WINSYS_PARKED = 4, PVR_WINSYS_FAULT = 5
};
enum pvr_winsys_context_kind { PVR_WINSYS_CONTEXT_COMPUTE = 1, PVR_WINSYS_CONTEXT_RENDER = 2 };
struct pvr_winsys_handle { uint32_t id, generation; };
struct pvr_winsys_device_info {
    uint64_t bvnc;
    uint32_t fw_major, fw_minor, fw_build, phys_address_bits, virt_address_bits, core_clock_hz, max_in_flight;
};
struct pvr_winsys_context_desc {
    enum pvr_winsys_context_kind kind;
    struct pvr_winsys_handle vm;
    uint32_t priority, switch_register_count;
    uint64_t callstack_gpu, switch_registers[8];
};
struct pvr_winsys_hwrt_desc {
    struct pvr_winsys_handle vm;
    struct pvr_render_profile profile;
    uint32_t free_list_pages;
};
struct pvr_winsys_sync_range { uint32_t lease, flags; uint64_t offset, bytes; };
struct pvr_winsys_submit {
    struct pvr_winsys_handle context;
    uint32_t queue_index, command_count, sync_count;
    const struct pvr_cccb_command *commands;
    const struct pvr_winsys_sync_range *syncs;
    uint64_t not_after_us, hang_budget_us;
};
struct pvr_winsys_fence { struct pvr_winsys_handle context; uint32_t serial, queue_index; };
struct pvr_winsys_present {
    uint32_t lease, format, width, height, stride_bytes;
    uint64_t offset_bytes;
    struct pvr_winsys_fence wait_fence;
};
struct pvr_winsys_ops {
    int (*device_info)(void *ctx, struct pvr_winsys_device_info *out);
    int (*vm_create)(void *ctx, struct pvr_winsys_handle *out);
    int (*vm_destroy)(void *ctx, struct pvr_winsys_handle vm);
    int (*vm_map)(void *ctx, struct pvr_winsys_handle vm, const struct pvr_gpu_mapping *maps, size_t count);
    int (*vm_unmap)(void *ctx, struct pvr_winsys_handle vm, uint64_t gpu_address, size_t bytes);
    int (*vm_flush)(void *ctx, struct pvr_winsys_handle vm, enum pvr_gpu_flush_level level, uint64_t timeout_us);
    int (*context_create)(void *ctx, const struct pvr_winsys_context_desc *desc, struct pvr_winsys_handle *out);
    int (*context_destroy)(void *ctx, struct pvr_winsys_handle context, uint64_t timeout_us);
    int (*hwrt_create)(void *ctx, const struct pvr_winsys_hwrt_desc *desc, struct pvr_winsys_handle *out, uint32_t *fw_hwrt_address);
    int (*hwrt_destroy)(void *ctx, struct pvr_winsys_handle hwrt, uint64_t timeout_us);
    int (*submit)(void *ctx, const struct pvr_winsys_submit *submit, struct pvr_winsys_fence *out_fence);
    int (*fence_poll)(void *ctx, struct pvr_winsys_fence fence);
    int (*fence_wait)(void *ctx, struct pvr_winsys_fence fence, uint64_t timeout_us);
    int (*recover)(void *ctx, uint64_t timeout_us);
    int (*present)(void *ctx, const struct pvr_winsys_present *present, uint64_t timeout_us);
};
#endif
