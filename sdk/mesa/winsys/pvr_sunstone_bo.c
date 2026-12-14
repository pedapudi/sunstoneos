/* SPDX-License-Identifier: MIT */
#include "pvr_sunstone_bo.h"
#include "winsys/pvr_winsys_helper.h"
#include "sunstone_app.h"
#include "sunstone_gpu_vulkan.h"
#include "util/log.h"
#include "util/u_atomic.h"
#include "vk_alloc.h"

#include <string.h>

#define SS_GPU_PAGE UINT64_C(4096)
#define SS_LEDGER_BLOCK (UINT64_C(2) << 20)

/* Mesa src/imagination/drm-shim/pvr_noop.c:243-340 describes the Rogue
 * heaps and static-program offsets used by the upstream command builders.
 * A carveout occupies its entire mapped GPU page. */
static const struct {
   uint64_t base, size;
   bool carveout;
   struct pvr_winsys_static_data_offsets offsets;
} heap_layout[HEAP_COUNT] = {
   [GENERAL]       = { 0x8000000000, 0x2000000000, true, { .yuv_csc = 128 } },
   [PDS]           = { 0xda00000000, 0x100000000, true, { .eot = 128 } },
   [USC]           = { 0xe000000000, 0x100000000, true, { .vdm_sync = 0 } },
   [RGNHDR]        = { 0xdbf0000000, 0x10000000, false, { 0 } },
   [VIS_TEST]      = { 0xf200000000, 0x00200000, false, { 0 } },
   [TRANSFER_FRAG] = { 0xe400000000, 0x400000000, false, { 0 } },
};

static bool
round_size(uint64_t bytes, uint64_t alignment, uint64_t *out)
{
   if (!bytes || !alignment || (alignment & (alignment - 1)) ||
       bytes > UINT64_MAX - (alignment - 1))
      return false;
   *out = (bytes + alignment - 1) & ~(alignment - 1);
   return true;
}

static void
release_block(struct pvr_ss_winsys *ss, struct ss_block *block, bool space_dropped)
{
   int status = ss_memory_release(block->base);
   if (status != SS_MEMORY_OK && !space_dropped) {
      /* A still-pinned block is unavailable to subsequent allocations. */
      block->release_failed = true;
      return;
   }
   /* Application shutdown may already have closed the memory service. The OS
    * still owns the application's ledger record and reclaims it on exit. */
   if (status != SS_MEMORY_OK)
      mesa_loge("SunstoneOS memory release failed after GPU space drop (%d)", status);
   list_del(&block->link);
   util_vma_heap_finish(&block->free_space);
   vk_free(ss->base.alloc, block);
}

