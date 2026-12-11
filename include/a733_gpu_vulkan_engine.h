/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_A733_GPU_VULKAN_ENGINE_H
#define SUNSTONE_A733_GPU_VULKAN_ENGINE_H

#include "pvr_cccb.h"
#include "pvr_fw_heap.h"
#include "pvr_job_stream.h"
#include "sunstone_gpu_vulkan.h"

struct pvr_gpu_service;
struct a733_vk_vm;

struct a733_vk_engine {
    struct pvr_cccb ring;
    enum pvr_job_kind kind;
    struct pvr_fw_object fw;
    volatile uint32_t *timeline_cpu;
    uint32_t timeline_fw, sequence, resets;
    struct a733_vk_engine *next;

    struct pvr_gpu_service *service;
    struct umem_buf storage;
    struct pvr_ccb_token cleanup;
    /* Each of the five PDS address registers names code and data. */
    struct { uint64_t va; size_t bytes; } pins[5 * 2];
    unsigned pin_count;
    int cleanup_sent;
};

struct a733_vk_engines {
    struct pvr_gpu_service *service;
    struct pvr_fw_heap *heap;
    struct a733_vk_vm *vm;
    struct pvr_fw_object *vm_record;
    uint32_t owner;
    struct a733_vk_engine *head;
};

struct a733_vk_engine *a733_vk_engine_lookup(struct a733_vk_engines *, uint64_t id);
/* Worker-owned. Publish and flush the heap before returning a successful
 * CREATE to Mesa. A refused CREATE with an engine marked retiring needs the
 * same flush and release as a successful CLEANUP. */
int a733_vk_engine_create(struct a733_vk_engines *, const struct ss_gpu_vk_engine_create *,
                          struct a733_vk_engine **, uint64_t deadline);
/* Only after the engine's jobs retire. PENDING with waiting set sleeps for a
 * firmware event. OK marks the firmware mapping for retirement. */
int a733_vk_engine_cleanup(struct a733_vk_engines *, struct a733_vk_engine *,
                           uint64_t now, uint64_t deadline, int *waiting);
/* The owning firmware heap must have completed the removal flush. */
int a733_vk_engine_release(struct a733_vk_engines *, struct a733_vk_engine *);
/* After the firmware has stopped and the heap has released all mappings. */
int a733_vk_engine_reset_stopped(struct a733_vk_engines *);

#endif
