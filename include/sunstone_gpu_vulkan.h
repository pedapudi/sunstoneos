/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_GPU_VULKAN_H
#define SUNSTONE_GPU_VULKAN_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum ss_gpu_vk_op {
    SS_GPU_VK_SPACE_CREATE, SS_GPU_VK_SPACE_DROP, SS_GPU_VK_MAP, SS_GPU_VK_UNMAP,
    SS_GPU_VK_LIST_CREATE, SS_GPU_VK_LIST_DROP, SS_GPU_VK_TARGET_CREATE, SS_GPU_VK_TARGET_DROP,
    SS_GPU_VK_RENDER, SS_GPU_VK_SYNC_CREATE, SS_GPU_VK_SYNC_DROP, SS_GPU_VK_SYNC_RESET,
    SS_GPU_VK_SYNC_MOVE, SS_GPU_VK_SYNC_VALUE, SS_GPU_VK_SYNC_SIGNAL, SS_GPU_VK_SYNC_WAIT, SS_GPU_VK_SYNC_JOIN, SS_GPU_VK_QUERY,
    SS_GPU_VK_PM_BO_CREATE, SS_GPU_VK_PM_BO_DROP,
    SS_GPU_VK_ENGINE_CREATE, SS_GPU_VK_ENGINE_DROP, SS_GPU_VK_ENGINE_SUBMIT
};
enum ss_gpu_vk_status { SS_GPU_VK_OK, SS_GPU_VK_PENDING, SS_GPU_VK_REFUSED, SS_GPU_VK_NO_MEMORY,
                        SS_GPU_VK_LOST, SS_GPU_VK_TIMEOUT };
enum ss_gpu_vk_bo_flags { SS_GPU_VK_BYPASS_CACHE = 1u, SS_GPU_VK_PM_PROTECT = 2u };
struct ss_gpu_vk_point { uint64_t id, value; };
struct ss_gpu_vk_stream { const void *data; uint32_t bytes, flags; };
/* Unprotected MAP uses an ss_memory_acquire block. PM_BO_CREATE takes bytes
 * and returns an opaque id in reply.id. PM_PROTECT MAP uses that id as block.
 * No application CPU address exists for this backing. */
struct ss_gpu_vk_map { uint64_t block, offset, bytes, va; uint32_t flags; };
struct ss_gpu_vk_list { uint64_t va; uint32_t initial, maximum, grow, threshold; };
struct ss_gpu_vk_target {
    uint64_t lists[2];                 /* local, global */
    uint64_t callstack, switch_regs[23];
    uint32_t priority;                 /* firmware priority: normal = 1 */
    uint8_t hwrt[136];                 /* drm_pvr_ioctl_create_hwrt_dataset_args, no trusted handles */
};
struct ss_gpu_vk_render {
    uint32_t data_index;
    struct ss_gpu_vk_stream geom, partial, fragment; /* bytes == 0 omits final fragment */
    uint64_t geom_wait, geom_signal, frag_wait, frag_signal;
};
enum ss_gpu_vk_engine { SS_GPU_VK_COMPUTE, SS_GPU_VK_TRANSFER };
struct ss_gpu_vk_engine_create {
    enum ss_gpu_vk_engine kind;
    uint32_t priority;
    /* Compute PDS store0, store1, terminate0, terminate1, resume0, store0_b, resume0_b. */
    uint64_t switch_regs[7];
};
struct ss_gpu_vk_dispatch {
    /* The service snapshots the complete submission and retires its streams
     * in order. The first waits and the last signals. */
    const struct ss_gpu_vk_stream *streams;
    size_t count;
    uint64_t wait, signal;
};
struct ss_gpu_vk_sync {
    uint64_t value, source;            /* create/signal/join value, move source ID */
    uint32_t timeline, wait_any;
    const struct ss_gpu_vk_point *points;
    size_t count;
};
struct ss_gpu_vk_request {
    enum ss_gpu_vk_op op;
    uint64_t space, id;
    union {
        struct ss_gpu_vk_map map;
        struct ss_gpu_vk_list list;
        struct ss_gpu_vk_target target;
        struct ss_gpu_vk_render render;
        struct ss_gpu_vk_engine_create engine;
        struct ss_gpu_vk_dispatch dispatch;
        struct ss_gpu_vk_sync sync;
    };
};
/* Timing samples belong to the most recently retired render submission. They
 * span worker admission to first kick, and first kick to worker observation.
 * QUERY also returns the number of accepted compute and transfer KICKs. */
struct ss_gpu_vk_reply {
    uint64_t id, value;
    uint32_t submit_us, kick_to_done_us;
    uint64_t dispatch_kicks;
};
/* Application's registered GPU owner task. The service copies the descriptors
 * before it returns. GPU accesses continue to require a live mapping of the
 * corresponding ss_memory_acquire block. DROP and UNMAP wait for retirement
 * and the required MMU invalidation before returning OK. SPACE_CREATE opens
 * the graphics service. All IDs returned in reply.id are opaque. */
int ss_gpu_vk_call(const struct ss_gpu_vk_request *, struct ss_gpu_vk_reply *);
/* SYNC_WAIT with an absolute monotonic deadline in nanoseconds. */
int ss_gpu_vk_wait(const struct ss_gpu_vk_request *, uint64_t absolute_timeout_ns);
#ifdef __cplusplus
}
#endif
#endif