static VkResult
allocate_storage(struct pvr_ss_winsys *ss, struct ss_bo *bo, uint64_t alignment)
{
   struct pvr_ss_memory *memory = ss->memory;
   uint64_t size = bo->base.size;

   list_for_each_entry(struct ss_block, block, &memory->blocks, link) {
      if (block->release_failed)
         continue;
      bo->addr = util_vma_heap_alloc(&block->free_space, size, alignment);
      if (bo->addr) {
         bo->block = block;
         /* A new GEM-like allocation cannot expose a former BO's contents. */
         if (bo->addr < block->used_end)
            memset((void *)(uintptr_t)bo->addr, 0, MIN2(size, block->used_end - bo->addr));
         block->used_end = MAX2(block->used_end, bo->addr + size);
         return VK_SUCCESS;
      }
   }

   /* Each ledger allocation is aligned to 2 MiB. Leave enough padding to
    * place a larger-aligned BO regardless of which block the ledger returns. */
   uint64_t padding = alignment > SS_LEDGER_BLOCK ? alignment - SS_LEDGER_BLOCK : 0;
   uint64_t capacity;
   if (size > UINT64_MAX - padding ||
       !round_size(size + padding, SS_LEDGER_BLOCK, &capacity))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct ss_block *block = vk_zalloc(ss->base.alloc, sizeof(*block), 8,
                                      VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!block)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const unsigned access = SS_MEMORY_READ | SS_MEMORY_WRITE | SS_MEMORY_UNCACHED |
                           SS_MEMORY_GPU_READ | SS_MEMORY_GPU_WRITE;
   if (ss_memory_acquire(capacity, access, &block->base) != SS_MEMORY_OK) {
      vk_free(ss->base.alloc, block);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   block->size = capacity;
   util_vma_heap_init(&block->free_space, (uintptr_t)block->base, capacity);
   block->free_space.alloc_high = false;
   list_add(&block->link, &memory->blocks);
   bo->addr = util_vma_heap_alloc(&block->free_space, size, alignment);
   if (!bo->addr) {
      release_block(ss, block, false);
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   }
   bo->block = block;
   block->used_end = bo->addr + size;
   return VK_SUCCESS;
}

static VkResult
buffer_create(struct pvr_winsys *ws, uint64_t size, uint64_t alignment,
              enum pvr_winsys_bo_type type, uint32_t flags, struct pvr_winsys_bo **out)
{
   if (type != PVR_WINSYS_BO_TYPE_GPU)
      return VK_ERROR_FEATURE_NOT_PRESENT;
   /* Linux drm/imagination/pvr_gem.c:69-82 excludes this combination. */
   if ((flags & PVR_WINSYS_BO_FLAG_PM_FW_PROTECT) &&
       (flags & PVR_WINSYS_BO_FLAG_CPU_ACCESS))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   alignment = MAX2(alignment, SS_GPU_PAGE);
   if (!round_size(size, alignment, &size))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   struct ss_bo *bo = vk_zalloc(ws->alloc, sizeof(*bo), 8,
                                VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!bo)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   *bo = (struct ss_bo){ .base = { .ws = ws, .size = size }, .flags = flags, .refs = 1 };
   struct pvr_ss_winsys *ss = pvr_ss(ws);
   VkResult result;
   if (flags & PVR_WINSYS_BO_FLAG_PM_FW_PROTECT) {
      struct ss_gpu_vk_request req = {
         .op = SS_GPU_VK_PM_BO_CREATE, .space = ss->space, .map.bytes = size,
      };
      struct ss_gpu_vk_reply reply = { 0 };
      result = pvr_ss_call(ss, &req, &reply);
      if (result == VK_SUCCESS) {
         if (!reply.id)
            result = VK_ERROR_DEVICE_LOST;
         bo->pm_id = reply.id;
      }
   } else {
      pthread_mutex_lock(&ss->memory->lock);
      result = allocate_storage(ss, bo, alignment);
      pthread_mutex_unlock(&ss->memory->lock);
   }
   if (result != VK_SUCCESS) {
      vk_free(ws->alloc, bo);
      return result;
   }
   *out = &bo->base;
   return VK_SUCCESS;
}

static void
release_bo(struct pvr_winsys_bo *base, bool space_dropped)
{
   struct ss_bo *bo = (struct ss_bo *)base;
   if (p_atomic_dec_return(&bo->refs))
      return;
   struct pvr_ss_winsys *ss = pvr_ss(base->ws);
   if (bo->pm_id) {
      if (!space_dropped) {
         struct ss_gpu_vk_request req = {
            .op = SS_GPU_VK_PM_BO_DROP, .space = ss->space, .id = bo->pm_id,
         };
         struct ss_gpu_vk_reply reply;
         /* The service retains uncertain drops until a confirmed GPU stop. */
         pvr_ss_call(ss, &req, &reply);
      }
   } else {
      struct ss_block *block = bo->block;
      pthread_mutex_lock(&ss->memory->lock);
      util_vma_heap_free(&block->free_space, bo->addr, base->size);
      if (block->free_space.free_size == block->size)
         release_block(ss, block, space_dropped);
      pthread_mutex_unlock(&ss->memory->lock);
   }
   vk_free(base->ws->alloc, bo);
}

static void
buffer_destroy(struct pvr_winsys_bo *base)
{
   release_bo(base, false);
}

static VkResult
buffer_map(struct pvr_winsys_bo *base, void *addr)
{
   struct ss_bo *bo = (struct ss_bo *)base;
   if (bo->pm_id || !(bo->flags & PVR_WINSYS_BO_FLAG_CPU_ACCESS) || base->map ||
       (addr && (uintptr_t)addr != bo->addr))
      return VK_ERROR_MEMORY_MAP_FAILED;
   p_atomic_inc(&bo->refs);
   base->map = (void *)(uintptr_t)bo->addr;
   return VK_SUCCESS;
}

static VkResult
buffer_unmap(struct pvr_winsys_bo *bo, bool reserve)
{
   if (!bo->map || reserve)
      return VK_ERROR_MEMORY_MAP_FAILED;
   bo->map = NULL;
   buffer_destroy(bo);
   return VK_SUCCESS;
}

static VkResult
buffer_import(struct pvr_winsys *ws, int fd, struct pvr_winsys_bo **out)
{
   return VK_ERROR_INVALID_EXTERNAL_HANDLE;
}

static VkResult
buffer_export(struct pvr_winsys_bo *bo, int *out)
{
   return VK_ERROR_INVALID_EXTERNAL_HANDLE;
}

static VkResult
heap_alloc(struct pvr_winsys_heap *heap, uint64_t size, uint64_t alignment,
           struct pvr_winsys_vma **out)
{
   alignment = MAX2(alignment, heap->page_size);
   if (!round_size(size, alignment, &size))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct ss_vma *vma = vk_zalloc(heap->ws->alloc, sizeof(*vma), 8,
                                  VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!vma)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   VkResult result;
   if (alignment == heap->page_size) {
      result = pvr_winsys_helper_heap_alloc(heap, size, alignment, &vma->base);
   } else {
      /* The pinned helper page-aligns the VA even for superpage requests
       * (pvr_winsys_helper.c:115-122). Preserve the requested GPU alignment. */
      pthread_mutex_lock(&heap->lock);
      uint64_t va = util_vma_heap_alloc(&heap->vma_heap, size, alignment);
      pthread_mutex_unlock(&heap->lock);
      result = va ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY;
      if (va) {
         vma->base.heap = heap;
         vma->base.dev_addr = PVR_DEV_ADDR(va);
         vma->base.size = size;
         p_atomic_inc(&heap->ref_count);
      }
   }
   if (result != VK_SUCCESS) {
      vk_free(heap->ws->alloc, vma);
      return result;
   }
   *out = &vma->base;
   return VK_SUCCESS;
}

static VkResult
heap_carveout(struct pvr_winsys_heap *heap, pvr_dev_addr_t addr, uint64_t size,
              uint64_t alignment, struct pvr_winsys_vma **out)
{
   if (addr.addr != heap->static_data_carveout_addr.addr ||
       !round_size(size, MAX2(alignment, heap->page_size), &size) ||
       size > heap->static_data_carveout_size)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct ss_vma *vma = vk_zalloc(heap->ws->alloc, sizeof(*vma), 8,
                                  VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!vma)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   vma->base = (struct pvr_winsys_vma){ .heap = heap, .dev_addr = addr, .size = size };
   p_atomic_inc(&heap->ref_count);
   *out = &vma->base;
   return VK_SUCCESS;
}

static void
heap_free(struct pvr_winsys_vma *vma)
{
   struct pvr_winsys_heap *heap = vma->heap;
   if (vma->bo) {
      /* If invalidation failed the GPU might still use the VA and the BO.
       * Once SPACE_DROP succeeds neither can be in use by the device. */
      struct pvr_ss_memory *memory = pvr_ss(heap->ws)->memory;
      pthread_mutex_lock(&memory->lock);
      list_add(&((struct ss_vma *)vma)->retained, &memory->retained);
      pthread_mutex_unlock(&memory->lock);
      return;
   }
   if (heap->static_data_carveout_size &&
       vma->dev_addr.addr == heap->static_data_carveout_addr.addr)
      p_atomic_dec(&heap->ref_count);
   else
      pvr_winsys_helper_heap_free(vma);
   vk_free(heap->ws->alloc, vma);
}

static VkResult
vma_map(struct pvr_winsys_vma *vma, struct pvr_winsys_bo *base,
        uint64_t offset, uint64_t size, pvr_dev_addr_t *out)
{
   struct ss_bo *bo = (struct ss_bo *)base;
   struct pvr_ss_winsys *ss = pvr_ss(base->ws);
   uint64_t page_offset = offset & (SS_GPU_PAGE - 1);
   uint64_t bytes;
   if (vma->heap->ws != base->ws || vma->bo || !size || offset > base->size ||
       size > base->size - offset || !round_size(size + page_offset, SS_GPU_PAGE, &bytes) ||
       bytes > vma->size)
      return VK_ERROR_MEMORY_MAP_FAILED;
   /* Like pvr_drm_buffer_create, enable the device cache unless Mesa asks
    * for uncached access. The firmware-managed PM backing keeps its policy. */
   uint32_t flags = 0;
   if (bo->flags & PVR_WINSYS_BO_FLAG_GPU_UNCACHED)
      flags |= SS_GPU_VK_BYPASS_CACHE;
   if (bo->flags & PVR_WINSYS_BO_FLAG_PM_FW_PROTECT)
      flags |= SS_GPU_VK_BYPASS_CACHE | SS_GPU_VK_PM_PROTECT;
   struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_MAP, .space = ss->space,
      .map = {
         .block = bo->pm_id,
         .offset = offset - page_offset,
         .bytes = bytes, .va = vma->dev_addr.addr,
         .flags = flags,
      },
   };
   if (!bo->pm_id) {
      req.map.block = (uintptr_t)bo->block->base;
      req.map.offset += bo->addr - req.map.block;
   }
   struct ss_gpu_vk_reply reply;
   VkResult result = pvr_ss_call(ss, &req, &reply);
   if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST) {
      p_atomic_inc(&bo->refs);
      vma->bo = base;
      vma->bo_offset = offset;
      vma->mapped_size = bytes;
   }
   if (result == VK_SUCCESS && out)
      *out = PVR_DEV_ADDR_OFFSET(vma->dev_addr, page_offset);
   return result;
}

