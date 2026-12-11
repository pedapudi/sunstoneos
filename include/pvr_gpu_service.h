#ifndef SUNSTONE_PVR_GPU_SERVICE_H
#define SUNSTONE_PVR_GPU_SERVICE_H
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include <stdatomic.h>
#ifdef SUNSTONE_A733_OS
#include "sunstone_deadline.h"
#endif
#include "pvr_fw_state.h"
#include "pvr_gpu_stop.h"
#include "pvr_gpu_flush.h"
#include "pvr_free_list.h"
#ifdef PVR_GPU_PERFORMANCE
#include "pvr_gpu_clock.h"
#include "a733_perf_mode.h"
#define PVR_GPU_PERF_READY 1u
#define PVR_GPU_PERF_OWNER 2u
#define PVR_GPU_PERF_FAILED 4u
#endif
struct pvr_compute_service;
#ifdef SUNSTONE_GPU_FAST_TIMING
struct gpu_queue_dispatch_probe;
#endif
struct pvr_compute_queue;
struct a733_gpu_queue;
struct pvr_gpu_service;
struct pvr_render_service;
struct a733_gpu_graphics_memory;
struct a733_gpu_disposal;
struct a733_gpu_render;
struct pvr_render_texture_request;
struct pvr_render_texture_frame;

#define PVR_GPU_SERVICE_NO_CLIENT ((unsigned)-1)
/* Wake messages carry PVR_GPU_SERVICE_NO_CLIENT. Ticket 0 is the
 * interrupt handler's; the compute queue coalesces its own wake ticket. */
#define PVR_GPU_SERVICE_QUEUE_WAKE 1u
#define PVR_GPU_SERVICE_REQUESTS(clients) ((size_t)(clients) + 2u)
#define PVR_GPU_SERVICE_STACK_WORDS 4096u
#define PVR_GPU_SERVICE_IRQ_REARM_ATTEMPTS 32u
/* Worker pacing, in microseconds. Steps that progress continue without waiting
 * for at most BURST_US while nothing is queued. A ready session with a job in
 * flight waits at most JOB_POLL_US, or until the job deadline if that is
 * earlier, so a job completes after a lost interrupt or in an image without
 * interrupt delivery. A ready idle session without interrupt delivery waits at
 * most IDLE_POLL_US, so firmware events that arrive with no job are drained. */
#define PVR_GPU_SERVICE_BURST_US 200u
#define PVR_GPU_SERVICE_JOB_POLL_US 4000u
#define PVR_GPU_SERVICE_IDLE_POLL_US 50000u
/* Longest run of CPU-only bursts outside a job or render before the worker
 * blocks for one tick, so tasks below its priority on its core still run
 * during long preparation or disposal. Submitting and completing a job or
 * render is exempt: no tick wait lies between a request and its kick. */
#define PVR_GPU_SERVICE_CPU_RUN_US 1000u
/* Firmware UPDATE_STATS counters: partial renders, out-of-memory events and
 * TA, 3D, CDM and TDM context stores, in firmware statistic order 1..6. */
#define PVR_GPU_SERVICE_STATISTICS 6u
enum pvr_gpu_service_phase { PVR_GPU_SERVICE_COLD, PVR_GPU_SERVICE_STARTING,
    PVR_GPU_SERVICE_CHECKING, PVR_GPU_SERVICE_READY, PVR_GPU_SERVICE_STOPPING,
    PVR_GPU_SERVICE_STOPPED, PVR_GPU_SERVICE_FAILED, PVR_GPU_SERVICE_ENABLING,
    PVR_GPU_SERVICE_BUILDING, PVR_GPU_SERVICE_DRAINING, PVR_GPU_SERVICE_PUBLISHING, PVR_GPU_SERVICE_PUBLISHING_GRAPHICS,
    PVR_GPU_SERVICE_COMPUTE_CLEANUP, PVR_GPU_SERVICE_GRAPHICS_CLEANUP, PVR_GPU_SERVICE_DISPOSING, PVR_GPU_SERVICE_DISPOSED,
    PVR_GPU_SERVICE_RECONSTRUCTING, PVR_GPU_SERVICE_PARKING, PVR_GPU_SERVICE_PARKED,
    PVR_GPU_SERVICE_RECOVERING };
