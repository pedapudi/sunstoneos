#ifndef SUNSTONE_A733_GPU_RENDER_H
#define SUNSTONE_A733_GPU_RENDER_H
/* The render path of the OS GPU service (include/gpu_render.h). The service
 * worker calls these at EL1, one at a time; the application task stages a
 * request and reads the result. */
#include "a733_gpu_reserved.h"
#include "a733_gpu_vm_memory.h"
#include "gpu_render.h"
#include "pvr_cccb.h"
#include "pvr_job_sync.h"
#include "pvr_replay.h"
#include <stdatomic.h>

struct pvr_gpu_service;
struct pvr_gpu_service_message;
struct pvr_compute_queue;

enum a733_gpu_render_event_result {
    A733_GPU_RENDER_FOREIGN, A733_GPU_RENDER_HANDLED, A733_GPU_RENDER_RESET
};
enum a733_gpu_render_step_result { A733_GPU_RENDER_HANG = -2 };
struct render_target;
struct render_list;
enum a733_gpu_render_state { A733_GPU_RENDER_IDLE, A733_GPU_RENDER_STAGED, A733_GPU_RENDER_RUNNING,
    A733_GPU_RENDER_DONE, A733_GPU_RENDER_FAILED };
struct a733_gpu_render {
    struct pvr_gpu_service *service;
    struct pvr_compute_queue *queue;
    uint64_t owner;
    struct pvr_fw_heap heap;
    struct pvr_job_sync_set syncs;
    struct umem *ledger;
    struct render_target *targets, *current, *default_target;
    struct render_list *growth, *growth_tail;
    atomic_uint servicing_growth, targets_live;
    uint64_t source, source_bytes, next_memory, next_memory_bytes, copied, cleaned;
    uint64_t deadline, begun, kicked, epoch, ticket;
    uint64_t fence_wake, fence_released; /* service time in us and counter at CPU release */
    unsigned rebuild, discard_detail;
    unsigned char grow_response[PVR_CCB_COMMAND_BYTES];
    struct pvr_ccb_token cleanup_token;
    unsigned cleanup_index, cleanup_sent;
    atomic_uint_fast64_t completed;   /* completed render and Vulkan work */
    int waiting;                      /* the last step waits for the firmware */
    atomic_uint_fast64_t irq_counter; /* counter at the last GPU interrupt, written by the ISR */
    atomic_uint interrupts;           /* interrupts while the replay runs, counted by the ISR */
    uint32_t phase, error, line;
    atomic_uint state; /* enum a733_gpu_render_state; app and worker */
    struct gpu_render_replay request;
    struct gpu_render_result result;
};

/* Bind the application path and the kernel's ledger before the scheduler starts. */
int a733_gpu_render_prepare(struct a733_gpu_render *, struct a733_gpu_reserved *, struct pvr_gpu_service *,
                            struct pvr_compute_queue *, uint64_t owner, struct umem *);
/* After the GPU is proved stopped in reset recovery, discard the lost targets
 * before OPEN replaces the old firmware table. */
int a733_gpu_render_reset_stopped(struct a733_gpu_render *);
/* Worker, READY: admit the staged request. */
int a733_gpu_render_begin(struct a733_gpu_render *, const struct pvr_gpu_service_message *);
/* Control poll: a firmware event for the render path (free-list growth).
 * Reports whether the event is foreign, handled or requires recovery. */
int a733_gpu_render_event(struct a733_gpu_render *, const unsigned char command[PVR_CCB_COMMAND_BYTES]);
/* Worker, READY: one bounded step. 1 progressed, 0 waiting on the GPU or
 * firmware, -1 fault, or A733_GPU_RENDER_HANG after a kicked job times out. */
int a733_gpu_render_poll(struct a733_gpu_render *);
/* Worker: whether the replay runs, and the time the worker must next look at
 * it: the deadline, because every wait ends with a firmware interrupt. */
int a733_gpu_render_active(const struct a733_gpu_render *);
int a733_gpu_render_objects_live(const struct a733_gpu_render *);
/* Active with CPU work or a firmware acceptance pending, not GPU rendering. */
int a733_gpu_render_busy(const struct a733_gpu_render *);
uint64_t a733_gpu_render_wake(const struct a733_gpu_render *, uint64_t now);
/* Interrupt routine, while active: stamp the interrupt for the result. */
void a733_gpu_render_interrupt(struct a733_gpu_render *);
/* Completed render jobs, for the GPU return receipt: 1 after a replay that
 * finished OK, otherwise 0. */
uint64_t a733_gpu_render_completed(const struct a733_gpu_render *);
/* Service failure: the replay ends FAILED, its memory retained. */
void a733_gpu_render_abort(struct a733_gpu_render *);
#endif
