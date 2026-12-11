/*
 * Copyright © 2022 Imagination Technologies Ltd.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <stddef.h>
#include <string.h>

#include "pvr_sunstone.h"
#include "common/pvr_device_info.h"
#include "sunstone_gpu_vulkan.h"
#include "util/list.h"
#include "util/stack_array.h"
#include "util/u_atomic.h"
#include "vk_alloc.h"

struct ss_free_list {
   struct pvr_winsys_free_list base;
   uint64_t id, parent_id;
};

/* Wire layout of drm_pvr_ioctl_create_hwrt_dataset_args from Mesa's
 * include/drm-uapi/pvr_drm.h:905-1008. The service takes list IDs separately.
 */
struct ss_hwrt_args {
   uint64_t tpc_va;
   uint32_t tpc_size, tpc_stride;
   uint64_t vheap_table_va, rtc_va;
   struct {
      uint64_t pm_mlist_va, macrotile_array_va, region_header_va;
   } rt_data[2];
   uint32_t unused_list_handles[2];
   uint32_t width, height, samples, layers;
   uint32_t merge_lower_x, merge_lower_y, merge_scale_x, merge_scale_y;
   uint32_t merge_upper_x, merge_upper_y;
   uint32_t region_header_size, unused_dataset_handle;
};
_Static_assert(sizeof(struct ss_hwrt_args) ==
                  sizeof(((struct ss_gpu_vk_target *)0)->hwrt),
               "HWRT wire size");
_Static_assert(offsetof(struct ss_hwrt_args, rt_data) == 32,
               "HWRT geometry layout");
_Static_assert(offsetof(struct ss_hwrt_args, width) == 88,
               "HWRT render layout");
_Static_assert(offsetof(struct ss_hwrt_args, region_header_size) == 128,
               "HWRT region layout");

struct ss_dataset {
   struct pvr_winsys_rt_dataset base;
   struct ss_hwrt_args hwrt;
   uint64_t lists[2];
   struct list_head targets;
};

struct ss_render_ctx {
   struct pvr_winsys_render_ctx base;
   struct pvr_winsys_render_ctx_create_info info;
   struct list_head targets;
};

/* The service allocates firmware state for a (context, dataset) pair.
 * Index it from both owners so either can be destroyed first.
 */
struct ss_target {
   struct list_head ctx_link, dataset_link;
   struct ss_dataset *dataset;
   uint64_t id;
};

static void *alloc_obj(struct pvr_winsys *ws, size_t bytes)
{
   return vk_zalloc(ws->alloc, bytes, 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
}

static void drop(struct pvr_winsys *ws, enum ss_gpu_vk_op op, uint64_t id)
{
   struct pvr_ss_winsys *ss = pvr_ss(ws);
   const struct ss_gpu_vk_request req = { .op = op,
                                          .space = ss->space,
                                          .id = id };
   struct ss_gpu_vk_reply reply;
   pvr_ss_call(ss, &req, &reply);
}

static VkResult list_create(struct pvr_winsys *ws,
                            struct pvr_winsys_vma *vma,
                            uint32_t initial,
                            uint32_t maximum,
                            uint32_t grow,
                            uint32_t threshold,
                            struct pvr_winsys_free_list *parent,
                            struct pvr_winsys_free_list **out)
{
   struct ss_free_list *list = alloc_obj(ws, sizeof(*list));
   if (!list)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   struct pvr_ss_winsys *ss = pvr_ss(ws);
   const struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_LIST_CREATE,
      .space = ss->space,
      .list = { .va = vma->dev_addr.addr,
                .initial = initial,
                .maximum = maximum,
                .grow = grow,
                .threshold = threshold },
   };
   struct ss_gpu_vk_reply reply;
   VkResult result = pvr_ss_call(ss, &req, &reply);
   if (result != VK_SUCCESS) {
      vk_free(ws->alloc, list);
      return result;
   }

   list->base.ws = ws;
   list->id = reply.id;
   list->parent_id = parent ? ((struct ss_free_list *)parent)->id : 0;
   *out = &list->base;
   return VK_SUCCESS;
}

static void free_list_destroy(struct pvr_winsys_free_list *base)
{
   struct ss_free_list *list = (struct ss_free_list *)base;
   drop(base->ws, SS_GPU_VK_LIST_DROP, list->id);
   vk_free(base->ws->alloc, list);
}