#define PVR_GPU_SERVICE_RECOVERY_STOP_US UINT64_C(300000)
#define PVR_GPU_SERVICE_RECOVERY_READY_US UINT64_C(1000000)
enum pvr_gpu_service_operation { PVR_GPU_SERVICE_STATUS, PVR_GPU_SERVICE_OPEN,
    PVR_GPU_SERVICE_CLOSE, PVR_GPU_SERVICE_COMPUTE, PVR_GPU_SERVICE_RENDER, PVR_GPU_SERVICE_RENDER_OUTPUT,
    PVR_GPU_SERVICE_COMPUTE_OUTPUT, PVR_GPU_SERVICE_COMPUTE_CANCEL, PVR_GPU_SERVICE_COMPUTE_INPUT,
    PVR_GPU_SERVICE_DRAW, PVR_GPU_SERVICE_TEXTURE, PVR_GPU_SERVICE_DISPOSE,
    PVR_GPU_SERVICE_PERFORMANCE, PVR_GPU_SERVICE_PARK, PVR_GPU_SERVICE_QUEUE_CREATE,
    PVR_GPU_SERVICE_RENDER_REPLAY, PVR_GPU_SERVICE_RENDER_OPEN,
    PVR_GPU_SERVICE_QUEUE_ATTACH, PVR_GPU_SERVICE_QUEUE_DESTROY
};
enum pvr_gpu_service_result { PVR_GPU_SERVICE_OK, PVR_GPU_SERVICE_INVALID,
    PVR_GPU_SERVICE_DENIED, PVR_GPU_SERVICE_BUSY, PVR_GPU_SERVICE_FAULT };
enum pvr_gpu_service_error { PVR_GPU_SERVICE_NO_ERROR, PVR_GPU_SERVICE_CLOCK,
    PVR_GPU_SERVICE_PREPARATION, PVR_GPU_SERVICE_ENABLE, PVR_GPU_SERVICE_START,
    PVR_GPU_SERVICE_CONTROL, PVR_GPU_SERVICE_STOP, PVR_GPU_SERVICE_INTERRUPT,
    PVR_GPU_SERVICE_FREE_LISTS, PVR_GPU_SERVICE_COMPUTATION, PVR_GPU_SERVICE_GRAPHICS };

/* Optional shared peripheral interrupt delivery. Both callbacks or neither.
 * mask issues a disable command and completes CPU writes; it returns 1 on
 * success. It must not wait for distributor propagation in interrupt context.
 * rearm returns 1 when enabled, 0 while a prior disable is still propagating,
 * and -1 on failure. Failure must leave delivery disabled or require immediate
 * platform recovery. Both callbacks run under FreeRTOS critical sections and
 * must be bounded, nonblocking, and safe at EL1t/EL1h on any service/IRQ core.
 * The platform configures the interrupt disabled before init, routes it to an
 * online core at an API-safe priority, and retains exclusive ownership.
 */
struct pvr_gpu_service_irq_ops {
    int (*mask)(void *);
    int (*rearm)(void *);
};

/* Optional bounded power sequencing in the privileged worker. Supply both
 * callbacks and leave enable NULL, or use the synchronous enable callback.
 * begin returns 1 after accepting the operation with the absolute OPEN deadline;
 * any other result is a retained failure. poll returns 0 while pending, 1 when
 * stopped-device power/reset/clock ownership is established, or -1 on failure.
 * The worker invokes one poll per advance and continues processing requests.
 * Each callback must be bounded and non-reentrant, use the common context/clock,
 * and retain partial resources on failure. No firmware register operation runs
 * until completion. After service failure no further power callback runs; only
 * independently verified recovery may discard or resume the backend state.
 */
