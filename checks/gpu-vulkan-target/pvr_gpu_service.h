/* The transport peer for the target/list lifecycle host fixture. */
#ifndef HOST_VULKAN_TARGET_SERVICE_H
#define HOST_VULKAN_TARGET_SERVICE_H
#include "pvr_ccb.h"
struct pvr_gpu_service { struct pvr_ccb queue; };
int pvr_gpu_service_now(struct pvr_gpu_service *, uint64_t *);
int pvr_gpu_service_mmu_flush(struct pvr_gpu_service *, int begin, uint64_t);
#endif