static VkResult
dataset_create(struct pvr_winsys *ws,
               const struct pvr_winsys_rt_dataset_create_info *info,
               const struct pvr_device_info *dev_info,
               struct pvr_winsys_rt_dataset **out)
{
   if (info->rgn_header_size > UINT32_MAX)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct ss_dataset *ds = alloc_obj(ws, sizeof(*ds));
   if (!ds)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   struct ss_free_list *local = (struct ss_free_list *)info->local_free_list;
   ds->base.ws = ws;
   ds->lists[0] = local->id;
   ds->lists[1] = local->parent_id;
   ds->hwrt = (struct ss_hwrt_args){
      .tpc_va = info->tpc_dev_addr.addr,
      .tpc_size = info->tpc_size,
      .tpc_stride = info->tpc_stride,
      .vheap_table_va = info->vheap_table_dev_addr.addr,
      .rtc_va = info->rtc_dev_addr.addr,
      .width = info->width,
      .height = info->height,
      .samples = info->samples,
      .layers = info->layers,
      .merge_lower_x = info->isp_merge_lower_x,
      .merge_lower_y = info->isp_merge_lower_y,
      .merge_scale_x = info->isp_merge_scale_x,
      .merge_scale_y = info->isp_merge_scale_y,
      .merge_upper_x = info->isp_merge_upper_x,
      .merge_upper_y = info->isp_merge_upper_y,
      .region_header_size = info->rgn_header_size,
   };
   STATIC_ASSERT(ARRAY_SIZE(ds->hwrt.rt_data) == ARRAY_SIZE(info->rt_datas));
   for (unsigned i = 0; i < ARRAY_SIZE(info->rt_datas); i++) {
      ds->hwrt.rt_data[i].pm_mlist_va =
         info->rt_datas[i].pm_mlist_dev_addr.addr;
      ds->hwrt.rt_data[i].macrotile_array_va =
         info->rt_datas[i].macrotile_array_dev_addr.addr;
      ds->hwrt.rt_data[i].region_header_va =
         info->rt_datas[i].rgn_header_dev_addr.addr;
   }
   list_inithead(&ds->targets);
   *out = &ds->base;
   return VK_SUCCESS;
}

static void destroy_target(struct pvr_winsys *ws, struct ss_target *target)
{
   drop(ws, SS_GPU_VK_TARGET_DROP, target->id);
   list_del(&target->ctx_link);
   list_del(&target->dataset_link);
   vk_free(ws->alloc, target);
}

static void dataset_destroy(struct pvr_winsys_rt_dataset *base)
{
   struct ss_dataset *ds = (struct ss_dataset *)base;
   struct pvr_ss_winsys *ss = pvr_ss(base->ws);
   pthread_mutex_lock(&ss->lock);
   list_for_each_entry_safe (struct ss_target,
                             target,
                             &ds->targets,
                             dataset_link)
      destroy_target(base->ws, target);
   pthread_mutex_unlock(&ss->lock);
   vk_free(base->ws->alloc, ds);
}

static VkResult
render_ctx_create(struct pvr_winsys *ws,
                  struct pvr_winsys_render_ctx_create_info *info,
                  const struct pvr_device_info *dev_info,
                  struct pvr_winsys_render_ctx **out)
{
   struct ss_render_ctx *ctx = alloc_obj(ws, sizeof(*ctx));
   if (!ctx)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   ctx->base.ws = ws;
   ctx->info = *info;
   list_inithead(&ctx->targets);
   *out = &ctx->base;
   return VK_SUCCESS;
}

static void render_ctx_destroy(struct pvr_winsys_render_ctx *base)
{
   struct ss_render_ctx *ctx = (struct ss_render_ctx *)base;
   struct pvr_ss_winsys *ss = pvr_ss(base->ws);
   pthread_mutex_lock(&ss->lock);
   list_for_each_entry_safe (struct ss_target, target, &ctx->targets, ctx_link)
      destroy_target(base->ws, target);
   pthread_mutex_unlock(&ss->lock);
   vk_free(base->ws->alloc, ctx);
}

