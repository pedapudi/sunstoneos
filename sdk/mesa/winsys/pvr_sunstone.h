/* SPDX-License-Identifier: MIT */
#ifndef PVR_SUNSTONE_H
#define PVR_SUNSTONE_H

#include <pthread.h>
#include "../pvr_winsys.h"
#include "sunstone_gpu_vulkan.h"

struct pvr_ss_memory;
struct pvr_ss_winsys {
   struct pvr_winsys base;
   struct pvr_winsys_ops ops;
   uint64_t space;
   uint64_t bvnc, heap_bytes;
   bool lost;
   pthread_mutex_t lock;
   struct pvr_ss_memory *memory;
};

static inline struct pvr_ss_winsys *pvr_ss(struct pvr_winsys *ws)
{
   return (struct pvr_ss_winsys *)ws;
}

VkResult pvr_ss_result(int status);
VkResult pvr_ss_call(struct pvr_ss_winsys *ss,
                     const struct ss_gpu_vk_request *req,
                     struct ss_gpu_vk_reply *reply);
uint64_t pvr_ss_sync_id(struct vk_sync *sync);
void pvr_ss_sync_init(struct pvr_ss_winsys *ss);
void pvr_ss_job_ops(struct pvr_winsys_ops *ops);
void pvr_ss_bo_ops(struct pvr_winsys_ops *ops);
VkResult pvr_ss_memory_init(struct pvr_ss_winsys *ss);
void pvr_ss_memory_finish(struct pvr_ss_winsys *ss);
void pvr_ss_memory_after_space_drop(struct pvr_ss_winsys *ss);
#endif
