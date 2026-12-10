/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_A733_GPU_VULKAN_SPACE_H
#define SUNSTONE_A733_GPU_VULKAN_SPACE_H

#include "a733_gpu_space.h"
#include "sunstone_gpu_vulkan.h"

struct vk_vm_record;
struct vk_vm_metadata;
struct a733_vk_vm {
    struct a733_gpu_space space;
    struct vk_vm_metadata *metadata;
    struct vk_vm_record *available, *tables, *dirty, *maps, *unmapping, *pm_objects, *pm_preparing;
    int allocation_status, lost;
};

/* One worker owns this VM. Init takes zeroed storage and a private, writable
 * 32-byte firmware memory-context record. The owner publishes that record
 * before using it. Map edits are published to memory before returning. Flush
 * the GPU translation caches before a kick that could use a new mapping. */
int a733_vk_vm_init(struct a733_vk_vm *, struct umem *, uint16_t owner, void *fw_vm_context);
/* Kernel-owned PM BOs have no user mapping. Re-enter create on the same
 * request after PENDING to zero the next slice. IDs survive unmap/remap. */
int a733_vk_vm_pm_create(struct a733_vk_vm *, uint64_t bytes, uint64_t *id);
int a733_vk_vm_pm_drop(struct a733_vk_vm *, uint64_t id);
int a733_vk_vm_map(struct a733_vk_vm *, const struct ss_gpu_vk_map *);

/* Only a whole recorded mapping with no outstanding pins can be removed.
 * unmap_begin clears and publishes PTEs. Call unmap_end after the full GPU
 * MMU flush issued after begin has completed. The ledger keeps the backing
 * alive across both calls. */
int a733_vk_vm_unmap_begin(struct a733_vk_vm *, const struct ss_gpu_vk_map *);
int a733_vk_vm_unmap_end(struct a733_vk_vm *);

/* The range must lie inside one live mapping and have every required flag.
 * The worker pins the mapping for each dependent object's lifetime. */
void *a733_vk_vm_cpu(struct a733_vk_vm *, uint64_t va, size_t bytes, unsigned required_flags);
int a733_vk_vm_pin(struct a733_vk_vm *, uint64_t va, size_t bytes);
int a733_vk_vm_unpin(struct a733_vk_vm *, uint64_t va, size_t bytes);

/* Once no contexts or translations use this catalogue, release its table
 * pages. finish requires every unmap to have completed. reset_stopped is for
 * proved device isolation and can discard mappings and pins. */
int a733_vk_vm_finish(struct a733_vk_vm *);
int a733_vk_vm_reset_stopped(struct a733_vk_vm *);
#endif