struct pvr_gpu_service_enable_ops {
    int (*begin)(void *, uint64_t deadline);
    int (*poll)(void *);
};

/* Optional native free-list service. count=0 disables it. Configuration and
 * metadata are immutable to other callers after init. The manager owns metadata
 * writes and all admitted leases. Ops use the service's common context. Initial
 * construction precedes power/start; the OPEN deadline bounds every step.
 * operation_timeout_us separately bounds construction and admitted firmware work.
 * Protected GPU table/record mappings and linked-target recovery belong to the
 * platform. Reopen after STOPPED is refused until lease disposal is implemented.
 */
struct pvr_gpu_service_free_list_config {
    const struct pvr_free_list_config *lists;
    unsigned count, minimum_pages;
    uint64_t operation_timeout_us;
    struct pvr_free_list_ops ops;
    struct pvr_free_list_storage storage;
};

/* Private platform configuration, copied at init; pointed-to storage stays
 * pinned and exclusively owned throughout the service lifetime. No filesystem
 * or allocator is required: the platform reserves these exact buffers once.
 * Firmware/pages must remain immutable. Buffers must not alias backend state.
 * All operations use one context and monotonic microsecond clock. The selected
 * enable interface establishes stopped-device power/reset/clock ownership, including on reopen;
 * its selected rate must match state.gpu_clock_hz. It is bounded and returns
 * 1 on success. Failure can have side effects, so all resources are retained.
 * Queue callbacks address resources 0..4; start/control/stop callbacks address
 * these same allocations. Their individual cache/order contracts still apply.
 * The platform verifies firmware identity, physical identity, CPU/PA mapping,
 * reserved RAM, recovery, and physical isolation before board use.
 */