static VkResult
target_id_locked(struct ss_render_ctx *ctx, struct ss_dataset *ds, uint64_t *id)
{
   list_for_each_entry (struct ss_target, target, &ctx->targets, ctx_link) {
      if (target->dataset == ds) {
         *id = target->id;
         return VK_SUCCESS;
      }
   }

   struct ss_target *target = alloc_obj(ctx->base.ws, sizeof(*target));
   if (!target)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   struct pvr_ss_winsys *ss = pvr_ss(ctx->base.ws);
   struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_TARGET_CREATE,
      .space = ss->space,
      .target = { .lists = { ds->lists[0], ds->lists[1] },
                  .callstack = ctx->info.vdm_callstack_addr.addr,
                  .priority = ctx->info.priority },
   };
   memcpy(req.target.hwrt, &ds->hwrt, sizeof(ds->hwrt));

   /* pvr_drm_job_render.c:145-185 emits the same 23 registers after its
    * stream header. Each state has five store and five resume registers.
    */
   const struct pvr_rogue_winsys_render_ctx_static_state *state =
      &ctx->info.static_state.rogue;
   req.target.switch_regs[0] = state->vdm_ctx_state_base_addr;
   req.target.switch_regs[2] = state->geom_ctx_state_base_addr;
   STATIC_ASSERT(ARRAY_SIZE(req.target.switch_regs) ==
                 3 + ARRAY_SIZE(state->geom_state) * 10);
   for (unsigned i = 0; i < ARRAY_SIZE(state->geom_state); i++) {
      uint64_t *regs = &req.target.switch_regs[3 + i * 10];
      regs[0] = state->geom_state[i].vdm_ctx_store_task0;
      regs[1] = state->geom_state[i].vdm_ctx_store_task1;
      regs[2] = state->geom_state[i].vdm_ctx_store_task2;
      regs[5] = state->geom_state[i].vdm_ctx_resume_task0;
      regs[6] = state->geom_state[i].vdm_ctx_resume_task1;
      regs[7] = state->geom_state[i].vdm_ctx_resume_task2;
   }

   struct ss_gpu_vk_reply reply;
   VkResult result = pvr_ss_call(ss, &req, &reply);
   if (result != VK_SUCCESS) {
      vk_free(ctx->base.ws->alloc, target);
      return result;
   }
   target->dataset = ds;
   target->id = reply.id;
   list_addtail(&target->ctx_link, &ctx->targets);
   list_addtail(&target->dataset_link, &ds->targets);
   *id = target->id;
   return VK_SUCCESS;
}

/* pvr_drm_job_render.c:418-465, include/drm-uapi/pvr_drm.h:1133-1150. */
static struct ss_gpu_vk_stream
fragment_stream(const struct pvr_winsys_fragment_state *frag, bool partial)
{
   return (struct ss_gpu_vk_stream){
      .data = frag->fw_stream,
      .bytes = frag->fw_stream_len,
      .flags = frag->flags.use_single_core |
               (frag->flags.has_depth_buffer << 1) |
               (frag->flags.has_stencil_buffer << 2) |
               (frag->flags.prevent_cdm_overlap << 3) |
               (frag->flags.has_spm_scratch_buffer << 4) |
               (frag->flags.get_vis_results << 5) | (partial << 6) |
               (frag->flags.disable_pixel_merging << 7),
   };
}

static VkResult render_submit(const struct pvr_winsys_render_ctx *base,
                              const struct pvr_winsys_render_submit_info *info,
                              const struct pvr_device_info *dev_info,
                              struct vk_sync *signal_geom,
                              struct vk_sync *signal_frag)
{
   struct pvr_ss_winsys *ss = pvr_ss(base->ws);
   const struct pvr_winsys_geometry_state *geom = &info->geometry;
   struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_RENDER, .space = ss->space,
      .render = {
         .data_index = info->rt_data_idx,
         .geom = { .data = geom->fw_stream, .bytes = geom->fw_stream_len,
                   .flags = geom->flags.is_first_geometry | (geom->flags.is_last_geometry << 1) |
                            (geom->flags.use_single_core << 2) },
         .partial = fragment_stream(&info->fragment_pr, true),
         .geom_wait = pvr_ss_sync_id(geom->wait), .geom_signal = pvr_ss_sync_id(signal_geom),
      },
   };
   if (info->has_fragment_job) {
      req.render.fragment = fragment_stream(&info->fragment, false);
      req.render.frag_wait = pvr_ss_sync_id(info->fragment.wait);
      req.render.frag_signal = pvr_ss_sync_id(signal_frag);
   }
   pthread_mutex_lock(&ss->lock);
   VkResult result = target_id_locked((struct ss_render_ctx *)base,
                                      (struct ss_dataset *)info->rt_dataset,
                                      &req.id);
   pthread_mutex_unlock(&ss->lock);
   if (result != VK_SUCCESS)
      return result;
   struct ss_gpu_vk_reply reply;
   return pvr_ss_call(ss, &req, &reply);
}

struct ss_compute_ctx {
   struct pvr_winsys_compute_ctx base;
   uint64_t id;
};

struct ss_transfer_ctx {
   struct pvr_winsys_transfer_ctx base;
   uint64_t id;
};

