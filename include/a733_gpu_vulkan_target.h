/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_A733_GPU_VULKAN_TARGET_H
#define SUNSTONE_A733_GPU_VULKAN_TARGET_H
#include "pvr_cccb.h"
#include "pvr_fw_heap.h"
#include "pvr_gpu_events.h"
#include "sunstone_gpu_vulkan.h"

struct pvr_gpu_service;
struct a733_vk_vm;
struct a733_vk_list;

struct a733_vk_target {
    struct pvr_cccb geom, frag;
    uint32_t timeline_fw[2], data_fw[2], resets, sequence;
    volatile uint32_t *timeline_cpu[2];
    uint64_t callstack;
    struct a733_vk_target *next;
    struct a733_vk_list *lists[2];
    struct umem_buf storage;
    struct pvr_fw_object fw;
    struct pvr_gpu_service *service;
    struct { uint64_t va; size_t bytes; } pins[1 + 6 + 2 + 4 * 3]; /* callstack, HWRT, state and switch PDS pointers */
    unsigned pin_count;
};

struct a733_vk_targets {
    struct pvr_gpu_service *service;
    struct pvr_fw_heap *heap;
    struct a733_vk_vm *vm;
    struct pvr_fw_object *vm_record;
    uint32_t owner;
    struct a733_vk_target *targets, *target;
    struct a733_vk_list *lists, *list, *growth, *growth_tail;
    struct ss_gpu_vk_reply *reply;
    unsigned op, phase, waiting, grow_waiting, cleanup_index, cleanup_sent;
    int result;
    struct pvr_ccb_token token;
};
struct a733_vk_target *a733_vk_target_lookup(struct a733_vk_targets *, uint64_t id);
/* Commit the dataset bank when an otherwise accepted render is enqueued.
 * Geometry-only submissions retain the same target and bank until its final
 * fragment is accepted. Refusal leaves the dataset unchanged. */
int a733_vk_target_hwrt_accept(struct a733_vk_target *, uint32_t index, int has_fragment);
/* Worker-serialized. reply persists until step finishes. PENDING with waiting
 * set sleeps for a firmware event, otherwise run another bounded CPU step. */
int a733_vk_objects_begin(struct a733_vk_targets *, const struct ss_gpu_vk_request *,
                          struct ss_gpu_vk_reply *, uint64_t now, uint64_t deadline);
int a733_vk_objects_step(struct a733_vk_targets *, uint64_t now, uint64_t deadline);
/* Event returns one for consumed, zero for foreign, negative on a protocol fault. */
int a733_vk_objects_event(struct a733_vk_targets *, const struct pvr_gpu_event *, uint64_t deadline);
int a733_vk_objects_grow(struct a733_vk_targets *, uint64_t now);
uint64_t a733_vk_objects_wake(const struct a733_vk_targets *);
int a733_vk_objects_empty(const struct a733_vk_targets *);
/* Only after stopped firmware and pvr_fw_heap_reset_stopped, before VM teardown. */
int a733_vk_objects_reset_stopped(struct a733_vk_targets *);
#endif
