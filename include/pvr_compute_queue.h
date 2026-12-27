#ifndef SUNSTONE_PVR_COMPUTE_QUEUE_H
#define SUNSTONE_PVR_COMPUTE_QUEUE_H
/* The GPU compute queue inside the GPU service worker
 * (drivers/gpu/pvr_gpu_service.c, docs/designs/gpu-compute-queue.md).
 *
 * The worker calls these bounded operations at EL1, one at a time and
 * without a tick wait. */
#include <stdatomic.h>
#include <stdint.h>
#include "gpu_queue.h"
#include "pvr_cccb.h"
#include "pvr_mips.h"
#include "a733_gpu_vm_memory.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "pvr_compute_fast.h"
#include "sunstone_accel_obs.h"
#include "aarch64_device_memory.h"
#include "a733_range.h"

struct a733_gpu_queue;
struct pvr_gpu_service;
struct pvr_gpu_service_config;

/* Firmware-only objects, one uncached page each:
 * compute context, register state, client-ring control, client ring,
 * memory context, timeline. */
#define PVR_COMPUTE_QUEUE_OBJECTS 6u

/* The job page (GPU-read-only, in the PDS heap):
 * - 0-127: PDS data, written at creation; the binding-0 address and the
 *   group counts are rewritten only when they differ from the previous job,
 *   and the counts only for a program that reads them. A GRID_INLINE
 *   program's argument block is rewritten at bytes 80 and 112 every job;
 * - 128-191: PDS dispatch program, written at creation;
 * - 192-255: fence PDS program, written at creation;
 * - 256-315: CDM stream, reusable for the same grid unless a batch
 *   replaced the fence command with a link to another slot;
 * - 320-: argument block, per job (8 bytes for each binding after the first,
 *   then the declared argument bytes). Unused by a GRID_INLINE program.
 * Single jobs clean the changed PDS lines and the argument block, including
 * the adjacent CDM line when the stream changes. */
#define PVR_COMPUTE_QUEUE_PDS_DATA 0u
#define PVR_COMPUTE_QUEUE_FENCE 192u
#define PVR_COMPUTE_QUEUE_CDM 256u
#define PVR_COMPUTE_QUEUE_ARGUMENTS 320u

/* Slot shared with the client task. Every access to slot_state, lost and
 * wake is sequentially consistent on both sides. */
enum pvr_compute_queue_slot { PVR_COMPUTE_QUEUE_CLOSED, PVR_COMPUTE_QUEUE_IDLE,
    PVR_COMPUTE_QUEUE_RESERVED, PVR_COMPUTE_QUEUE_SUBMITTED, PVR_COMPUTE_QUEUE_TAKEN };

enum pvr_compute_queue_phase { PVR_COMPUTE_QUEUE_NEW, PVR_COMPUTE_QUEUE_BOUND,
    PVR_COMPUTE_QUEUE_CREATED, PVR_COMPUTE_QUEUE_PUBLISHING, PVR_COMPUTE_QUEUE_TABLES,
    PVR_COMPUTE_QUEUE_PUBLISHED, PVR_COMPUTE_QUEUE_FORMAT, PVR_COMPUTE_QUEUE_READY,
    PVR_COMPUTE_QUEUE_IN_FLIGHT, PVR_COMPUTE_QUEUE_FAILED };

/* Each admitted task shares the owner's trusted program and mappings and
 * owns its submission, completion and notification state. */
struct pvr_compute_queue_client {
    QueueHandle_t completions;
    StaticQueue_t completion_state;
    uint8_t completion_storage[sizeof(struct gpu_queue_record)];
    TaskHandle_t task;
    atomic_uint slot_state, client_owed;
    atomic_uint_fast64_t not_after;
    struct gpu_queue_job slot;
    atomic_uint sequence;
    atomic_uint waiter, lock_waiter, pending, fault_through;
#ifdef SUNSTONE_GPU_FAST_TIMING
    atomic_uint_fast64_t last_irq, last_wake;
#endif
};
struct pvr_compute_queue_client_view {
    QueueHandle_t completions;
    atomic_uint *slot_state, *client_owed, *sequence;
    atomic_uint_fast64_t *not_after;
    struct gpu_queue_job *slot;
};