struct pvr_gpu_service_config {
    const void *firmware;
    size_t firmware_bytes;
    struct pvr_mips_buffer firmware_buffers[3];
    struct pvr_mips_buffer resources[PVR_FW_RESOURCE_COUNT];
    struct pvr_fw_state_config state;
    struct pvr_ccb_ops queue;
    struct pvr_gpu_start_ops start;
    struct pvr_gpu_control_ops control;
    struct pvr_gpu_stop_ops stop;
    int (*enable)(void *);
    void *context;
    struct pvr_gpu_service_irq_ops irq;
    /* Optional admitted job interrupt acknowledgement. Completes the MIPS
     * EVENT clear before the caller acquires timelines. Bounded, ISR-safe,
     * no allocation, translation walk or FreeRTOS task query. Supplied only
     * when native job rings and register mappings have passed admission. */
    int (*job_irq_ack)(void *);
    /* Same monotonic clock, without mutating the service's sampled clock. */
    int (*job_now)(void *,uint64_t *);
    /* Optional once-admitted MTS doorbell for job-only raw KCCB publication.
     * Same bounded completion and lifetime contract as job_irq_ack. */
    int (*job_kick)(void *);
#ifdef SUNSTONE_GPU_FAST_TIMING
    int (*job_probe_sample)(void *, struct gpu_queue_dispatch_probe *, unsigned after);
#endif
    struct pvr_gpu_service_enable_ops power;
#ifdef SUNSTONE_A733_OS
    /* Owner-only persisted platform wait, queried after transport unlock.
     * Zero leaves the existing provider retry policy in force. */
    uint64_t (*next_wait)(void *,uint64_t now);
#endif
    /* Optional bounded worker callback: acquire the firmware's executed
     * kernel-command count. When set, the health check is judged by that
     * count (pvr_gpu_control_count_executed), as upstream judges it; firmware
     * that writes no return word for the health command, as the open A733
     * firmware does, otherwise fails the check at its deadline. */
    int (*executed)(void *, uint32_t *);
    /* Nonzero: after the health check and before READY, invalidate the GPU
     * MMU caches with the catalogue-level MMU-cache command (pvr_gpu_flush.h)
     * and wait for it, as the references do before the first job
     * (pvr_job.c:806 and pvr_mmu.c:124-158; the vendor's
     * RGXPreKickCacheCommand). With executed set, the command is judged by
     * the executed count. */
    unsigned flush_mmu;
    /* Optional final owner action after STOPPED; 0 pending, 1 parked, -1 fault.
     * Called only by the worker under one fixed PARK deadline. Null: the service refuses PARK as an unknown operation. */
    int (*park)(void *,uint64_t);
    struct pvr_gpu_service_free_list_config free_lists;
    struct pvr_compute_service *compute; /* Optional fixed native numerical job. */
    /* Mandatory with compute. Bounded worker callback, returning exactly 1
     * only for freshly checked powered MC1 identity, capabilities and retained
     * lifecycle/token. No GPU access: observation occurs during power enable.
     * Called after enable before firmware start, and before each COMPUTE. */
    int (*compute_mode)(void *);
    /* Concrete native free-list/HWRT owner; published before compute and power. */
    struct a733_gpu_graphics_memory *graphics;
    struct pvr_render_service *render;
    /* Standalone lifecycle images only: the exclusive owner of child disposal
     * and reconstruction. NULL, as in every other image, refuses DISPOSE. */
    struct a733_gpu_disposal *disposal;
    /* Optional generic compute queue; excludes fixed compute and graphics. */
    struct pvr_compute_queue *compute_queue;
    struct pvr_fw_heap *compute_heap;
    struct a733_gpu_queue *queue_owner;
    /* Optional render path beside the compute queue (include/gpu_render.h),
     * on the device the queue's context opens. */
    struct a733_gpu_render *render_queue;
    /* Worker-only admission for recoverable queue timeout/reset. Return 1
     * with the current absolute session limit; retain all resources on refusal.
     * Recovery keeps the original stop and restart deadlines across polls. */
    int (*recovery_begin)(void *,uint64_t *session_limit);
#ifdef PVR_GPU_PERFORMANCE
    /* Concrete OS GPU performance owner, using a second pre-bound client. */
    struct pvr_gpu_clock_ops performance_clock;
    int (*performance_begin)(void *,enum a733_perf_action,uint32_t,uint64_t);
    int (*performance_poll)(void *,struct a733_perf_point *);
    uint32_t (*performance_rate)(void *);
    unsigned performance_client;
#endif
};
struct pvr_gpu_service_request {
    enum pvr_gpu_service_operation operation;
    uint64_t timeout_us; /* OPEN/CLOSE/COMPUTE use a bound; STATUS/OUTPUT/CANCEL require zero. */
};
struct pvr_gpu_service_reply {
    uint64_t ticket, epoch;
    enum pvr_gpu_service_result result;
    enum pvr_gpu_service_phase phase;
    enum pvr_gpu_service_error error;
    uint32_t owns_session, start_error, control_error, stop_error;
    uint32_t free_list_error, free_list_pending;
    uint32_t compute_phase, compute_error, compute_job_error;
    uint32_t compute_sequence, compute_word_count, compute_words[32];
    uint32_t compute_first_word, compute_total_words;
    uint32_t graphics_phase;
    uint32_t render_phase, render_error, render_checked;
    uint32_t render_first_pixel, render_pixel_count, render_pixels[64];
    uint32_t render_sequence;
    uint64_t texture_generation;
    uint32_t texture_received;
#ifdef PVR_GPU_PERFORMANCE
    uint32_t performance_status;
    struct a733_perf_point performance_point;
#endif
};
struct pvr_gpu_service_message {
    struct pvr_gpu_service_request request;
    uint64_t ticket, epoch;
    unsigned client;
    uint32_t render_first_pixel, compute_first_word, compute_sequence, render_sequence;
#ifdef PVR_GPU_PERFORMANCE
    uint64_t performance_limit;
    uint32_t performance_action, performance_value;
#endif
};
/* Scoped copied triangle upload. epoch must match the caller's OPEN reply.
 * The complete input is copied before enqueue; no caller pointer reaches the
 * worker. This compatibility entry submits only frame one. */