static VkResult
engine_create(struct pvr_winsys *ws,
              const struct ss_gpu_vk_engine_create *engine,
              uint64_t *id)
{
   struct pvr_ss_winsys *ss = pvr_ss(ws);
   const struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_ENGINE_CREATE,
      .space = ss->space,
      .engine = *engine,
   };
   struct ss_gpu_vk_reply reply;
   VkResult result = pvr_ss_call(ss, &req, &reply);
   if (result == VK_SUCCESS)
      *id = reply.id;
   return result;
}

static VkResult
engine_submit(struct pvr_winsys *ws, uint64_t id,
              const struct ss_gpu_vk_dispatch *dispatch)
{
   struct pvr_ss_winsys *ss = pvr_ss(ws);
   const struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_ENGINE_SUBMIT,
      .space = ss->space,
      .id = id,
      .dispatch = *dispatch,
   };
   struct ss_gpu_vk_reply reply;
   return pvr_ss_call(ss, &req, &reply);
}

/* Mesa pvr_drm_job_compute.c:53-79 lists Rogue's context switch registers
 * in firmware stream order. The service takes the registers without a header.
 */
static VkResult
compute_ctx_create(struct pvr_winsys *ws,
                   const struct pvr_winsys_compute_ctx_create_info *info,
                   const struct pvr_device_info *dev_info,
                   struct pvr_winsys_compute_ctx **out)
{
   if (dev_info->ident.arch != PVR_DEVICE_ARCH_ROGUE)
      return VK_ERROR_FEATURE_NOT_PRESENT;

   struct ss_compute_ctx *ctx = alloc_obj(ws, sizeof(*ctx));
   if (!ctx)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const struct pvr_rogue_winsys_compute_ctx_static_state *state =
      &info->static_state.rogue;
   const struct ss_gpu_vk_engine_create engine = {
      .kind = SS_GPU_VK_COMPUTE,
      .priority = info->priority,
      .switch_regs = {
         state->cdm_ctx_store_pds0,
         state->cdm_ctx_store_pds1,
         state->cdm_ctx_terminate_pds,
         state->cdm_ctx_terminate_pds1,
         state->cdm_ctx_resume_pds0,
         state->cdm_ctx_store_pds0_b,
         state->cdm_ctx_resume_pds0_b,
      },
   };
   VkResult result = engine_create(ws, &engine, &ctx->id);
   if (result != VK_SUCCESS) {
      vk_free(ws->alloc, ctx);
      return result;
   }
   ctx->base.ws = ws;
   *out = &ctx->base;
   return VK_SUCCESS;
}

static void compute_ctx_destroy(struct pvr_winsys_compute_ctx *base)
{
   struct ss_compute_ctx *ctx = (struct ss_compute_ctx *)base;
   drop(base->ws, SS_GPU_VK_ENGINE_DROP, ctx->id);
   vk_free(base->ws->alloc, ctx);
}

/* Mesa pvr_drm_job_compute.c:155-215 and include/drm-uapi/pvr_drm.h:1176-1177. */
static struct ss_gpu_vk_stream
compute_stream(const struct pvr_winsys_compute_submit_info *info)
{
   return (struct ss_gpu_vk_stream){
      .data = info->fw_stream,
      .bytes = info->fw_stream_len,
      .flags = info->flags.prevent_all_overlap | (info->flags.use_single_core << 1),
   };
}

static VkResult
compute_submit(const struct pvr_winsys_compute_ctx *base,
               const struct pvr_winsys_compute_submit_info *info,
               UNUSED const struct pvr_device_info *dev_info,
               struct vk_sync *signal)
{
   const struct ss_compute_ctx *ctx = (const struct ss_compute_ctx *)base;
   const struct ss_gpu_vk_stream stream = compute_stream(info);
   const struct ss_gpu_vk_dispatch dispatch = {
      .streams = &stream,
      .count = 1,
      .wait = pvr_ss_sync_id(info->wait),
      .signal = pvr_ss_sync_id(signal),
   };
   return engine_submit(base->ws, ctx->id, &dispatch);
}