enum pvr_compute_attach_phase {
    PVR_COMPUTE_ATTACH_IDLE, PVR_COMPUTE_ATTACH_REQUEST, PVR_COMPUTE_ATTACH_BUILD,
    PVR_COMPUTE_ATTACH_PUBLISH, PVR_COMPUTE_ATTACH_FLUSH_BEGIN, PVR_COMPUTE_ATTACH_FLUSH,
    PVR_COMPUTE_ATTACH_FORMAT, PVR_COMPUTE_ATTACH_CLEANUP, PVR_COMPUTE_ATTACH_DRAIN_READERS,
    PVR_COMPUTE_ATTACH_DONE
};
struct pvr_compute_attach {
    struct pvr_compute_queue *candidate;
    uint64_t ticket, deadline;
    uint32_t generation, destroy_generation;
    struct pvr_ccb_token cleanup;
    int result;
    atomic_uint phase;
};

struct pvr_compute_queue {
    struct pvr_compute_fast fast;
    struct a733_gpu_queue *owner;
    /* The first context owns the device transport. The worker publishes
     * other contexts after their firmware mappings are live. */
    struct pvr_compute_queue *transport_owner;
    _Atomic(struct pvr_compute_queue *) next;
    atomic_uint list_readers;
    struct pvr_compute_attach attach;
    uint32_t last_generation;
    struct pvr_mips_buffer firmware[PVR_COMPUTE_QUEUE_OBJECTS], publish[10];
    uint32_t firmware_address[PVR_COMPUTE_QUEUE_OBJECTS];
    uint32_t previous_sequence;
    uint32_t publish_index, publish_page, generation;
    atomic_uint final_close, retired, attached_owed;
    unsigned char *job_cpu;
    uint64_t epoch, resume, task_word, job_gpu;
    struct gpu_queue_context_config create_config;
    struct gpu_queue_program create_program;
    uint64_t create_ticket, close_ticket;
    atomic_uint create_pending, create_done;
    atomic_uint close_pending;
    struct pvr_compute_queue_client *clients;
    unsigned client_count, client_capacity;
    struct pvr_gpu_service *service;
    struct pvr_mips_object objects[PVR_COMPUTE_QUEUE_OBJECTS];
    struct pvr_cccb client;
    struct gpu_queue_lease_info *lease;
    unsigned job_stride, max_bindings, max_argument_bytes, admitted_jobs;
    uint32_t lease_count, coefficients, phase, error, sequence, owed, held, priority, payload_cache;
    uint32_t common_words; /* immutable admitted system values plus local words */
    uint32_t abi;          /* the program's GPU_QUEUE_ABI_*, fixed at creation */
    uint32_t command_flags; /* immutable firmware compute command flags */
    /* Worker-owned: one terminal breadcrumb before publishing a job record. */
    unsigned crumb_pending;
    uint64_t job_us, deadline, kicked;
    unsigned char command[96], update[8];
    struct gpu_queue_job job;     /* the worker's copy */
    /* Shared with the client. */
    atomic_uint lost, wake, low_reserved;
#ifdef SUNSTONE_A733_OS
    atomic_uint owner_waiting, lifecycle_waiting;
#endif
    atomic_uint recovering;
    unsigned active_client, next_client;
    uint32_t timeline_serial, timeline_previous;
    atomic_uint completed_jobs;
    unsigned reset_pending;
#ifdef SUNSTONE_SYSINFO
    struct os_accel_queue_stats observations;
#endif
};

/* Collection, waiter registration and unlock must agree during recovery.
 * A completed serial alone cannot release an output until the worker has
 * verified isolation. It publishes fault_through for all retained records
 * before waking clients. Serials never wrap or restart in a context. */
static inline int pvr_compute_fence_ready(const struct pvr_compute_queue *q, unsigned client, uint32_t target)
{
    const uint32_t completed = atomic_load(&q->fast.completed);
    if (atomic_load(&q->fast.irq_error)) return 0;
    return (target <= completed && !atomic_load(&q->recovering)) ||
        target <= atomic_load(&q->clients[client].fault_through);
}

static inline struct pvr_compute_queue *pvr_compute_queue_transport(struct pvr_compute_queue *q)
{ return q->transport_owner ? q->transport_owner : q; }

static inline struct pvr_compute_queue *pvr_compute_queue_next(const struct pvr_compute_queue *q)
{ return atomic_load_explicit(&q->next, memory_order_seq_cst); }