int pvr_gpu_service_draw(struct pvr_gpu_service *,uint64_t epoch,const void *vertices,
    size_t bytes,uint32_t count,uint64_t timeout_us,TickType_t wait,uint64_t *ticket);
/* Scoped copied texture operation. WRITE copies at most 64 KiB before enqueue.
 * READ publishes a copied slot; only its client may borrow it after collect,
 * and RELEASE is required after the consumer has stopped accessing it. */
int pvr_gpu_service_texture(struct pvr_gpu_service *,uint64_t epoch,
    const struct pvr_render_texture_request *,const void *data,uint64_t timeout_us,
    TickType_t wait,uint64_t *ticket);
int pvr_gpu_service_texture_output(struct pvr_gpu_service *,uint64_t ticket,
    const void **data,uint32_t *bytes);
/* After a collected PRESENT, describe the lent snapshot to its client. The
 * consumer stops reading it before sending RELEASE with that ticket. */
int pvr_gpu_service_texture_present(struct pvr_gpu_service *,uint64_t ticket,
    struct pvr_render_texture_frame *);
/* Accept another frame only after acquired previous completion and copied output.
 * Acceptance acknowledges replacement of previous_frame; refusal preserves it. */
int pvr_gpu_service_draw_next(struct pvr_gpu_service *,uint64_t epoch,uint32_t previous_frame,
    const void *vertices,size_t bytes,uint32_t count,uint64_t timeout_us,TickType_t wait,uint64_t *ticket);
/* Nonzero exact frame; unlike the legacy read, zero never selects a wildcard. */
int pvr_gpu_service_render_read_sequence(struct pvr_gpu_service *,uint32_t frame,uint32_t first_pixel,
    TickType_t wait,uint64_t *ticket);
struct pvr_gpu_service_client {
    TaskHandle_t task;
    uint64_t next_ticket, pending;
    QueueHandle_t replies;
    StaticQueue_t reply_state;
    uint8_t reply_storage[sizeof(struct pvr_gpu_service_reply)];
#ifdef SUNSTONE_A733_OS
    atomic_uint event_waiting;
    unsigned event_index, event_gave, deadline_registered;
#endif
};
/* Each registered caller holds at most one uncollected ticket. Two more
 * request entries carry the coalesced interrupt and compute-queue wakes. */
#define PVR_GPU_SERVICE_TABLE_BYTES(clients) \
    ((size_t)(clients) * sizeof(struct pvr_gpu_service_client) + \
     PVR_GPU_SERVICE_REQUESTS(clients) * sizeof(struct pvr_gpu_service_message))
/* A standalone image whose callers are fixed at link time. */
#define PVR_GPU_SERVICE_TABLE(name, count) \
    struct { struct pvr_gpu_service_client clients[count]; \
             uint8_t requests[PVR_GPU_SERVICE_REQUESTS(count) * sizeof(struct pvr_gpu_service_message)]; } name

/* Private static storage; visible for reservation without a heap. Only the
 * worker may access the controllers or backing after scheduler startup. */