static void
vma_unmap(struct pvr_winsys_vma *vma)
{
   if (!vma->bo)
      return;
   struct pvr_ss_winsys *ss = pvr_ss(vma->heap->ws);
   struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_UNMAP, .space = ss->space,
      .map = { .va = vma->dev_addr.addr, .bytes = vma->mapped_size },
   };
   struct ss_gpu_vk_reply reply;
   if (pvr_ss_call(ss, &req, &reply) != VK_SUCCESS)
      return;
   struct pvr_winsys_bo *bo = vma->bo;
   vma->bo = NULL;
   vma->mapped_size = 0;
   buffer_destroy(bo);
}

static void
get_heaps(struct pvr_winsys *ws, struct pvr_winsys_heaps *out)
{
   struct pvr_winsys_heap *heaps = pvr_ss(ws)->memory->heaps;
   *out = (struct pvr_winsys_heaps) {
      .general_heap = &heaps[GENERAL], .pds_heap = &heaps[PDS],
      .usc_heap = &heaps[USC], .rgn_hdr_heap = &heaps[RGNHDR],
      .vis_test_heap = &heaps[VIS_TEST], .transfer_frag_heap = &heaps[TRANSFER_FRAG],
   };
}

void
pvr_ss_bo_ops(struct pvr_winsys_ops *ops)
{
   ops->get_heaps_info = get_heaps;
   ops->buffer_create = buffer_create;
   ops->buffer_destroy = buffer_destroy;
   ops->buffer_map = buffer_map;
   ops->buffer_unmap = buffer_unmap;
   ops->buffer_create_from_fd = buffer_import;
   ops->buffer_get_fd = buffer_export;
   ops->heap_alloc = heap_alloc;
   ops->heap_free = heap_free;
   ops->vma_map = vma_map;
   ops->vma_unmap = vma_unmap;
}