static VkResult
compute_submit_batch(const struct pvr_winsys_compute_ctx *base,
                     const struct pvr_winsys_compute_submit_info *infos,
                     size_t count,
                     const struct pvr_device_info *dev_info,
                     struct vk_sync *signal)
{
   const struct ss_compute_ctx *ctx = (const struct ss_compute_ctx *)base;
   STACK_ARRAY(struct ss_gpu_vk_stream, streams, count);
   if (!streams) {
      for (size_t i = 0; i < count; i++) {
         VkResult result = compute_submit(base, &infos[i], dev_info,
                                          i + 1 == count ? signal : NULL);
         if (result != VK_SUCCESS) {
            if (!i)
               return result;
            /* A previous request can already be executing. Keep its
             * ownership in the service and report loss to the caller. */
            p_atomic_set(&pvr_ss(base->ws)->lost, true);
            return VK_ERROR_DEVICE_LOST;
         }
      }
      return VK_SUCCESS;
   }

   for (size_t i = 0; i < count; i++) {
      assert(!i || !infos[i].wait);
      streams[i] = compute_stream(&infos[i]);
   }
   const struct ss_gpu_vk_dispatch dispatch = {
      .streams = streams,
      .count = count,
      .wait = pvr_ss_sync_id(infos[0].wait),
      .signal = pvr_ss_sync_id(signal),
   };
   VkResult result = engine_submit(base->ws, ctx->id, &dispatch);
   STACK_ARRAY_FINISH(streams);
   return result;
}

static VkResult
transfer_ctx_create(struct pvr_winsys *ws,
                    const struct pvr_winsys_transfer_ctx_create_info *info,
                    struct pvr_winsys_transfer_ctx **out)
{
   struct ss_transfer_ctx *ctx = alloc_obj(ws, sizeof(*ctx));
   if (!ctx)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   const struct ss_gpu_vk_engine_create engine = {
      .kind = SS_GPU_VK_TRANSFER,
      .priority = info->priority,
   };
   VkResult result = engine_create(ws, &engine, &ctx->id);
   if (result != VK_SUCCESS) {
      vk_free(ws->alloc, ctx);
      return result;
   }
   ctx->base.ws = ws;
   *out = &ctx->base;
   return VK_SUCCESS;
}

static void transfer_ctx_destroy(struct pvr_winsys_transfer_ctx *base)
{
   struct ss_transfer_ctx *ctx = (struct ss_transfer_ctx *)base;
   drop(base->ws, SS_GPU_VK_ENGINE_DROP, ctx->id);
   vk_free(base->ws->alloc, ctx);
}

/* Mesa pvr_drm_job_transfer.c:114-172 submits one prepare. The winsys
 * interface also carries batches (pvr_winsys.h:285-293). Preserve their
 * order in one request so the first waits and the last signals.
 */
static VkResult
transfer_submit(const struct pvr_winsys_transfer_ctx *base,
                const struct pvr_winsys_transfer_submit_info *info,
                UNUSED const struct pvr_device_info *dev_info,
                struct vk_sync *signal)
{
   const struct ss_transfer_ctx *ctx = (const struct ss_transfer_ctx *)base;
   struct ss_gpu_vk_stream streams[PVR_TRANSFER_MAX_PREPARES_PER_SUBMIT];
   if (!info->cmd_count || info->cmd_count > ARRAY_SIZE(streams))
      return VK_ERROR_UNKNOWN;

   for (uint32_t i = 0; i < info->cmd_count; i++) {
      const struct pvr_winsys_transfer_cmd *cmd = &info->cmds[i];
      streams[i] = (struct ss_gpu_vk_stream) {
         .data = cmd->fw_stream,
         .bytes = cmd->fw_stream_len,
         /* include/drm-uapi/pvr_drm.h:1193 */
         .flags = cmd->flags.use_single_core,
      };
   }
   const struct ss_gpu_vk_dispatch dispatch = {
      .streams = streams,
      .count = info->cmd_count,
      .wait = pvr_ss_sync_id(info->wait),
      .signal = pvr_ss_sync_id(signal),
   };
   return engine_submit(base->ws, ctx->id, &dispatch);
}

void pvr_ss_job_ops(struct pvr_winsys_ops *ops)
{
   ops->free_list_create = list_create;
   ops->free_list_destroy = free_list_destroy;
   ops->render_target_dataset_create = dataset_create;
   ops->render_target_dataset_destroy = dataset_destroy;
   ops->render_ctx_create = render_ctx_create;
   ops->render_ctx_destroy = render_ctx_destroy;
   ops->render_submit = render_submit;
   ops->compute_ctx_create = compute_ctx_create;
   ops->compute_ctx_destroy = compute_ctx_destroy;
   ops->compute_submit = compute_submit;
   ops->compute_submit_batch = compute_submit_batch;
   ops->transfer_ctx_create = transfer_ctx_create;
   ops->transfer_ctx_destroy = transfer_ctx_destroy;
   ops->transfer_submit = transfer_submit;
}