struct pvr_gpu_service {
    struct pvr_gpu_service_config config;
    struct pvr_ccb queue;
    struct pvr_gpu_start start;
    struct pvr_gpu_control control;
    struct pvr_gpu_flush flush; /* With config.flush_mmu: the MMU-cache command before READY. */
    struct pvr_gpu_stop stop;
#ifdef PVR_GPU_PERFORMANCE
    struct {
        struct pvr_gpu_clock clock;
        uint64_t ticket, deadline, limit;
        unsigned client, action, value, stage;
        atomic_uint published;
    } performance;
#endif
    struct pvr_free_lists free_lists;
    struct pvr_gpu_events free_list_events;
    struct pvr_gpu_events statistics_events;
    int64_t statistics[PVR_GPU_SERVICE_STATISTICS];
    struct pvr_mips_boot boot;
    struct pvr_mips_object mappings[PVR_MIPS_MAX_OBJECTS];
    uint64_t epoch, deadline, last_now;
    uint64_t recovery_detected, recovery_stop_deadline, recovery_ready_deadline;
    unsigned recovery_stage, recovery_count, restart_pending;
    enum pvr_gpu_service_phase phase;
    enum pvr_gpu_service_error error;
    atomic_uint irq_lock;
    unsigned owner, initialized, closed_owner;
    unsigned render_only; /* This OPEN has no legacy compute context. */
    uint64_t closed_epoch;
    atomic_uint_fast64_t published_epoch;
#ifdef SUNSTONE_A733_OS
    atomic_uint_fast64_t event_sequence;
    atomic_uint event_phase;
    uint64_t event_wakes, deadline_wakes, idle_wakes, idle_wait_us;
#endif
    /* A returning OS owns this one-way request. The service worker drains
     * accepted work and uses the ordinary CLOSE/PARK sequence. Uncollected
     * completed outputs may be abandoned only after admission closes. */
    struct {
        atomic_uint state; /* 0 running, 1 requested, 2 stopped, 3 fault */
        uint64_t deadline;
        uint32_t abandoned;
    } quiesce;
    unsigned irq_masked, irq_fault, irq_wake_pending, irq_deferred;
    /* Fixed native render owner: context pair, HWRT pair, local/global lists. */
    struct pvr_ccb_token graphics_cleanup_tokens[6];
    uint32_t graphics_cleanup_address[6], graphics_cleanup_type[6], graphics_cleanup_status[6];
    unsigned graphics_cleanup_count, graphics_cleanup_index, graphics_events_retired;
    /* Worker pacing counters. Timed waits the worker began and those that
     * expired without a request or interrupt wake, in READY and in every other
     * phase. The longest run of bursts outside a job or render that ended with
     * CPU work left, in clock microseconds, and the number of such runs that
     * reached CPU_RUN_US and blocked for a tick. */
    uint32_t ready_timed_waits, lifecycle_timed_waits;
    uint32_t ready_wait_expiries, lifecycle_wait_expiries;
    uint32_t yield_running, yield_blocks;
    uint64_t yield_start, longest_yield_us;
    QueueHandle_t requests;
    StaticQueue_t request_state;
    struct pvr_gpu_service_client *clients;
    unsigned client_count;
    TaskHandle_t worker;
    StaticTask_t worker_state;
    StackType_t worker_stack[PVR_GPU_SERVICE_STACK_WORDS];
};
#ifdef SUNSTONE_A733_OS
/* Capture before testing a predicate. The wait arms the caller's notification
 * index, rechecks this sequence, then blocks until publication or expiry. */
uint64_t pvr_gpu_service_event_sequence(struct pvr_gpu_service *);
int pvr_gpu_service_wait_event(struct pvr_gpu_service *,uint64_t sequence,uint64_t deadline);
int pvr_gpu_service_deadline_register(struct pvr_gpu_service *);
/* Any task: advance the event sequence and wake waiting clients. Only the
 * worker writes the service phase, so this call never reads it. */
void pvr_gpu_service_notify_clients(struct pvr_gpu_service *);
/* The phase the worker last published with an event, never a phase newer
 * than that publication's sequence. */
unsigned pvr_gpu_service_event_phase(struct pvr_gpu_service *);
int pvr_gpu_service_close_ready(struct pvr_gpu_service *);
#endif

/* One instance. Zero storage once. Init/bind run at EL1 before the scheduler.
 * The SMP port must grant EL1t only through the internal worker hook below.
 * Client handles must remain live, never deleted/reused. Current shared
 * mappings enforce cooperative API ownership, not malicious-task isolation.
 * table is private storage of exactly PVR_GPU_SERVICE_TABLE_BYTES(n) bytes
 * for the n declared clients, retained until the service stops permanently.
 * Init validates allocation spans before changing buffers or invoking ops.
 */