VkResult
pvr_ss_memory_init(struct pvr_ss_winsys *ss)
{
   struct pvr_ss_memory *m = vk_zalloc(ss->base.alloc, sizeof(*m), 8,
                                       VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!m)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   if (pthread_mutex_init(&m->lock, NULL)) {
      vk_free(ss->base.alloc, m);
      return VK_ERROR_INITIALIZATION_FAILED;
   }
   list_inithead(&m->blocks);
   list_inithead(&m->retained);
   ss->memory = m;
   ss->base.page_size = SS_GPU_PAGE;
   ss->base.log2_page_size = 12;

   for (unsigned i = 0; i < HEAP_COUNT; i++) {
      struct pvr_winsys_heap *heap = &m->heaps[i];
      uint64_t carveout = heap_layout[i].carveout ? SS_GPU_PAGE : 0;
      heap->ws = &ss->base;
      heap->base_addr = PVR_DEV_ADDR(heap_layout[i].base);
      heap->static_data_carveout_addr = heap->base_addr;
      heap->static_data_carveout_size = carveout;
      heap->static_data_offsets = heap_layout[i].offsets;
      heap->size = heap_layout[i].size;
      heap->page_size = SS_GPU_PAGE;
      heap->log2_page_size = 12;
      if (pthread_mutex_init(&heap->lock, NULL))
         return VK_ERROR_INITIALIZATION_FAILED;
      util_vma_heap_init(&heap->vma_heap, heap->base_addr.addr + carveout,
                         heap->size - carveout);
      heap->vma_heap.alloc_high = false;
      m->initialized++;
   }

   VkResult result =
      pvr_winsys_helper_allocate_static_memory(&ss->base, heap_carveout, &m->heaps[GENERAL],
                                               &m->heaps[PDS], &m->heaps[USC],
                                               &m->general, &m->pds, &m->usc);
   if (result != VK_SUCCESS)
      return result;
   return pvr_winsys_helper_fill_static_memory(&ss->base, m->general, m->pds, m->usc);
}

void
pvr_ss_memory_finish(struct pvr_ss_winsys *ss)
{
   struct pvr_ss_memory *m = ss->memory;
   if (m && m->general) {
      pvr_winsys_helper_free_static_memory(m->general, m->pds, m->usc);
      m->general = m->pds = m->usc = NULL;
   }
}

void
pvr_ss_memory_after_space_drop(struct pvr_ss_winsys *ss)
{
   struct pvr_ss_memory *m = ss->memory;
   if (!m)
      return;
   list_for_each_entry_safe(struct ss_vma, vma, &m->retained, retained) {
      list_del(&vma->retained);
      release_bo(vma->base.bo, true);
      vma->base.bo = NULL;
      heap_free(&vma->base);
   }
   list_for_each_entry_safe(struct ss_block, block, &m->blocks, link) {
      assert(block->free_space.free_size == block->size);
      release_block(ss, block, true);
   }
   while (m->initialized)
      pvr_winsys_helper_winsys_heap_finish(&m->heaps[--m->initialized]);
   pthread_mutex_destroy(&m->lock);
   vk_free(ss->base.alloc, m);
   ss->memory = NULL;
}
