#ifndef SUNSTONE_PVR_COMPUTE_FAST_H
#define SUNSTONE_PVR_COMPUTE_FAST_H
#include <stdatomic.h>
#include "gpu_queue.h"
#include "FreeRTOS.h"
#include "task.h"

#include "sunstone_notify.h"
#ifdef SUNSTONE_A733_OS
/* Same definition as the peer deadline selector and startup-ready signal. */
#define PVR_COMPUTE_FAST_NOTIFY SS_NOTIFY_DEADLINE
#else
#define PVR_COMPUTE_FAST_NOTIFY SS_NOTIFY_REQUEST_WAIT
#endif
#define PVR_COMPUTE_FAST_PENDING 7
#define PVR_COMPUTE_FAST_LOCKED 8
struct pvr_compute_queue;
struct pvr_compute_fast_entry {
    struct gpu_queue_binding *binding;
    uint32_t sequence, bindings;
    uint64_t kicked, deadline;
    uint32_t serial, client, fault, has_write;
    atomic_uint_fast64_t done_us;
#ifdef SUNSTONE_GPU_FAST_TIMING
    atomic_uint_fast64_t irq_counter;
#endif
    uint64_t binding0;
    uint32_t groups[3], cdm_linked;
};
struct pvr_compute_fast {
    /* Task-only transport lock. ISR never acquires it. */
    atomic_uintptr_t locked; /* Current TaskHandle_t, zero when free. */
    atomic_uint enabled, submitted, completed, irq_error, fault_claimed;
#ifdef SUNSTONE_A733_OS
    atomic_uint_fast64_t armed_deadline;
#endif
    uint32_t fault_observed, fault_submitted, fault_line;
    /* The serial whose deadline expired, or 0. Recovery fails this job with the
     * latched error and every other job in flight with GPU_QUEUE_RESET. */
    uint32_t guilty;
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    unsigned peer_pending_at_seal;
    uint32_t peer_observation; /* Diagnostic bits for gpu_queue_record.reserved. */
#endif
    struct pvr_compute_fast_entry *entry;
    unsigned capacity, head, used;
    uint64_t last_now;
};

/* The caller holds the transport lock. Deadlines never decrease in serial
 * order, so the first unfinished slot gives the next deadline.
 * Skip faulted slots within the submitted range. At UINT32_MAX there is no
 * successor, and serial zero denotes an empty slot. */
static inline const struct pvr_compute_fast_entry *pvr_compute_fast_first_pending(
    const struct pvr_compute_fast *fast, uint32_t completed, uint32_t submitted)
{
    for (unsigned i = 0; i < fast->capacity && completed < submitted; ++i) {
        const struct pvr_compute_fast_entry *entry = &fast->entry[completed % fast->capacity];
        ++completed;
        if (entry->serial == completed && !entry->fault) return entry;
    }
    return NULL;
}

#ifdef SUNSTONE_GPU_FAST_TIMING
#define PVR_COMPUTE_SNAPSHOT(q,w,t) pvr_compute_fast_snapshot((q),(w),(t))
#else
#define PVR_COMPUTE_SNAPSHOT(q,w,t) pvr_compute_fast_snapshot((q),(w))
#endif
int pvr_compute_fast_lock(struct pvr_compute_queue *);
void pvr_compute_fast_unlock(struct pvr_compute_queue *);
/* Called only after device IRQ acknowledgement completed. The ISR variant
 * uses FromISR notification APIs; neither operation takes the transport lock. */
/* Caller holds pvr_gpu_service_irq_lock. Returns the observed completion frontier. */
uint32_t pvr_compute_fast_snapshot_locked(struct pvr_compute_queue *
#ifdef SUNSTONE_GPU_FAST_TIMING
    ,uint64_t irq_counter
#endif
    );
void pvr_compute_fast_notify_completed(struct pvr_compute_queue *, uint32_t completed, BaseType_t *woken);
void pvr_compute_fast_snapshot(struct pvr_compute_queue *, BaseType_t *woken
#ifdef SUNSTONE_GPU_FAST_TIMING
    ,uint64_t irq_counter
#endif
    );
void pvr_compute_fast_ready(struct pvr_compute_queue *);
void pvr_compute_fast_seal(struct pvr_compute_queue *);
int pvr_compute_fast_submit(struct pvr_compute_queue *, unsigned, const struct gpu_queue_job *, uint32_t *);
#ifdef SUNSTONE_GPU_FAST_TIMING
struct gpu_queue_dispatch_probe;
int pvr_compute_fast_submit_probe(struct pvr_compute_queue *, unsigned, const struct gpu_queue_job *,
    uint32_t *, struct gpu_queue_dispatch_probe *);
#endif
int pvr_compute_fast_submit_batch(struct pvr_compute_queue *, unsigned, const struct gpu_queue_job *,
    unsigned count, struct gpu_queue_fence *fences, uint32_t *accepted);
int pvr_compute_fast_collect(struct pvr_compute_queue *,unsigned,uint32_t serial,uint32_t sequence,
    struct gpu_queue_record *);
int pvr_compute_fast_poll(struct pvr_compute_queue *);
#endif