static inline int pvr_compute_queue_attaching(const struct pvr_compute_queue *q)
{
    const unsigned phase = atomic_load_explicit(&q->attach.phase, memory_order_acquire);
    return phase >= PVR_COMPUTE_ATTACH_BUILD && phase <= PVR_COMPUTE_ATTACH_DRAIN_READERS;
}

/* The reader count and list links have one order. An unlink that sees no
 * readers precedes every new reader's first link load. */
static inline void pvr_compute_queue_read_enter(struct pvr_compute_queue *primary)
{ atomic_fetch_add(&primary->list_readers, 1); }
void pvr_compute_queue_read_leave(struct pvr_compute_queue *primary, BaseType_t *woken);

int pvr_compute_queue_client_view(struct pvr_compute_queue *, unsigned,
    struct pvr_compute_queue_client_view *);
/* Inputs supplied to the EL1 fast call stay mapped until it returns. */
static inline int pvr_compute_queue_el0_span(const void *pointer, size_t bytes, int write)
{
    if (!a733_span_excl_nonempty(pointer, bytes)) return 0;
    const uintptr_t last = (uintptr_t)pointer + bytes - 1;
    uintptr_t first = (uintptr_t)pointer;
    struct aarch64_translation t;
    for (;;) {
        if (!aarch64_device_translate_el0(first, write, &t)) return 0;
        if (first / 4096 == last / 4096) return 1;
        first = (first & ~(uintptr_t)4095) + 4096;
    }
}

static inline unsigned pvr_compute_queue_admit_job(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *j, int check_serial, int from_el0)
{
    if (!j || !j->bindings || j->bindings > q->max_bindings ||
        !gpu_queue_job_has_bindings(j) || j->reserved) return GPU_QUEUE_BINDING;
    if (j->argument_bytes > q->max_argument_bytes || !gpu_queue_job_has_arguments(j) ||
        (q->abi == GPU_QUEUE_ABI_GRID_INLINE &&
        8u * (j->bindings - 1u) + j->argument_bytes > GPU_QUEUE_INLINE_BYTES)) return GPU_QUEUE_ARGUMENTS;
    if (j->binding_data && ((uintptr_t)j->binding_data % _Alignof(struct gpu_queue_binding) ||
            (from_el0 && !pvr_compute_queue_el0_span(j->binding_data, j->bindings * sizeof(*j->binding_data), 0))))
        return GPU_QUEUE_BINDING;
    if (from_el0 && j->argument_data && j->argument_bytes &&
        !pvr_compute_queue_el0_span(j->argument_data, j->argument_bytes, 0)) return GPU_QUEUE_ARGUMENTS;
    if (!j->groups[0] || !j->groups[1] || !j->groups[2]) return GPU_QUEUE_GRID;
    struct pvr_compute_queue_client_view v;
    if (!pvr_compute_queue_client_view(q, client, &v) || !j->sequence ||
        j->sequence <= atomic_load(v.sequence) || j->sequence == UINT32_MAX ||
        (check_serial && q->timeline_serial == UINT32_MAX)) return GPU_QUEUE_SEQUENCE;
    for (unsigned i = 0; i < j->bindings; ++i) {
        const struct gpu_queue_binding *b = &gpu_queue_job_bindings(j)[i];
        if (b->lease >= q->lease_count || b->reserved) return GPU_QUEUE_BINDING;
        const struct gpu_queue_lease_info *l = &q->lease[b->lease];
        if (b->address >= l->bytes || b->sync_offset > l->bytes || b->sync_bytes > l->bytes - b->sync_offset)
            return GPU_QUEUE_RANGE;
    }
    return GPU_QUEUE_NO_DETAIL;
}
int pvr_compute_queue_clients_idle(struct pvr_compute_queue *);
int pvr_compute_queue_clients_closed(const struct pvr_compute_queue *);
int pvr_compute_queue_clients_owed(const struct pvr_compute_queue *);
int pvr_compute_queue_client_register(struct pvr_compute_queue *, TaskHandle_t);
int pvr_compute_queue_runtime_program(const struct gpu_queue_program *);
/* After native reset/readback, complete OFF and memory reclaim only. Publish
 * the failed active record, preserving the other caller's submitted slot. */
int pvr_compute_queue_recovered(struct pvr_compute_queue *);

/* Before the scheduler, at EL1, after the platform reserves payload and
 * firmware pages: bind the component and set config->compute_queue.
 * No device access. */
int pvr_compute_queue_bind(struct pvr_compute_queue *, struct pvr_gpu_service *,
                           struct pvr_gpu_service_config *);
