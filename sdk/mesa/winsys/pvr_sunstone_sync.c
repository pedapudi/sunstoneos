/* SPDX-License-Identifier: MIT */
#include "pvr_sunstone.h"
#include "pvr_device.h"
#include "util/u_atomic.h"
#include "vk_alloc.h"

struct pvr_ss_sync {
   struct vk_sync base;
   uint64_t id;
};

uint64_t
pvr_ss_sync_id(struct vk_sync *sync)
{
   return sync ? ((struct pvr_ss_sync *)sync)->id : 0;
}

static struct pvr_ss_winsys *
device_winsys(struct vk_device *device)
{
   return pvr_ss(container_of(device, struct pvr_device, vk)->ws);
}

static VkResult
sync_create(struct vk_device *device, struct vk_sync *sync, uint64_t initial)
{
   struct pvr_ss_winsys *ss = device_winsys(device);
   struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_SYNC_CREATE, .space = ss->space,
      .sync = {.timeline = !!(sync->flags & VK_SYNC_IS_TIMELINE), .value = initial},
   };
   struct ss_gpu_vk_reply reply;
   VkResult result = pvr_ss_call(ss, &req, &reply);
   if (result == VK_SUCCESS)
      ((struct pvr_ss_sync *)sync)->id = reply.id;
   return result;
}

static VkResult
sync_request(struct vk_device *device, struct vk_sync *sync, enum ss_gpu_vk_op op,
             uint64_t value, uint64_t source, uint64_t *out)
{
   struct pvr_ss_winsys *ss = device_winsys(device);
   struct ss_gpu_vk_request req = {
      .op = op, .space = ss->space, .id = pvr_ss_sync_id(sync),
      .sync = {.value = value, .source = source},
   };
   struct ss_gpu_vk_reply reply;
   VkResult result = pvr_ss_call(ss, &req, &reply);
   if (out && result == VK_SUCCESS)
      *out = reply.value;
   return result;
}

static void
sync_finish(struct vk_device *device, struct vk_sync *sync)
{
   if (sync_request(device, sync, SS_GPU_VK_SYNC_DROP, 0, 0, NULL) != VK_SUCCESS)
      vk_device_set_lost(device, "GPU sync object release failed");
}

static VkResult
sync_signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   return sync_request(device, sync, SS_GPU_VK_SYNC_SIGNAL, value, 0, NULL);
}

static VkResult
sync_value(struct vk_device *device, struct vk_sync *sync, uint64_t *value)
{
   return sync_request(device, sync, SS_GPU_VK_SYNC_VALUE, 0, 0, value);
}

static VkResult
sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   return sync_request(device, sync, SS_GPU_VK_SYNC_RESET, 0, 0, NULL);
}

static VkResult
sync_move(struct vk_device *device, struct vk_sync *dst, struct vk_sync *src)
{
   return sync_request(device, dst, SS_GPU_VK_SYNC_MOVE, 0, pvr_ss_sync_id(src), NULL);
}

/* pvr_drm_job_null.c:52-117 preserves each predecessor until the new
 * signal completes. The service captures payload references at JOIN. */
static VkResult
sync_points(struct pvr_ss_winsys *ss, const struct vk_sync_wait *waits,
            uint32_t count, struct ss_gpu_vk_request *req, uint64_t deadline)
{
   struct ss_gpu_vk_point single, *points = &single;
   if (count > 1) {
      points = vk_alloc(ss->base.alloc, count * sizeof(*points), 8,
                        VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
      if (!points)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   for (uint32_t i = 0; i < count; i++) {
      if (waits[i].sync)
         points[req->sync.count++] = (struct ss_gpu_vk_point) {
            .id = pvr_ss_sync_id(waits[i].sync), .value = waits[i].wait_value,
         };
   }
   req->sync.points = points;
   struct ss_gpu_vk_reply reply;
   VkResult result = req->op == SS_GPU_VK_SYNC_WAIT
                        ? pvr_ss_result(ss_gpu_vk_wait(req, deadline))
                        : pvr_ss_call(ss, req, &reply);
   if (points != &single)
      vk_free(ss->base.alloc, points);
   return result;
}

static VkResult
sync_wait_many(struct vk_device *device, uint32_t count,
               const struct vk_sync_wait *waits, enum vk_sync_wait_flags flags,
               uint64_t absolute_timeout_ns)
{
   struct pvr_ss_winsys *ss = device_winsys(device);
   if (p_atomic_read(&ss->lost))
      return VK_ERROR_DEVICE_LOST;
   struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_SYNC_WAIT, .space = ss->space,
      .sync.wait_any = !!(flags & VK_SYNC_WAIT_ANY),
   };
   VkResult result = sync_points(ss, waits, count, &req, absolute_timeout_ns);
   if (result == VK_ERROR_DEVICE_LOST)
      p_atomic_set(&ss->lost, true);
   return result;
}

static VkResult
null_submit(struct pvr_winsys *ws, struct vk_sync_wait *waits, uint32_t count,
            struct vk_sync_signal *signal)
{
   struct pvr_ss_winsys *ss = pvr_ss(ws);
   struct ss_gpu_vk_request req = {
      .op = SS_GPU_VK_SYNC_JOIN, .space = ss->space,
      .id = pvr_ss_sync_id(signal->sync), .sync.value = signal->signal_value,
   };
   return sync_points(ss, waits, count, &req, 0);
}

void
pvr_ss_sync_init(struct pvr_ss_winsys *ss)
{
   ss->base.syncobj_type = (struct vk_sync_type) {
      .size = sizeof(struct pvr_ss_sync),
      .features = VK_SYNC_FEATURE_BINARY | VK_SYNC_FEATURE_TIMELINE |
                  VK_SYNC_FEATURE_GPU_WAIT | VK_SYNC_FEATURE_GPU_MULTI_WAIT |
                  VK_SYNC_FEATURE_CPU_WAIT | VK_SYNC_FEATURE_CPU_SIGNAL |
                  VK_SYNC_FEATURE_CPU_RESET | VK_SYNC_FEATURE_WAIT_ANY |
                  VK_SYNC_FEATURE_WAIT_BEFORE_SIGNAL,
      .init = sync_create, .finish = sync_finish, .signal = sync_signal,
      .get_value = sync_value, .reset = sync_reset, .move = sync_move,
      .wait_many = sync_wait_many,
   };
   ss->base.sync_types[0] = &ss->base.syncobj_type;
   ss->ops.null_job_submit = null_submit;
}
