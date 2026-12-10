#ifndef SUNSTONE_A733_GPU_RENDER_H
#define SUNSTONE_A733_GPU_RENDER_H
/* The render path of the OS GPU service (include/gpu_render.h). The service
 * worker calls these at EL1, one at a time; the application task stages a
 * request and reads the result. */
#include "a733_gpu_reserved.h"
#include "a733_gpu_vm_memory.h"
#include "gpu_render.h"
#include "pvr_cccb.h"
#include "pvr_mips.h"
#include "pvr_replay.h"
#include <stdatomic.h>

struct pvr_gpu_service;
struct pvr_gpu_service_message;
struct pvr_compute_queue;

/* Firmware objects, in two uncached pages mapped at A733_GPU_RENDER_OBJECTS:
 * page 0 holds the render context and its state, the ring controls, the
 * memory context, the HWRT records, the free-list records and the two
 * timelines; page 1 holds the geometry and fragment rings. */
#define A733_GPU_RENDER_OBJECTS UINT32_C(0xc0c00000)
#define A733_GPU_RENDER_PAGES 2u
/* A free list of the target: its entries in the memory copy, the pages in it
 * and the pages held back for growth (drm/imagination's current_pages plus
 * ready_pages, and ready_pages). */
struct a733_gpu_render_list { uint32_t *entries; uint32_t active, ready; };
enum a733_gpu_render_state { A733_GPU_RENDER_IDLE, A733_GPU_RENDER_STAGED, A733_GPU_RENDER_RUNNING,
    A733_GPU_RENDER_DONE, A733_GPU_RENDER_FAILED };
struct a733_gpu_render {
    struct pvr_gpu_service *service;
    struct pvr_compute_queue *queue;
    struct a733_gpu_reserved *firmware;
    uint64_t owner;
    struct device_memory_lease objects_lease, maps_lease, table_lease;
    struct device_memory_extent objects_extent, maps_extent, table_extent;
    uint64_t object_pages[A733_GPU_RENDER_PAGES];
    struct pvr_mips_object object;
    struct a733_gpu_vm_memory vm;
    struct pvr_gpu_vm_requirements requirements;
    struct pvr_cccb geometry, fragment;
    struct pvr_replay_package package;
    unsigned char geometry_command[PVR_REPLAY_GEOMETRY_BYTES];
    unsigned char partial_command[PVR_REPLAY_FRAGMENT_BYTES], fragment_command[PVR_REPLAY_FRAGMENT_BYTES];
    unsigned char geometry_update[8], fragment_fence[8], partial_update[8], fragment_update[8];
    /* The admitted leases: CPU (and physical) address and bytes. */
    uint64_t source, source_bytes, memory, memory_bytes, copied, cleaned, pm_pages, pm_base;
    uint64_t deadline, begun, kicked, epoch, ticket;
    uint64_t fence_wake, fence_released; /* service time in us; counter at the CPU store */
    /* The target: built once, rendered frame by frame, released on RELEASE or
     * by the next BUILD (rebuild). next_memory is the BUILD's admitted lease. */
    unsigned target, rebuild;
    uint32_t frame;
    struct gpu_render_replay target_request;
    uint64_t next_memory, next_memory_bytes;
    /* Free-list growth: the next unused page of the memory lease, requests
     * from the control poll (bit 0 local, bit 1 global), the staged answer. */
    struct a733_gpu_render_list lists[2];
    uint64_t pm_next, image;
    unsigned grow_pending, grow_staged;
    /* Firmware reset notifications during the request: those naming the
     * render context, and the last one's flags (bit 2 seen) and value. */
    uint32_t resets, reset_flags, reset_value;
    uint32_t grow_requests, grown_pages;
    unsigned char grow_response[PVR_CCB_COMMAND_BYTES];
    struct pvr_ccb_token cleanup_token;
    unsigned cleanup_index, cleanup_sent;
    atomic_uint_fast64_t completed;   /* frames rendered */
    int waiting;                      /* the last step waits for the firmware */
    atomic_uint_fast64_t irq_counter; /* counter at the last GPU interrupt, written by the ISR */
    atomic_uint interrupts;           /* interrupts while the replay runs, counted by the ISR */
    uint32_t phase, error, line;
    atomic_uint state; /* enum a733_gpu_render_state; app and worker */
    struct gpu_render_replay request;
    struct gpu_render_result result;
};

/* Before the scheduler, after a733_gpu_queue_prepare on the same service:
 * take the two object pages and attach the render path to the service
 * configuration. */
int a733_gpu_render_prepare(struct a733_gpu_render *, struct a733_gpu_reserved *, struct pvr_gpu_service *,
                            struct pvr_compute_queue *, uint64_t owner);
/* Worker: the firmware object for the MIPS map at OPEN. */
unsigned a733_gpu_render_objects(struct a733_gpu_render *, struct pvr_mips_object *, unsigned);
/* Worker, READY: admit the staged request. */
int a733_gpu_render_begin(struct a733_gpu_render *, const struct pvr_gpu_service_message *);
/* Control poll: a firmware event for the render path (free-list growth).
 * 1 retained for the next step, 0 not the render path's. */
int a733_gpu_render_event(struct a733_gpu_render *, const unsigned char command[PVR_CCB_COMMAND_BYTES]);
/* Worker, READY: one bounded step. 1 progressed, 0 waiting on the GPU or
 * firmware, -1 fault (the service fails). */
int a733_gpu_render_poll(struct a733_gpu_render *);
/* Worker: whether the replay runs, and the time the worker must next look at
 * it: the deadline, because every wait ends with a firmware interrupt. */
int a733_gpu_render_active(const struct a733_gpu_render *);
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