int pvr_gpu_service_init(struct pvr_gpu_service *, const struct pvr_gpu_service_config *,
                         UBaseType_t priority, UBaseType_t affinity, void *table, size_t bytes);
int pvr_gpu_service_bind(struct pvr_gpu_service *, unsigned slot, TaskHandle_t);
/* One supervisor caller; nonblocking. The absolute deadline is immutable
 * after the first request. Returns the acquired quiesce state above. */
unsigned pvr_gpu_service_quiesce(struct pvr_gpu_service *,uint64_t deadline);
#ifdef PVR_GPU_PERFORMANCE
/* One deferred completion reply per action, collected through the existing
 * finite API. Absolute deadlines are copied, never restarted by the worker. */
int pvr_gpu_service_performance(struct pvr_gpu_service *,enum a733_perf_action,uint32_t,
    uint64_t deadline,uint64_t limit,uint64_t *ticket);
unsigned pvr_gpu_service_performance_state(const struct pvr_gpu_service *);
#endif

/* Task-only copied requests/replies, one pending ticket per registered caller.
 * Finite waits only. Refusal/timeout preserves outputs; collect timeout retains
 * the pending ticket. A queued OPEN/CLOSE reply reports acceptance, not device
 * readiness or shutdown. STATUS reports progress without driving it.
 * OPEN claims an unowned COLD/STOPPED device. Its deadline covers preparation,
 * startup and health. Only the owner may CLOSE a READY device. Shutdown closes
 * admission immediately; STOPPED releases ownership only after isolation.
 * Failure retains ownership, diagnostics and all resources; no further backend
 * callback or automatic restart occurs. Reopening after successful stop uses a
 * fresh epoch and prepares all backing again when free lists are disabled.
 * With native graphics, CLOSE drains retained firmware actions, cleans contexts,
 * target data and free lists, then stops; all leases remain held. Reopen returns BUSY
 * until explicit resource disposal exists. Optional COMPUTE repeatedly admits the fixed
 * numerical workload after acquired completion for the READY owner; its reply reports acceptance. STATUS
 * includes compute progress. COMPUTE_OUTPUT copies acquired results with sequence
 * identity after completion. COMPUTE_CANCEL closes admission and faults/retains
 * the session; its acknowledgment does not establish hardware cancellation. CLOSE refuses pending compute and retains backing
 * after firmware cleanup and isolation; reopen remains BUSY until mapping/lease disposal.
 * Configured graphics and compute publication are part of OPEN and precede
 * power enable. Graphics preparation is not a rendering/completion claim.
 */
int pvr_gpu_service_compute_input_epoch(struct pvr_gpu_service *,uint64_t,uint32_t,
    const void *,size_t,uint64_t,TickType_t,uint64_t *);
int pvr_gpu_service_compute_read_epoch(struct pvr_gpu_service *,uint64_t,uint32_t,uint32_t,TickType_t,uint64_t *);
int pvr_gpu_service_render_read_epoch(struct pvr_gpu_service *,uint64_t,uint32_t,uint32_t,TickType_t,uint64_t *);
/* Explicit epoch variants are mandatory for consumers that reopen a disposed
 * instance. Legacy wrappers snapshot the currently published epoch. Every
 * queued mutation/output operation is checked again at worker consumption. */
int pvr_gpu_service_send_epoch(struct pvr_gpu_service *,uint64_t epoch,
    const struct pvr_gpu_service_request *,TickType_t,uint64_t *);
int pvr_gpu_service_send(struct pvr_gpu_service *, const struct pvr_gpu_service_request *,
                         TickType_t wait, uint64_t *ticket);
int pvr_gpu_service_collect(struct pvr_gpu_service *, uint64_t ticket,
                            struct pvr_gpu_service_reply *, TickType_t wait);
/* Only the dispatcher for the configured interrupt may call this at an
 * API-safe priority. Masking and notification precede the dispatcher's EOI.
 * Return 0 requires platform recovery if delivery cannot remain disabled.
 * The caller supplies a pdFALSE-initialized wake flag, performs the port's
 * yield-from-ISR operation, and owns GIC acknowledge/end-of-interrupt.
 * Queue saturation is safe: an existing request already wakes the worker.
 */
