#ifndef SUNSTONE_A733_GPU_VULKAN_H
#define SUNSTONE_A733_GPU_VULKAN_H
#include <stdint.h>
struct a733_gpu_render;
struct pvr_gpu_event;
/* Worker hooks for live Mesa spaces. Replay and live work share firmware,
 * the service's IRQ, MMU flush, receipt and teardown. */
int a733_vk_attach(struct a733_gpu_render *);
int a733_vk_objects_live(void);
int a733_vk_active(void);
uint64_t a733_vk_wake(void);
int a733_vk_begin(uint64_t deadline);
int a733_vk_staged(void);
int a733_vk_poll(void);
int a733_vk_event(const struct pvr_gpu_event *);
/* The registered caller drains a timed-out request's transport reply. */
int a733_vk_reap_abandoned(uint64_t deadline);
void a733_vk_abort(void);
void a733_vk_account_stopped(void);
int a733_vk_reset_stopped(void);
#endif
