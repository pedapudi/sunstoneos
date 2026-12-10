/*
 * Copyright © 2026 Imagination Technologies Ltd.
 * Copyright 2018 Broadcom
 * SPDX-License-Identifier: MIT
 */

#include "pvr_sunstone.h"
#include "common/pvr_device_info.h"
#include "hwdef/rogue_hw_utils.h"
#include "util/u_atomic.h"
#include "vk_alloc.h"
#include "vk_log.h"

/* Runtime limits from Mesa src/imagination/drm-shim/pvr_noop.c:33-185,
 * shared with the Linux PowerVR DEV_QUERY interface. */
static inline uint32_t
rogue_num_phantoms(const struct pvr_device_info *dev_info)
{
   return DIV_ROUND_UP(PVR_GET_FEATURE_VALUE(dev_info, num_clusters, 1U),
                       4U);
}

static inline uint32_t
rogue_common_store_partition_space_size(const struct pvr_device_info *dev_info)
{
   const uint32_t max_partitions =
      PVR_GET_FEATURE_VALUE(dev_info, max_partitions, 0U);
   const uint32_t tile_size_x =
      PVR_GET_FEATURE_VALUE(dev_info, tile_size_x, 0U);
   const uint32_t tile_size_y =
      PVR_GET_FEATURE_VALUE(dev_info, tile_size_y, 0U);

   if (tile_size_x == 16U && tile_size_y == 16U) {
      uint32_t usc_min_output_registers_per_pix =
         PVR_GET_FEATURE_VALUE(dev_info, usc_min_output_registers_per_pix, 0U);

      return tile_size_x * tile_size_y * max_partitions *
             usc_min_output_registers_per_pix;
   }

   return max_partitions * 1024U;
}

static inline uint32_t
rogue_common_store_alloc_region_size(const struct pvr_device_info *dev_info)
{
   uint32_t alloc_region_size;

   const uint32_t common_store_size_in_dwords =
      PVR_GET_FEATURE_VALUE(dev_info,
                            common_store_size_in_dwords,
                            512U * 4U * 4U);

   alloc_region_size = common_store_size_in_dwords - (256U * 4U) -
                       rogue_common_store_partition_space_size(dev_info);

   if (PVR_HAS_QUIRK(dev_info, 44079)) {
      uint32_t common_store_split_point = (768U * 4U * 4U);

      return MIN2(common_store_split_point - (256U * 4U), alloc_region_size);
   }

   return alloc_region_size;
}

static inline uint32_t rogue_max_coeffs(const struct pvr_device_info *dev_info)
{
   uint32_t max_coeff_additional_portion = ROGUE_MAX_VERTEX_SHARED_REGISTERS;
   uint32_t pending_allocation_shared_regs = 2U * 1024U;
   uint32_t pending_allocation_coeff_regs = 0U;
   uint32_t num_phantoms = rogue_num_phantoms(dev_info);
   uint32_t tiles_in_flight =
      PVR_GET_FEATURE_VALUE(dev_info, isp_max_tiles_in_flight, 0U);
   uint32_t max_coeff_pixel_portion =
      DIV_ROUND_UP(tiles_in_flight, num_phantoms);
   max_coeff_pixel_portion *= ROGUE_MAX_PIXEL_SHARED_REGISTERS;

   /*
    * Compute tasks on cores with BRN48492 and without compute overlap may lock
    * up without two additional lines of coeffs.
    */
   if (PVR_HAS_QUIRK(dev_info, 48492) &&
       !PVR_HAS_FEATURE(dev_info, compute_overlap))
      pending_allocation_coeff_regs = 2U * 1024U;

   if (PVR_HAS_ENHANCEMENT(dev_info, 38748))
      pending_allocation_shared_regs = 0;

   if (PVR_HAS_ENHANCEMENT(dev_info, 38020))
      max_coeff_additional_portion += ROGUE_MAX_COMPUTE_SHARED_REGISTERS;

   return rogue_common_store_alloc_region_size(dev_info) +
          pending_allocation_coeff_regs -
          (max_coeff_pixel_portion + max_coeff_additional_portion +
           pending_allocation_shared_regs);
}

static inline uint32_t
rogue_cdm_max_local_mem_size_regs(const struct pvr_device_info *dev_info)
{
   uint32_t available_coeffs_in_dwords = rogue_max_coeffs(dev_info);

   if (PVR_HAS_QUIRK(dev_info, 48492) && PVR_HAS_FEATURE(dev_info, roguexe) &&
       !PVR_HAS_FEATURE(dev_info, compute_overlap)) {
      /* Driver must not use the 2 reserved lines. */
      available_coeffs_in_dwords -= ROGUE_CSRM_LINE_SIZE_IN_DWORDS * 2U;
   }

   /*
    * The maximum amount of local memory available to a kernel is the minimum
    * of the total number of coefficient registers available and the max common
    * store allocation size which can be made by the CDM.
    *
    * If any coeff lines are reserved for tessellation or pixel then we need to
    * subtract those too.
    */
   return MIN2(available_coeffs_in_dwords,
               ROGUE_MAX_PER_KERNEL_LOCAL_MEM_SIZE_REGS);
}