/* CREATE request, device COLD: copy the program; plan the leases and the
 * internal pages with pvr_gpu_vm_require; acquire the planned table pages,
 * from the GPU write-back pool; build the GPU address space once with pvr_gpu_vm_build, which needs that
 * exact size; build the firmware context. The worker then runs OPEN.
 * 1 accepted, 0 refused without device access. */
int pvr_compute_queue_finish_attached(uint32_t ticks);
/* Resume the application owner's timed-out OPEN or CLOSE before final shutdown. */
int pvr_compute_queue_finish_lifetime(uint64_t until_us);
int pvr_compute_queue_attach_begin(struct pvr_compute_queue *, uint64_t deadline);
int pvr_compute_queue_destroy_begin(struct pvr_compute_queue *, uint64_t deadline);
int pvr_compute_queue_attach_poll(struct pvr_compute_queue *);
void pvr_compute_queue_attach_abort(struct pvr_compute_queue *);

int pvr_compute_queue_create(struct pvr_compute_queue *, const struct gpu_queue_context_config *);

/* Serialized worker operations. */
unsigned pvr_compute_queue_objects(struct pvr_compute_queue *, struct pvr_mips_object *, unsigned);
int pvr_compute_queue_prepare(struct pvr_compute_queue *, uint64_t deadline);
int pvr_compute_queue_publish(struct pvr_compute_queue *);   /* 1 done, 0 pending, -1 fault */
int pvr_compute_queue_poll(struct pvr_compute_queue *);      /* -1 fault */
int pvr_compute_queue_event(struct pvr_compute_queue *, const unsigned char command[88]);
void pvr_compute_queue_abort(struct pvr_compute_queue *);
int pvr_compute_queue_close(struct pvr_compute_queue *);     /* 1 sealed, 0 busy */
/* Worker only, after final_close: discard at most one completed output per
 * client. No running job or reserved caller slot is cleared. */
int pvr_compute_queue_quiesce(struct pvr_compute_queue *,uint32_t *abandoned);
/* 1 while a job is in flight (deadline: its hang bound) or waits in the slot
 * with a kick deadline (deadline: not_after). */
int pvr_compute_queue_deadline(const struct pvr_compute_queue *, uint64_t *deadline);
int pvr_compute_queue_submitting(const struct pvr_compute_queue *);
uint64_t pvr_compute_queue_progress(const struct pvr_compute_queue *);
/* Performance hold: stop kicking; 1 once nothing is in flight. A job
 * submitted during the hold waits in the slot. release kicks it. */
int pvr_compute_queue_hold(struct pvr_compute_queue *);
int pvr_compute_queue_release(struct pvr_compute_queue *);
/* After healthy STOPPED: restore the memory-context record and the firmware
 * context, and restore the timeline to the last
 * sequence. The GPU tables stay published and unchanged. */
int pvr_compute_queue_reopen(struct pvr_compute_queue *);

/* Client side of gpu_queue_submit after the slot holds the job:
 *   atomic_store(&slot_state, SUBMITTED);
 *   if (atomic_exchange(&wake, 1) == 0) send one wake message;
 * Worker, on that wake message, before taking the slot:
 *   atomic_store(&wake, 0);
 *   if (atomic_load(&slot_state) == SUBMITTED) take the job;
 * In the single order of these sequentially consistent operations, either
 * the worker's clear precedes the client's exchange, which then sends, or the
 * client's store precedes the worker's load, which then sees the job. The
 * worker can therefore wait with portMAX_DELAY when idle without losing a
 * job. The request queue holds one message per client, one interrupt wake
 * and this one wake, so the send cannot find it full. */
int pvr_compute_queue_wake(struct pvr_compute_queue *);
/* Bind the single boot application's interface and its declared submitter
 * storage before scheduling. Caller zero is the application's main task. */
int pvr_compute_queue_client_bind(struct pvr_compute_queue *,
                                 struct pvr_compute_queue_client *, unsigned capacity);
/* Runtime hook: 1 live, 0 thermally parked, -1 failed. */
int pvr_compute_queue_runtime_sync(void);
/* Hot-path admission reads published lifecycle/thermal state only. */
int pvr_compute_queue_runtime_admit(void);
void pvr_compute_queue_runtime_opened(uint64_t epoch);
void pvr_compute_queue_runtime_closed(void);
#endif