int pvr_gpu_service_interrupt(struct pvr_gpu_service *, BaseType_t *woken);
/* Per-GPU interrupt synchronization. Serializes task-side mask/rearm,
 * service_ack and fast-path seal against the lock-light ISR path. */
void pvr_gpu_service_irq_lock(struct pvr_gpu_service *);
void pvr_gpu_service_irq_unlock(struct pvr_gpu_service *);
BaseType_t pvr_gpu_service_task_privileged(TaskFunction_t, void *);
/* Worker-only shared monotonic clock for components composed into the service.
 * Returns 1 with a sample no older than any earlier component sample. A failed
 * service, a callback failure or a backward clock returns 0 without recording. */
int pvr_gpu_service_now(struct pvr_gpu_service *, uint64_t *now);
/* Queue one copied 64-pixel output slice for the current session owner, using
 * the same send/collect ticket lifetime. Requires completed verified render.
 * first_pixel is a multiple of 64 below 4096. Reply owns its copied pixels;
 * device backing remains retained. No application pointer reaches the worker. */
int pvr_gpu_service_render_read(struct pvr_gpu_service *, uint32_t first_pixel,
    TickType_t wait, uint64_t *ticket);
/* Copied owner-only output slice; at most 32 words, after acquired completion. */
int pvr_gpu_service_compute_read(struct pvr_gpu_service *,uint32_t first_word,
    TickType_t wait,uint64_t *ticket);
/* Copy a complete same-shape input before queue acceptance. Only one staged
 * request exists per compute component. Caller may reuse input after return.
 * A successful enqueue returns a normal ticket; reply reports worker admission.
 * sequence names the acquired result being replaced; no wrap is supported. */
int pvr_gpu_service_compute_input(struct pvr_gpu_service *, uint32_t sequence,
    const void *input, size_t bytes, uint64_t timeout_us, TickType_t wait, uint64_t *ticket);
/* Exact sequence read; stale requests never copy a newer result. */
int pvr_gpu_service_compute_read_sequence(struct pvr_gpu_service *, uint32_t sequence,
    uint32_t first_word, TickType_t wait, uint64_t *ticket);
/* Worker, READY: one step of a catalogue-level MMU-cache flush after a GPU
 * address space was built or changed; begin starts it. Returns -1 on fault,
 * 0 while pending and 1 when complete. */
int pvr_gpu_service_mmu_flush(struct pvr_gpu_service *, int begin, uint64_t deadline);
/* Internal core-service hooks shared by workload adapters (pvr_compute_service.c,
 * pvr_render_service.c). */
struct pvr_gpu_service_client *pvr_gpu_service_caller(struct pvr_gpu_service *, unsigned *slot);
uint64_t pvr_gpu_service_epoch(const struct pvr_gpu_service *);
int pvr_gpu_service_enqueue(struct pvr_gpu_service *, struct pvr_gpu_service_client *,
    struct pvr_gpu_service_message *, TickType_t wait, uint64_t *ticket);
int pvr_gpu_service_deadline(struct pvr_gpu_service *, uint64_t duration);
void pvr_gpu_service_fault(struct pvr_gpu_service *, enum pvr_gpu_service_error);
enum pvr_gpu_service_result pvr_compute_service_exec_op(struct pvr_gpu_service *,
    const struct pvr_gpu_service_message *);
void pvr_compute_service_fill_reply(struct pvr_gpu_service *,
    const struct pvr_gpu_service_message *, struct pvr_gpu_service_reply *);
enum pvr_gpu_service_result pvr_render_service_exec_op(struct pvr_gpu_service *,
    const struct pvr_gpu_service_message *);
void pvr_render_service_fill_reply(struct pvr_gpu_service *,
    const struct pvr_gpu_service_message *, struct pvr_gpu_service_reply *);
#endif