static VkResult
device_info_init(struct pvr_winsys *ws, struct pvr_device_info *info,
                 struct pvr_device_runtime_info *runtime)
{
   if (pvr_device_info_init(info, pvr_ss(ws)->bvnc))
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   unsigned min_pages = 50;
   if (PVR_HAS_FEATURE(info, roguexe))
      min_pages = PVR_HAS_QUIRK(info, 66011) ? 40 : 25;
   *runtime = (struct pvr_device_runtime_info) {
      .core_count = 1,
      .num_phantoms = rogue_num_phantoms(info),
      .min_free_list_size = min_pages << ROGUE_BIF_PM_PHYSICAL_PAGE_SHIFT,
      .max_free_list_size = 0x80000u << ROGUE_BIF_PM_PHYSICAL_PAGE_SHIFT,
      .reserved_shared_size = rogue_common_store_alloc_region_size(info),
      .total_reserved_partition_size = rogue_common_store_partition_space_size(info),
      .max_coeffs = rogue_max_coeffs(info),
      .cdm_max_local_mem_size_regs = rogue_cdm_max_local_mem_size_regs(info),
   };
   return VK_SUCCESS;
}

VkResult
pvr_ss_result(int status)
{
   switch (status) {
   case SS_GPU_VK_OK: return VK_SUCCESS;
   case SS_GPU_VK_PENDING:
   case SS_GPU_VK_TIMEOUT: return VK_TIMEOUT;
   case SS_GPU_VK_NO_MEMORY: return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   case SS_GPU_VK_REFUSED: return VK_ERROR_UNKNOWN;
   default: return VK_ERROR_DEVICE_LOST;
   }
}

VkResult
pvr_ss_call(struct pvr_ss_winsys *ss, const struct ss_gpu_vk_request *req,
            struct ss_gpu_vk_reply *reply)
{
   assert(!req->space || req->space == ss->space);
   /* Destruction hooks return void to Mesa. Preserve their failure for
    * subsequent submitters. The service can still retire objects and confirms
    * that each VM unmap has flushed before userspace reuses its pages. */
   bool release = req->op == SS_GPU_VK_TARGET_DROP || req->op == SS_GPU_VK_LIST_DROP ||
                  req->op == SS_GPU_VK_ENGINE_DROP ||
                  req->op == SS_GPU_VK_SYNC_DROP || req->op == SS_GPU_VK_UNMAP ||
                  req->op == SS_GPU_VK_PM_BO_DROP || req->op == SS_GPU_VK_SPACE_DROP;
   if (p_atomic_read(&ss->lost) && !release)
      return VK_ERROR_DEVICE_LOST;
   VkResult result = pvr_ss_result(ss_gpu_vk_call(req, reply));
   /* An RPC deadline can expire after publication of a MAP or a kick.
    * Only a predicate wait treats expiry as a recoverable Vulkan timeout. */
   if (result == VK_ERROR_DEVICE_LOST || result == VK_TIMEOUT ||
       (release && result != VK_SUCCESS)) {
      p_atomic_set(&ss->lost, true);
      return VK_ERROR_DEVICE_LOST;
   }
   return result;
}

void
pvr_winsys_destroy(struct pvr_winsys *ws)
{
   struct pvr_ss_winsys *ss = pvr_ss(ws);
   if (ss->space) {
      struct ss_gpu_vk_request req = {.op = SS_GPU_VK_SPACE_DROP, .space = ss->space};
      struct ss_gpu_vk_reply reply;
      pvr_ss_memory_finish(ss);
      if (pvr_ss_call(ss, &req, &reply) != VK_SUCCESS) {
         /* The service can still reference the mappings after a failed flush. */
         mesa_loge("GPU space teardown failed; retaining mapped buffers");
         return;
      }
      pvr_ss_memory_after_space_drop(ss);
   }
   pthread_mutex_destroy(&ss->lock);
   vk_free(ws->alloc, ss);
}

VkResult
pvr_winsys_create(const char *render_path, const char *display_path,
                  bool keep_display_master, const VkAllocationCallbacks *alloc,
                  struct pvr_winsys **out)
{
   /* The physical-device call is discovery only (pvr_physical_device.c:1216).
    * Each logical device opens its own MMU space (pvr_arch_device.c:786). */
   struct ss_gpu_vk_request req = {.op = SS_GPU_VK_QUERY};
   struct ss_gpu_vk_reply reply;
   int status = ss_gpu_vk_call(&req, &reply);
   if (status == SS_GPU_VK_REFUSED)
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   if (status != SS_GPU_VK_OK)
      return pvr_ss_result(status);

   struct pvr_ss_winsys *ss = vk_zalloc(alloc, sizeof(*ss), 8,
                                        VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!ss)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   if (pthread_mutex_init(&ss->lock, NULL)) {
      vk_free(alloc, ss);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   ss->bvnc = reply.id;
   ss->heap_bytes = reply.value;
   ss->base.alloc = alloc;
   ss->base.ops = &ss->ops;
   ss->base.render_fd = ss->base.display_fd = -1;
   ss->base.page_size = ROGUE_BIF_PM_PHYSICAL_PAGE_SIZE;
   ss->base.log2_page_size = ROGUE_BIF_PM_PHYSICAL_PAGE_SHIFT;
   ss->ops.destroy = pvr_winsys_destroy;
   ss->ops.device_info_init = device_info_init;
   pvr_ss_bo_ops(&ss->ops);
   pvr_ss_job_ops(&ss->ops);
   pvr_ss_sync_init(ss);

   if (!keep_display_master) {
      req.op = SS_GPU_VK_SPACE_CREATE;
      VkResult result = pvr_ss_call(ss, &req, &reply);
      if (result == VK_SUCCESS) {
         ss->space = reply.id;
         result = pvr_ss_memory_init(ss);
      }
      if (result != VK_SUCCESS) {
         pvr_winsys_destroy(&ss->base);
         return result;
      }
   }

   *out = &ss->base;
   return VK_SUCCESS;
}
