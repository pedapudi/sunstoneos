/* SPDX-License-Identifier: MIT */
#ifndef SUNSTONE_PVR_VK_SYNC_H
#define SUNSTONE_PVR_VK_SYNC_H
#include "pvr_job_sync.h"
#include "sunstone_gpu_vulkan.h"

struct pvr_vk_sync_block;
/* The GPU worker owns one ID namespace per application GPU address space.
 * IDs and the CPU handles are distinct from firmware addresses and payloads. */
struct pvr_vk_sync_store {
    struct pvr_job_sync_set *set;
    struct pvr_vk_sync_block *blocks;
};
struct pvr_job_sync *pvr_vk_sync_lookup(const struct pvr_vk_sync_store *, uint64_t id);
int pvr_vk_sync_binary_status(const struct pvr_vk_sync_store *, uint64_t id);
/* The worker holds the space throughout each operation. The input points
 * are its private snapshot of the application request. WAIT tests the
 * predicate without blocking the worker; the caller waits on its event. */
int pvr_vk_sync_dispatch(struct pvr_vk_sync_store *, const struct ss_gpu_vk_request *,
                         struct ss_gpu_vk_reply *);
/* Keep the destination handle stable through accepted() or pre-kick
 * refusal/retire(). An uncertain kick retains references until STOP.
 * PENDING with a dirty heap needs a publish/flush/flushed cycle before
 * rebinding. Do not collect spare blocks between that refusal and rebind. */
int pvr_vk_sync_bind(struct pvr_vk_sync_store *, uint64_t wait_id, uint64_t signal_id,
                     struct pvr_job_stage *, struct pvr_job_sync_refs *);
/* A fragment stage in the same combined kick may wait on the staged geometry
 * signal. Both stages must signal distinct destinations. */
int pvr_vk_sync_bind_after(struct pvr_vk_sync_store *, uint64_t wait_id, uint64_t signal_id,
                           const struct pvr_job_sync_refs *previous, struct pvr_job_stage *,
                           struct pvr_job_sync_refs *);
int pvr_vk_sync_store_empty(const struct pvr_vk_sync_store *);
/* The caller has isolated the device and retired all pending job bindings.
 * Release the shared job sync set only after every space has relinquished
 * its handles. A normal space drop instead requires an empty object store. */
int pvr_vk_sync_store_finish_stopped(struct pvr_vk_sync_store *);
#endif
