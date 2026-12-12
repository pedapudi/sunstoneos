#include "sunstone_stack_callbacks.h"
#include "pvr_gpu_service.h"
#include "sunstone_task_stack.h"
#include "pvr_internal.h"
#include "pvr_gpu_crumb.h"
#include "a733_range.h"
#include "pvr_compute_service.h"
#include "pvr_compute_queue.h"
#include "pvr_fw_heap.h"
#include "a733_gpu_queue.h"
#include "a733_gpu_render.h"
#include "a733_gpu_backend.h"
#include "a733_gpu_graphics_memory.h"
#include "sunstone_latency.h"
#ifdef SUNSTONE_GPU_LIFECYCLE
#include "a733_gpu_disposal.h"
#endif
#include <string.h>

/* Images without the compute queue leave these references uncalled. */
#pragma weak pvr_fw_heap_reset_stopped
#pragma weak a733_gpu_queue_release_live
#pragma weak a733_gpu_queue_free_live
#pragma weak pvr_compute_queue_create
#pragma weak pvr_compute_queue_attach_begin
#pragma weak pvr_compute_queue_destroy_begin
#pragma weak pvr_compute_queue_attach_poll
#pragma weak pvr_compute_queue_attach_abort
#pragma weak pvr_compute_queue_objects
#pragma weak pvr_compute_queue_prepare
#pragma weak pvr_compute_queue_publish
#pragma weak pvr_compute_queue_poll
#pragma weak pvr_compute_queue_event
#pragma weak pvr_compute_queue_abort
#pragma weak pvr_compute_queue_close
#pragma weak pvr_compute_queue_clients_idle
#pragma weak pvr_compute_queue_clients_closed
#pragma weak pvr_compute_queue_quiesce
#pragma weak pvr_compute_queue_deadline
#pragma weak pvr_compute_queue_submitting
#pragma weak pvr_compute_queue_progress
#pragma weak pvr_compute_queue_hold
#pragma weak pvr_compute_queue_release
#pragma weak pvr_compute_queue_reopen
#pragma weak pvr_compute_queue_wake
#pragma weak pvr_compute_queue_recovered
#pragma weak a733_gpu_backend_stopped
#pragma weak a733_gpu_render_reset_stopped
#pragma weak a733_gpu_render_begin
#pragma weak a733_gpu_render_poll
#pragma weak a733_gpu_render_event
#pragma weak a733_gpu_render_objects_live
#pragma weak a733_gpu_render_active
#pragma weak a733_gpu_render_busy
#pragma weak a733_gpu_render_wake
#pragma weak a733_gpu_render_abort
#pragma weak a733_gpu_render_interrupt
#pragma weak pvr_compute_fast_snapshot
#pragma weak pvr_compute_queue_read_leave
#pragma weak pvr_compute_fast_snapshot_locked
#pragma weak pvr_compute_fast_notify_completed
#pragma weak pvr_compute_fast_lock
#pragma weak pvr_compute_fast_unlock
#pragma weak pvr_compute_fast_seal
#pragma weak pvr_compute_fast_poll
#pragma weak pvr_compute_service_exec_op
#pragma weak pvr_compute_service_fill_reply
#pragma weak pvr_render_service_exec_op
#pragma weak pvr_render_service_fill_reply
static struct pvr_gpu_service *instance;
static unsigned creating_worker;
/* A bound compute queue supplies client registration and transport locks.
 * Its device objects exist only after QUEUE_CREATE. */
static struct pvr_compute_queue *compute_context(const struct pvr_gpu_service *s)
{
    return s->render_only ? NULL : s->config.compute_queue;
}
static int attaching_compute_context(const struct pvr_gpu_service *s)
{
    const struct pvr_compute_queue *q = compute_context(s);
    return q && pvr_compute_queue_attaching(q);
}
static void worker(void *);
static BaseType_t request_send(struct pvr_gpu_service *s,const struct pvr_gpu_service_message *m,TickType_t wait)
{
    BaseType_t result=xQueueSend(s->requests,m,wait);
#ifdef SUNSTONE_A733_OS
    if(result==pdTRUE)xTaskNotifyGive(s->worker);
#endif
    return result;
}
#if defined(__aarch64__) || defined(__arm__)
#define PVR_CPU_PAUSE() __asm__ volatile("yield" ::: "memory")
#else
#define PVR_CPU_PAUSE() __asm__ volatile("" ::: "memory")
#endif
/* Task-side GPU IRQ lock: masks local IRQs via taskENTER_CRITICAL (safe from
 * EL0, EL1 and host/Unicorn models) then acquires the per-GPU atomic lock.
 * Lock order is strictly global-critical -> irq_lock; the ISR only takes
 * irq_lock (never calling FreeRTOS APIs while holding it), so no cycle exists. */
void pvr_gpu_service_irq_lock(struct pvr_gpu_service *s)
{
    taskENTER_CRITICAL();
    while (atomic_exchange_explicit(&s->irq_lock,1,memory_order_acquire))
        PVR_CPU_PAUSE();
}
void pvr_gpu_service_irq_unlock(struct pvr_gpu_service *s)
{
    atomic_store_explicit(&s->irq_lock,0,memory_order_release);
    taskEXIT_CRITICAL();
}
static UBaseType_t irq_lock_from_isr(struct pvr_gpu_service *s)
{
    UBaseType_t saved=portSET_INTERRUPT_MASK_FROM_ISR();
    while (atomic_exchange_explicit(&s->irq_lock,1,memory_order_acquire))
        PVR_CPU_PAUSE();
    return saved;
}
static void irq_unlock_from_isr(struct pvr_gpu_service *s,UBaseType_t saved)
{
    atomic_store_explicit(&s->irq_lock,0,memory_order_release);
    portCLEAR_INTERRUPT_MASK_FROM_ISR(saved);
}
#ifdef SUNSTONE_A733_OS
/* The caller holds the critical section. */
static void deliver_waiting_clients(struct pvr_gpu_service *s)
{
    for(unsigned i=0;i<s->client_count;++i){
        struct pvr_gpu_service_client *c=&s->clients[i];
        if(atomic_load_explicit(&c->event_waiting,memory_order_relaxed)){
            c->event_gave=1;
            xTaskNotifyGiveIndexed(c->task,c->event_index);
        }
    }
}
void pvr_gpu_service_notify_clients(struct pvr_gpu_service *s)
{
    /* Dekker-ordered against wait_event: bump sequence before checking
     * event_waiting so zero-waiter fast collects never take the SMP lock. */
    atomic_fetch_add_explicit(&s->event_sequence,1,memory_order_seq_cst);
    unsigned waiting=0;
    for(unsigned i=0;i<s->client_count;++i)
        waiting|=atomic_load_explicit(&s->clients[i].event_waiting,memory_order_seq_cst);
    if(waiting){
        taskENTER_CRITICAL();
        deliver_waiting_clients(s);
        taskEXIT_CRITICAL();
    }
}
/* Worker only: s->phase is the worker's own field. The release store of the
 * phase precedes the sequence increment, so a client that observes the new
 * sequence with an acquire load also observes this phase or a later one. */
static void publish_phase(struct pvr_gpu_service *s)
{
    atomic_store_explicit(&s->event_phase,s->phase,memory_order_release);
    pvr_gpu_service_notify_clients(s);
}
unsigned pvr_gpu_service_event_phase(struct pvr_gpu_service *s)
{return atomic_load_explicit(&s->event_phase,memory_order_acquire);}
uint64_t pvr_gpu_service_event_sequence(struct pvr_gpu_service *s)
{return atomic_load_explicit(&s->event_sequence,memory_order_acquire);}
#endif
BaseType_t pvr_gpu_service_task_privileged(TaskFunction_t entry, void *argument)
{ return creating_worker && entry == worker && argument == instance ? pdTRUE : pdFALSE; }

static const struct pvr_mips_buffer *buffer(const struct pvr_gpu_service_config *c, unsigned i)
{ return i < 3 ? &c->firmware_buffers[i] : &c->resources[i - 3]; }
static int disjoint(const void *a, size_t an, const void *b, size_t bn)
{ return a733_extents_disjoint_prechecked((uintptr_t)a, an, (uintptr_t)b, bn); }
static int free_list_allocations(struct pvr_gpu_service *s, const struct pvr_gpu_service_config *c,
                                 const void *table, size_t table_bytes)
{
    const struct pvr_gpu_service_free_list_config *f = &c->free_lists;
    if (!f->count) return 1;
    if (!f->minimum_pages ||
        !f->operation_timeout_us || f->operation_timeout_us > INT64_MAX ||
        !f->ops.allocate || !f->ops.publish_page || !f->ops.read || !f->ops.write ||
        !f->ops.publish || !f->ops.recover_targets ||
        (uintptr_t)f->lists % _Alignof(struct pvr_free_list_config) ||
        !a733_span_excl_nonempty(f->lists, f->count * sizeof(*f->lists))) return 0;
    for (size_t i = 0; i < (size_t)f->count + 3; ++i) {
        struct pvr_free_list_span v = pvr_free_list_metadata(f->lists, f->count, f->storage, i);
        const void *ptr = v.cpu;
        size_t bytes = v.bytes;
        if ((i >= 3 && f->lists[i-3].maximum_pages > PVR_PM_MAX_FREELIST_PAGES) ||
            !a733_span_excl_nonempty(ptr, bytes) || !disjoint(ptr, bytes, s, sizeof(*s)) ||
            !disjoint(ptr, bytes, table, table_bytes) || !disjoint(ptr, bytes, c, sizeof(*c)) ||
            !disjoint(ptr, bytes, c->firmware, c->firmware_bytes)) return 0;
        for (size_t j = 0; j < i; ++j) {
            struct pvr_free_list_span prev = pvr_free_list_metadata(f->lists, f->count, f->storage, j);
            if (!disjoint(ptr, bytes, prev.cpu, prev.bytes)) return 0;
        }
        for (unsigned j = 0; j < 3 + PVR_FW_RESOURCE_COUNT; ++j) {
            const struct pvr_mips_buffer *b = buffer(c, j);
            if (!disjoint(ptr, bytes, b->storage.cpu, b->storage.bytes) ||
                !disjoint(ptr, bytes, b->pages, b->page_count * 8)) return 0;
        }
    }
    return 1;
}
static int allocations(struct pvr_gpu_service *s, const struct pvr_gpu_service_config *c,
                       const void *table, size_t table_bytes)
{
    struct pvr_fw_plan plan;
    if (!a733_span_excl_nonempty(s, sizeof(*s)) || !a733_span_excl_nonempty(c, sizeof(*c)) ||
        !disjoint(s, sizeof(*s), c, sizeof(*c)) || !a733_span_excl_nonempty(c->firmware, c->firmware_bytes) ||
        !disjoint(s, sizeof(*s), c->firmware, c->firmware_bytes) ||
        !disjoint(table, table_bytes, c, sizeof(*c)) || !disjoint(table, table_bytes, s, sizeof(*s)) ||
        !disjoint(table, table_bytes, c->firmware, c->firmware_bytes) ||
        !pvr_fw_requirements(c->firmware, c->firmware_bytes, PVR_FW_A733_BVNC, &plan) ||
        c->state.bvnc != PVR_FW_A733_BVNC || !c->state.gpu_clock_hz ||
        c->state.clusters != 1 || c->state.slc_kilobytes != 16) return 0;
    for (unsigned i = 0; i < 3 + PVR_FW_RESOURCE_COUNT; ++i) {
        const struct pvr_mips_buffer *b = buffer(c, i);
        size_t expected = i < 2 ? plan.allocation_bytes[i] : i == 2 ? PVR_MIPS_TABLE_BYTES :
            pvr_fw_state_layout((enum pvr_fw_resource)(i - 3))->allocation_bytes;
        if (b->storage.bytes != expected || b->page_count != expected / PVR_MIPS_PAGE_BYTES ||
            !a733_span_excl_nonempty(b->storage.cpu, expected) ||
            !a733_span_excl_nonempty(b->pages, b->page_count * 8) ||
            !disjoint(table, table_bytes, b->pages, b->page_count * 8) ||
            !disjoint(table, table_bytes, b->storage.cpu, expected) ||
            !disjoint(s, sizeof(*s), b->pages, b->page_count * 8) ||
            !disjoint(b->storage.cpu, expected, s, sizeof(*s)) ||
            !disjoint(b->storage.cpu, expected, c, sizeof(*c)) ||
            !disjoint(b->storage.cpu, expected, c->firmware, c->firmware_bytes)) return 0;
        for (unsigned j = 0; j < 3 + PVR_FW_RESOURCE_COUNT; ++j) {
            const struct pvr_mips_buffer *a = buffer(c, j);
            if (a->page_count > PVR_FW_MAX_ALLOCATION / PVR_MIPS_PAGE_BYTES ||
                !a733_span_excl_nonempty(a->pages, a->page_count * 8) ||
                !disjoint(b->storage.cpu, expected, a->pages, a->page_count * 8)) return 0;
            if (j < i && !disjoint(b->storage.cpu, expected, a->storage.cpu, a->storage.bytes)) return 0;
        }
        for (unsigned p = 0; p < b->page_count; ++p) {
            uint64_t pa = b->pages[p];
            if (!pvr_phys_page36_valid(pa)) return 0;
            for (unsigned j = 0; j <= i; ++j) {
                const struct pvr_mips_buffer *a = buffer(c, j);
                unsigned count = j == i ? p : a->page_count;
                for (unsigned q = 0; q < count; ++q) if (a->pages[q] == pa) return 0;
            }
        }
    }
    if (c->compute && (c->compute->service != s || c->compute->phase != PVR_COMPUTE_SERVICE_BOUND)) return 0;
    if (c->render && (!c->graphics || c->render != &c->graphics->submission)) return 0;
    if (c->compute_queue && (c->compute || c->graphics || c->free_lists.count ||
        c->compute_queue->service != s || c->compute_queue->phase != PVR_COMPUTE_QUEUE_BOUND)) return 0;
    if (c->render_queue && (!c->compute_queue || c->render_queue->service != s)) return 0;
    if (c->graphics && !a733_gpu_graphics_memory_validate(c->graphics, c, s)) return 0;
    return free_list_allocations(s, c, table, table_bytes);
}
/* Interrupt state is shared with an ISR that may run on another core.
 * The per-GPU IRQ lock masks local API-safe interrupts and serializes ISR,
 * mask/rearm, service_ack, and fast-path seal without taking global SMP locks. */
static int interrupt_mask(struct pvr_gpu_service *s)
{
    if (!s->config.irq.mask) return 1;
    pvr_gpu_service_irq_lock(s);
    if (!s->irq_masked && !s->irq_fault) {
        s->irq_masked = 1;
        if (!SS_STACK_CALL(pvr_gpu_service_irq_ops.mask, s->config.irq.mask)(s->config.context)) s->irq_fault = 1;
    }
    int ok = !s->irq_fault;
    pvr_gpu_service_irq_unlock(s);
    return ok;
}
static int interrupt_rearm(struct pvr_gpu_service *s)
{
    if (!s->config.irq.rearm) return 1;
    pvr_gpu_service_irq_lock(s);
    if (s->irq_masked && !s->irq_fault) {
        int result = SS_STACK_CALL(pvr_gpu_service_irq_ops.rearm, s->config.irq.rearm)(s->config.context);
        if (result < 0) s->irq_fault = 1;
        else if (result == 1) { s->irq_masked = 0; s->irq_deferred = 0; }
        else if (result != 0 || ++s->irq_deferred >= PVR_GPU_SERVICE_IRQ_REARM_ATTEMPTS) s->irq_fault = 1;
    }
    int ok = !s->irq_fault;
    pvr_gpu_service_irq_unlock(s);
    return ok;
}
static int snapshot_contexts(struct pvr_compute_queue *q, int has_children, uint64_t irq_counter)
{
    int healthy = 1;
    for (; q; q = has_children ? pvr_compute_queue_next(q) : NULL) {
#ifdef SUNSTONE_GPU_FAST_TIMING
        (void)pvr_compute_fast_snapshot_locked(q, irq_counter);
#else
        (void)irq_counter;
        (void)pvr_compute_fast_snapshot_locked(q);
#endif
        if (atomic_load_explicit(&q->fast.irq_error, memory_order_acquire)) healthy = 0;
    }
    return healthy;
}

static void notify_contexts(struct pvr_compute_queue *q, int has_children, BaseType_t *woken)
{
    for (; q; q = has_children ? pvr_compute_queue_next(q) : NULL) {
        if (!atomic_load_explicit(&q->fast.enabled, memory_order_acquire) ||
            atomic_load_explicit(&q->fast.irq_error, memory_order_acquire)) continue;
        const uint32_t completed = atomic_load_explicit(&q->fast.completed, memory_order_acquire);
        if (completed) pvr_compute_fast_notify_completed(q, completed, woken);
    }
}

int pvr_gpu_service_interrupt(struct pvr_gpu_service *s, BaseType_t *woken)
{
#ifdef SUNSTONE_GPU_FAST_TIMING
    uint64_t irq_counter;
    __asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(irq_counter) :: "memory");
#endif
    if (!s || s != instance || !s->initialized || !s->config.irq.mask || !woken) return 0;
    SS_LATENCY_EVENT_BEGIN(SS_LAT_GPU);
    /* A replay's completion is acquired by the worker: while one runs, the
     * interrupt takes the event path, wakes it and stamps its arrival. The
     * worker alone writes the replay state, outside this lock, so the read
     * needs no lock: it stores RUNNING (release) before the replay's first
     * command, and the DSB before every kernel-queue doorbell makes that
     * store visible before any interrupt the command causes. It stores DONE
     * only after the last of those commands returned. An interrupt that
     * reads RUNNING as the replay ends only costs a worker step. */
    struct a733_gpu_render *render=s->config.render_queue;
    const int rendering=render && a733_gpu_render_active(render);
    if (rendering) a733_gpu_render_interrupt(render);
    UBaseType_t saved = irq_lock_from_isr(s);
    struct pvr_compute_queue *q=s->config.compute_queue;
    int snapped=0, has_children=0;
    if (q && s->config.job_irq_ack && !s->irq_masked && !s->irq_fault &&
        atomic_load_explicit(&q->fast.enabled,memory_order_acquire)) {
        if (!SS_STACK_CALL(pvr_gpu_service_config.job_irq_ack, s->config.job_irq_ack)(s->config.context)) s->irq_fault=1;
        else {
            snapped=1;
            has_children=pvr_compute_queue_next(q)!=NULL;
            if (has_children) pvr_compute_queue_read_enter(q);
#ifdef SUNSTONE_GPU_FAST_TIMING
            const int healthy=snapshot_contexts(q,has_children,irq_counter);
#else
            const int healthy=snapshot_contexts(q,has_children,0);
#endif
            /* Event queue work belongs to the service. A job-only interrupt
             * leaves delivery enabled and never traverses that task. */
            const volatile uint32_t *events=s->config.resources[PVR_FW_EVENT_CONTROL].storage.cpu;
            if (healthy && events[0]==events[32] &&
                !rendering && !attaching_compute_context(s)) {
                irq_unlock_from_isr(s,saved);
                notify_contexts(q,has_children,woken);
                if (has_children) pvr_compute_queue_read_leave(q,woken);
                return 1;
            }
        }
    }
    if (!s->irq_masked && !s->irq_fault) {
        s->irq_masked = 1;
        if (!SS_STACK_CALL(pvr_gpu_service_irq_ops.mask, s->config.irq.mask)(s->config.context)) s->irq_fault = 1;
    }
    int send_wake = !s->irq_wake_pending;
    if (send_wake) s->irq_wake_pending = 1;
    int ok = !s->irq_fault;
    irq_unlock_from_isr(s, saved);
    if (snapped) notify_contexts(q,has_children,woken);
    if (has_children) pvr_compute_queue_read_leave(q,woken);
    if (send_wake) {
        const struct pvr_gpu_service_message wake = {.client = PVR_GPU_SERVICE_NO_CLIENT};
        if (xQueueSendFromISR(s->requests, &wake, woken) != pdTRUE) {
            UBaseType_t again = irq_lock_from_isr(s);
            s->irq_wake_pending = 0;
            irq_unlock_from_isr(s, again);
        }
#ifdef SUNSTONE_A733_OS
        else vTaskNotifyGiveFromISR(s->worker,woken);
#endif
    }
    return ok;
}
static int service_ack(void *context,uint32_t offset,uint32_t value)
{
    struct pvr_gpu_service *s=instance;
    if (!s || context!=s->config.context) return 0;
    pvr_gpu_service_irq_lock(s);
    int ok=SS_STACK_CALL(pvr_gpu_service_config.control.write32, s->config.control.write32)(context,offset,value);
    /* An ACK by control must acquire timelines too; otherwise it could clear
     * a completion arriving while job interrupts are masked for event work. */
    struct pvr_compute_queue *q=s->config.compute_queue;
    const int snapped = ok && q && s->config.job_irq_ack;
    if (snapped) (void)snapshot_contexts(q,1,0);
    pvr_gpu_service_irq_unlock(s);
    if (snapped) notify_contexts(q,1,NULL);
    return ok;
}
#ifdef PVR_GPU_PERFORMANCE
static int performance_reply(struct pvr_gpu_service *s, enum a733_perf_status status,
    struct a733_perf_point point)
{
    struct pvr_gpu_service_reply reply={.ticket=s->performance.ticket,.epoch=s->epoch,
        .result=status==A733_PERF_FAILED ? PVR_GPU_SERVICE_FAULT : PVR_GPU_SERVICE_OK,
        .phase=s->phase,.error=s->error,.performance_status=status,.performance_point=point};
    unsigned client=s->performance.client;
    /* Retire before publication: a failed send may enter fail(), which also
     * completes accepted performance work. The worker owns these fields. */
    s->performance.ticket=0;s->performance.stage=0;
    return xQueueSend(s->clients[client].replies,&reply,0)==pdTRUE;
}
#endif
/* Every failure site records itself: the first failure of the service, its
 * controller or its backend fills the breadcrumb record (pvr_gpu_crumb.h,
 * unit SERVICE), and the EL1 vector keeps the first. */
#define fail(s, error) fail_at((s), (error), __LINE__, PVR_GPU_CRUMB_HERE())
static void fail_at(struct pvr_gpu_service *s, enum pvr_gpu_service_error error,
                    unsigned line, const void *here)
{
    if (s->phase != PVR_GPU_SERVICE_FAILED)
        pvr_gpu_crumb_fail(PVR_GPU_CRUMB_SERVICE, error, line,
            ((uint32_t)s->phase & 0xffu) << 24 | (pvr_gpu_control_steps(&s->control) & 0xffu) << 16 |
            (s->start.index & 0xffffu), here);
#ifdef PVR_GPU_PERFORMANCE
    if(s->config.performance_begin)
        atomic_store_explicit(&s->performance.published,PVR_GPU_PERF_OWNER|PVR_GPU_PERF_FAILED,memory_order_release);
#endif
    if (!interrupt_mask(s)) error = PVR_GPU_SERVICE_INTERRUPT;
    s->phase = PVR_GPU_SERVICE_FAILED; s->error = error;
    if (s->config.compute) pvr_compute_service_abort(s->config.compute, PVR_COMPUTE_SERVICE_LIFECYCLE);
    if (s->config.compute_queue) {
        if (pvr_compute_queue_attach_abort) pvr_compute_queue_attach_abort(s->config.compute_queue);
        for (struct pvr_compute_queue *q = s->config.compute_queue; q; q = pvr_compute_queue_next(q))
            pvr_compute_queue_abort(q);
    }
    if (s->config.render_queue) a733_gpu_render_abort(s->config.render_queue);
    if (s->config.graphics) a733_gpu_graphics_memory_abort(s->config.graphics);
    (void)pvr_gpu_start_cancel(&s->start);
    (void)pvr_gpu_control_abort(&s->control);
    (void)pvr_ccb_abort(&s->queue);
#ifdef PVR_GPU_PERFORMANCE
    /* A fault before performance_step must still release its client's wait.
     * The reply reports failure; device ownership remains retained. */
    if(s->performance.ticket)
        (void)performance_reply(s,A733_PERF_FAILED,(struct a733_perf_point){0});
#endif
}
/* The worker owns one monotonic clock. Startup, control, shutdown, the queue
 * users, free lists, compute and render all sample time through it, so
 * last_now is the latest sample of any component. A backward sample faults
 * here before the caller performs I/O. */
static int sample(struct pvr_gpu_service *s, uint64_t *now)
{
    if (s->phase == PVR_GPU_SERVICE_FAILED || SS_STACK_CALL(pvr_gpu_service_config.start.now, s->config.start.now)(s->config.context, now) != 1 ||
        *now < s->last_now) return 0;
    s->last_now = *now; return 1;
}
int pvr_gpu_service_now(struct pvr_gpu_service *s, uint64_t *now)
{ return s && s == instance && s->initialized && now && sample(s, now); }
static int service_clock(void *ctx, uint64_t *now)
{
    struct pvr_gpu_service *s = instance;
    return s && ctx == s->config.context && sample(s, now);
}
/* UPDATE_STATS reports a signed change to one firmware counter. The firmware
 * names process zero because no context carries a process identity. */
static int statistics(void *ctx, const struct pvr_gpu_event *e,
                      const struct pvr_gpu_event_resource *const *targets, unsigned count)
{
    struct pvr_gpu_service *s = ctx;
    if (s != instance || e->kind != PVR_GPU_EVENT_STATS || count != 1 ||
        targets[0]->kind != PVR_GPU_RESOURCE_PROCESS || !e->data.stats.statistic ||
        e->data.stats.statistic > PVR_GPU_SERVICE_STATISTICS) return 0;
    int64_t *value = &s->statistics[e->data.stats.statistic - 1];
    int32_t change = e->data.stats.adjustment;
    if ((change > 0 && *value > INT64_MAX - change) || (change < 0 && *value < INT64_MIN - change)) return 0;
    *value += change; return 1;
}
static int service_event(void *ctx, const unsigned char command[PVR_CCB_COMMAND_BYTES])
{
    struct pvr_gpu_service *s = instance;
    if (!s || ctx != s->config.context || s->phase == PVR_GPU_SERVICE_FAILED) return 0;
    uint32_t kind = pvr_get32(command);
    /* pvr_ccb.c:138–144 handles REQUEST_GPU_RESTART independently from
     * notifications about an individual context (pvr_rogue_fwif.h:1382–1394). */
    if (kind == (PVR_CCB_MAGIC | 109u) && s->config.recovery_begin && s->config.compute_queue) {
        s->restart_pending = 1;
        return 1;
    }
    /* A replay target's events: growth of its free lists (pvr_free_list.c)
     * and resets of its context, before the compute paths see them. */
    int handled = 0;
    if (s->config.render_queue && (kind == (PVR_CCB_MAGIC | 103u) || kind == (PVR_CCB_MAGIC | 105u))) {
        int event = a733_gpu_render_event(s->config.render_queue, command);
        if (event == A733_GPU_RENDER_RESET) s->restart_pending = 1;
        handled = event != A733_GPU_RENDER_FOREIGN;
    }
    if (s->config.compute && !pvr_compute_service_event(s->config.compute, command)) return 0;
    for (struct pvr_compute_queue *q = compute_context(s); q; q = pvr_compute_queue_next(q)) {
        if (q->retired) continue;
        const int result = pvr_compute_queue_event(q, command);
        if (!result) return 0;
        handled |= result == 2;
    }
    /* A decoded reset can name a context already retired by this service. */
    if (handled || (kind == (PVR_CCB_MAGIC | 105u) && compute_context(s))) return 1;
    if (kind == (PVR_CCB_MAGIC | 107u))
        return pvr_gpu_events_dispatch(&s->statistics_events, s->epoch, command, PVR_CCB_COMMAND_BYTES);
    if (s->graphics_events_retired && (kind == (PVR_CCB_MAGIC | 103u) || kind == (PVR_CCB_MAGIC | 104u)))
        return 0; /* Includes synchronous event dispatch inside stop/control polls. */
    if (s->config.free_lists.count && (kind == (PVR_CCB_MAGIC | 103u) || kind == (PVR_CCB_MAGIC | 104u)))
        return pvr_gpu_events_dispatch(&s->free_list_events, s->epoch, command, PVR_CCB_COMMAND_BYTES);
    return s->config.control.event && SS_STACK_CALL(pvr_gpu_service_config.control.event, s->config.control.event)(ctx, command);
}
/* Deadline of the pending free-list operation, or 0 when none is pending. */
static uint64_t free_list_deadline(const struct pvr_gpu_service *s)
{
    if (s->free_lists.phase != PVR_FREE_LIST_IDLE) return s->free_lists.deadline;
    if (s->free_lists.request_count) return s->free_lists.requests[s->free_lists.request_head].deadline;
    return 0;
}
static enum pvr_free_list_result free_list_progress(struct pvr_gpu_service *s, int closing)
{
    uint64_t now;
    if (!sample(s, &now)) {
        fail(s, PVR_GPU_SERVICE_CLOCK); return PVR_FREE_LIST_FAULT;
    }
    if (closing && now >= s->deadline) {
        fail(s, PVR_GPU_SERVICE_STOP); return PVR_FREE_LIST_FAULT;
    }
    /* Capture the deadline before completion can move the manager to IDLE or
     * consume its request. A bounded callback can still finish too late. */
    uint64_t operation_deadline = free_list_deadline(s);
    enum pvr_free_list_result r = pvr_free_lists_poll(&s->free_lists, now);
    if (r == PVR_FREE_LIST_FAULT) { fail(s, PVR_GPU_SERVICE_FREE_LISTS); return r; }
    if (operation_deadline) {
        if (!sample(s, &now)) {
            fail(s, PVR_GPU_SERVICE_CLOCK); return PVR_FREE_LIST_FAULT;
        }
        if ((closing && now >= s->deadline) || now >= operation_deadline) {
            fail(s, closing && now >= s->deadline ? PVR_GPU_SERVICE_STOP : PVR_GPU_SERVICE_FREE_LISTS);
            return PVR_FREE_LIST_FAULT;
        }
    }
    return r;
}
static int deadline(struct pvr_gpu_service *s, uint64_t duration)
{
    uint64_t now;
    if (!sample(s, &now) || !a733_deadline_after(now, duration, &s->deadline)) {
        fail(s, PVR_GPU_SERVICE_CLOCK); return 0;
    }
    if (atomic_load_explicit(&s->quiesce.state, memory_order_acquire) == 1 && s->deadline > s->quiesce.deadline)
        s->deadline = s->quiesce.deadline;
    return 1;
}
int pvr_gpu_service_deadline(struct pvr_gpu_service *s, uint64_t duration) { return deadline(s, duration); }
void pvr_gpu_service_fault(struct pvr_gpu_service *s, enum pvr_gpu_service_error e) { fail(s, e); }
static int opening_clock(struct pvr_gpu_service *s)
{
    uint64_t now;
    if (!sample(s, &now) || now >= s->deadline) { fail(s, PVR_GPU_SERVICE_CLOCK); return 0; }
    return 1;
}
static int flush_publish(void *ctx)
{
    /* The tables' owner cleaned them to memory before the flush: the
     * session's before the firmware started, a replay's before its flush. */
    struct pvr_gpu_service *s = instance;
    if (!s || ctx != s->config.context) return 0;
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}
/* The MMU-cache command before READY: -1 fault, 0 pending, 1 complete. */
static int flush_step(struct pvr_gpu_service *s)
{
    static const struct pvr_gpu_flush_ops ops = {service_clock, flush_publish};
    SS_STACK_TABLE(pvr_gpu_flush_ops.now, ops, now);
    SS_STACK_TABLE(pvr_gpu_flush_ops.publish, ops, publish);
    if (s->flush.phase == PVR_GPU_FLUSH_NEW &&
        !pvr_gpu_flush_init(&s->flush, &s->control, &ops, s->config.context, PVR_GPU_FLUSH_CATALOGUE, s->deadline))
        return -1;
    enum pvr_gpu_flush_result r = pvr_gpu_flush_poll(&s->flush);
    return r == PVR_GPU_FLUSH_OK ? 1 : r == PVR_GPU_FLUSH_AGAIN ? 0 : -1;
}
int pvr_gpu_service_mmu_flush(struct pvr_gpu_service *s, int begin, uint64_t deadline)
{
    static const struct pvr_gpu_flush_ops ops = {service_clock, flush_publish};
    SS_STACK_TABLE(pvr_gpu_flush_ops.now, ops, now);
    SS_STACK_TABLE(pvr_gpu_flush_ops.publish, ops, publish);
    if (s != instance || s->phase != PVR_GPU_SERVICE_READY) return -1;
    if (begin) {
        s->flush = (struct pvr_gpu_flush){0};
        if (!pvr_gpu_flush_init(&s->flush, &s->control, &ops, s->config.context, PVR_GPU_FLUSH_CATALOGUE, deadline))
            return -1;
    }
    enum pvr_gpu_flush_result r = pvr_gpu_flush_poll(&s->flush);
    return r == PVR_GPU_FLUSH_OK ? 1 : r == PVR_GPU_FLUSH_AGAIN ? 0 : -1;
}
static int start_firmware(struct pvr_gpu_service *s)
{
    if ((s->config.compute && pvr_compute_service_admit_mode(s->config.compute) != 1) ||
        (s->config.compute_queue && SS_STACK_CALL(pvr_gpu_service_config.compute_mode, s->config.compute_mode)(s->config.context) != 1)) {
        fail(s, PVR_GPU_SERVICE_COMPUTATION); return 0;
    }
    if (pvr_gpu_start_begin(&s->start, s->deadline) != PVR_GPU_START_AGAIN) {
        fail(s, PVR_GPU_SERVICE_START); return 0;
    }
    s->phase = PVR_GPU_SERVICE_STARTING; return 1;
}
static int enable_firmware(struct pvr_gpu_service *s)
{
    const struct pvr_gpu_service_config *c = &s->config;
    if (!opening_clock(s)) return 0;
    if (c->power.begin) {
        s->phase = PVR_GPU_SERVICE_ENABLING;
        if (SS_STACK_CALL(pvr_gpu_service_enable_ops.begin, c->power.begin)(c->context, s->deadline) != 1) {
            fail(s, PVR_GPU_SERVICE_ENABLE); return 0;
        }
        return opening_clock(s);
    }
    if (!SS_STACK_CALL(pvr_gpu_service_config.enable, c->enable)(c->context)) { fail(s, PVR_GPU_SERVICE_ENABLE); return 0; }
    return start_firmware(s);
}
static int publish_compute(struct pvr_gpu_service *s)
{
    if (compute_context(s)) {
        if (pvr_compute_queue_prepare(s->config.compute_queue, s->deadline) != 1) {
            fail(s, PVR_GPU_SERVICE_COMPUTATION); return 0;
        }
        s->phase = PVR_GPU_SERVICE_PUBLISHING; return 1;
    }
    if (!s->config.compute) return enable_firmware(s);
    if (pvr_compute_service_prepare(s->config.compute, s->deadline) != 1) {
        fail(s, PVR_GPU_SERVICE_COMPUTATION); return 0;
    }
    s->phase = PVR_GPU_SERVICE_PUBLISHING; return 1;
}
static int publish_resources(struct pvr_gpu_service *s)
{
    if (!s->config.graphics) return publish_compute(s);
    if (a733_gpu_graphics_memory_begin(s->config.graphics) != 1) {
        fail(s, PVR_GPU_SERVICE_GRAPHICS); return 0;
    }
    s->phase = PVR_GPU_SERVICE_PUBLISHING_GRAPHICS; return 1;
}
static int prepare(struct pvr_gpu_service *s)
{
    const struct pvr_gpu_service_config *c = &s->config;
    if (c->graphics && !a733_gpu_graphics_memory_validate(c->graphics, c, s)) {
        fail(s, PVR_GPU_SERVICE_GRAPHICS); return 0;
    }
    memset(&s->queue, 0, sizeof(s->queue)); memset(&s->start, 0, sizeof(s->start));
    memset(&s->control, 0, sizeof(s->control)); memset(&s->stop, 0, sizeof(s->stop));
    struct pvr_gpu_start_ops start_ops = c->start;
    start_ops.now = SS_STACK_BIND(pvr_gpu_start_ops.now, service_clock);
    if (!pvr_fw_state_prepare(c->resources, &c->state, s->mappings)) {
        fail(s, PVR_GPU_SERVICE_PREPARATION); return 0;
    }
    unsigned objects = PVR_FW_RESOURCE_COUNT;
    if (c->compute) {
        _Static_assert(PVR_FW_RESOURCE_COUNT + PVR_COMPUTE_SERVICE_OBJECTS <= PVR_MIPS_MAX_OBJECTS,
                       "firmware object capacity");
        memcpy(s->mappings + objects, c->compute->objects, sizeof(c->compute->objects));
        objects += PVR_COMPUTE_SERVICE_OBJECTS;
    }
    if (compute_context(s)) {
        unsigned n=pvr_compute_queue_objects(c->compute_queue,s->mappings+objects,PVR_MIPS_MAX_OBJECTS-objects);
        if (n!=PVR_COMPUTE_QUEUE_OBJECTS) { fail(s,PVR_GPU_SERVICE_PREPARATION); return 0; }
        objects+=n;
    }
    if (c->graphics) {
        _Static_assert(PVR_FW_RESOURCE_COUNT + PVR_COMPUTE_SERVICE_OBJECTS + 2 <= PVR_MIPS_MAX_OBJECTS,
                       "combined firmware object capacity");
        s->mappings[objects++] = c->graphics->object;
        if(c->render) s->mappings[objects++] = c->graphics->render_object;
    }
    if (!pvr_mips_prepare(c->firmware, c->firmware_bytes, c->firmware_buffers,
            s->mappings, objects, &s->boot) ||
        !pvr_gpu_start_init(&s->start, c->firmware, c->firmware_bytes, &s->boot,
            &start_ops, c->context) ||
        pvr_ccb_init(&s->queue, &c->queue, c->context, s->epoch) != PVR_CCB_OK) {
        fail(s, PVR_GPU_SERVICE_PREPARATION); return 0;
    }
    /* Each OPEN receives fresh statistics under its own queue epoch. */
    memset(&s->statistics_events, 0, sizeof(s->statistics_events));
    memset(s->statistics, 0, sizeof(s->statistics));
    const struct pvr_gpu_event_resource process = {PVR_GPU_RESOURCE_PROCESS, 0, (uintptr_t)s, s->epoch};
    const struct pvr_gpu_event_handlers recorded = {.stats = SS_STACK_BIND(pvr_gpu_event_handlers.dispatch, statistics)};
    if (!pvr_gpu_events_init(&s->statistics_events, s->epoch, &process, 1, &recorded, s)) {
        fail(s, PVR_GPU_SERVICE_PREPARATION); return 0;
    }
    if (c->free_lists.count) {
        if (!opening_clock(s)) return 0;
        const struct pvr_gpu_service_free_list_config *f = &c->free_lists;
        const struct pvr_gpu_event_handlers handlers = {
            .grow = SS_STACK_BIND(pvr_gpu_event_handlers.dispatch, pvr_free_lists_event), .reconstruct = SS_STACK_BIND(pvr_gpu_event_handlers.dispatch, pvr_free_lists_event)};
        if (!pvr_free_lists_init(&s->free_lists, f->lists, f->count, f->storage, f->minimum_pages,
                &f->ops, c->context, &s->queue, s->last_now, f->operation_timeout_us) ||
            !pvr_gpu_events_init(&s->free_list_events, s->epoch, NULL, 0,
                &handlers, &s->free_lists)) {
            fail(s, PVR_GPU_SERVICE_FREE_LISTS); return 0;
        }
        s->free_list_events.lookup_free_list = SS_STACK_BIND(pvr_gpu_events.lookup_free_list, pvr_free_list_lookup);
        s->phase = PVR_GPU_SERVICE_BUILDING; return 1;
    }
    return publish_resources(s);
}
static int release_stopped_contexts(struct pvr_gpu_service *s)
{
    struct pvr_compute_queue *primary = compute_context(s);
    if (!primary) return 1;
    for (struct pvr_compute_queue *q = pvr_compute_queue_next(primary); q; q = pvr_compute_queue_next(q)) {
        atomic_store(&q->retired, 1);
        if (!q->fast.used && !a733_gpu_queue_release_live(q->owner)) return 0;
    }
    if (atomic_load(&primary->attach.phase) == PVR_COMPUTE_ATTACH_DRAIN_READERS) return 1;
    if (primary->attach.candidate) {
        struct a733_gpu_queue *owner = primary->attach.candidate->owner;
        if (!primary->attach.destroy_generation &&
            (!a733_gpu_queue_release_live(owner) || !a733_gpu_queue_free_live(owner))) return 0;
        primary->attach.candidate = NULL;
    }
    if (pvr_compute_queue_attaching(primary)) pvr_compute_queue_attach_abort(primary);
    return 1;
}
static int begin_stop(struct pvr_gpu_service *s)
{
    struct pvr_gpu_stop_ops ops = s->config.stop;
    ops.now = SS_STACK_BIND(pvr_gpu_stop_ops.now, service_clock);
    if (!pvr_gpu_stop_init(&s->stop, &s->control, s->config.firmware,
            s->config.firmware_bytes, &ops, s->config.context, s->deadline)) {
        fail(s, PVR_GPU_SERVICE_STOP); return 0;
    }
    s->phase = PVR_GPU_SERVICE_STOPPING; return 1;
}
static struct pvr_compute_queue *reset_context(struct pvr_gpu_service *s)
{
    for (struct pvr_compute_queue *q = compute_context(s); q; q = pvr_compute_queue_next(q))
        if (!q->retired && (q->error == GPU_QUEUE_HANG || q->error == GPU_QUEUE_RESET)) return q;
    return NULL;
}
static int poll_direct_contexts(struct pvr_compute_queue *q)
{
    for (; q; q = pvr_compute_queue_next(q))
        if (atomic_load_explicit(&q->fast.enabled, memory_order_acquire) && pvr_compute_fast_poll(q) < 0)
            return 0;
    return 1;
}
static int begin_recovery(struct pvr_gpu_service *s)
{
    struct pvr_compute_queue *q = reset_context(s), *primary = s->config.compute_queue;
    uint64_t now,limit,stop_end,ready_end;
    if ((!q && !s->restart_pending) || !primary || !s->config.recovery_begin || s->phase!=PVR_GPU_SERVICE_READY ||
        atomic_load(&primary->lost) || atomic_load(&primary->recovering) ||
        !sample(s,&now) || !a733_deadline_after(now,PVR_GPU_SERVICE_RECOVERY_STOP_US,&stop_end) ||
        !a733_deadline_after(now,PVR_GPU_SERVICE_RECOVERY_READY_US,&ready_end) ||
        s->epoch==UINT64_MAX) return 0;
#ifdef PVR_GPU_PERFORMANCE
    if (s->performance.ticket || (s->config.performance_begin &&
        s->performance.clock.phase!=PVR_GPU_CLOCK_READY &&
        s->performance.clock.phase!=PVR_GPU_CLOCK_NEW)) return 0;
#endif
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    /* The queued worker path withholds the owner's first completion in
     * complete(); recovery waits for the queued peer. The caller-side path
     * withholds it in pvr_compute_fast_snapshot_locked() and never holds here. */
    if (q && !s->config.job_irq_ack && q->active_client==0 && q->timeline_serial==1 &&
        (q->client_count < 2 || atomic_load(&q->clients[1].slot_state)!=PVR_COMPUTE_QUEUE_SUBMITTED ||
         !atomic_load(&q->clients[1].client_owed))) return 0;
#endif
    /* The bound transport publishes the epoch for a render-only device. */
    atomic_store(&primary->recovering,1);
    for (struct pvr_compute_queue *c = compute_context(s); c; c = pvr_compute_queue_next(c)) {
        if (c->retired) continue;
        atomic_store(&c->recovering,1);
        if (c != q) c->error = GPU_QUEUE_RESET;
        if (s->config.job_irq_ack) pvr_compute_fast_seal(c);
    }
    if (!interrupt_mask(s) || SS_STACK_CALL(pvr_gpu_service_config.recovery_begin, s->config.recovery_begin)(s->config.context,&limit)!=1 ||
        limit<=now) return 0;
    s->recovery_detected=now;
    s->recovery_stop_deadline=stop_end<limit ? stop_end : limit;
    s->recovery_ready_deadline=ready_end<limit ? ready_end : limit;
    s->deadline=s->recovery_stop_deadline; s->recovery_stage=1;
    (void)pvr_gpu_control_abort(&s->control);
    (void)pvr_ccb_abort(&s->queue);
    for (struct pvr_compute_queue *c = compute_context(s); c; c = pvr_compute_queue_next(c))
        if (c->client.phase!=PVR_CCCB_NEW) (void)pvr_cccb_abort(&c->client);
    s->phase=PVR_GPU_SERVICE_RECOVERING;
    struct pvr_gpu_stop_ops ops=s->config.stop;
    ops.now=SS_STACK_BIND(pvr_gpu_stop_ops.now, service_clock);
    if (!pvr_gpu_stop_init_unacknowledged(&s->stop,&s->control,s->config.firmware,
            s->config.firmware_bytes,&ops,s->config.context,s->deadline)) return 0;
    s->restart_pending=0;
    sunstone_crumb(SUNSTONE_CRUMB_GPU_RECOVERY_STOP,q ?
        (q->fast.guilty ? q->fast.guilty : q->timeline_serial) : 0);
    return 1;
}
/* A compute job or render the worker polls, from its admission until it
 * completes or fails. These phases set the wait bound. */
static int compute_polled(const struct pvr_gpu_service *s)
{
    const struct pvr_compute_service *c = s->config.compute;
    return c && (c->phase == PVR_COMPUTE_SERVICE_FORMAT || c->phase == PVR_COMPUTE_SERVICE_RUNNING);
}
static int render_polled(const struct pvr_gpu_service *s)
{
    const struct pvr_render_service *r = s->config.render;
    return r && r->phase >= PVR_RENDER_SERVICE_FORMAT_GEOMETRY &&
        (r->phase < PVR_RENDER_SERVICE_COMPLETE || r->phase == PVR_RENDER_SERVICE_TEXTURE_PREPARE);
}
/* A compute job or render between the end of its preparation and its kick:
 * the ring writes, whose sizes are fixed. Only this window is exempt from the
 * CPU-run block. Texture preparation, which fills the whole output, and every
 * phase after the kick take the block. */
static int submitting(const struct pvr_gpu_service *s)
{
    if (s->config.job_irq_ack) return 0;
    const struct pvr_compute_service *c = s->config.compute;
    const struct pvr_render_service *r = s->config.render;
    return (c && (c->phase == PVR_COMPUTE_SERVICE_FORMAT ||
                  (c->phase == PVR_COMPUTE_SERVICE_RUNNING && c->job.phase <= PVR_JOB_KICK))) ||
        (r && r->phase >= PVR_RENDER_SERVICE_FORMAT_GEOMETRY && r->phase <= PVR_RENDER_SERVICE_SUBMIT) ||
        (s->config.compute_queue && pvr_compute_queue_submitting(s->config.compute_queue));
}
#ifdef PVR_GPU_PERFORMANCE
static int performance_controlling(const struct pvr_gpu_service *s)
{
    const unsigned phase=s->performance.clock.phase;
    return phase!=PVR_GPU_CLOCK_NEW && phase!=PVR_GPU_CLOCK_READY && phase!=PVR_GPU_CLOCK_FAILED;
}
static void performance_finish(struct pvr_gpu_service *s,enum a733_perf_status status,
    struct a733_perf_point point)
{
    if(status==A733_PERF_FAILED) { fail(s,PVR_GPU_SERVICE_CONTROL);return; }
    if(!performance_reply(s,status,point))fail(s,PVR_GPU_SERVICE_CONTROL);
}
static int hold_raw_contexts(struct pvr_gpu_service *s)
{
    int idle = 1;
    for (struct pvr_compute_queue *q = compute_context(s); q; q = pvr_compute_queue_next(q))
        if (!q->retired && !pvr_compute_queue_hold(q)) idle = 0;
    return idle;
}
static int release_raw_contexts(struct pvr_gpu_service *s)
{
    int released = 1;
    for (struct pvr_compute_queue *q = compute_context(s); q; q = pvr_compute_queue_next(q))
        if (!q->retired && q->held && !pvr_compute_queue_release(q)) released = 0;
    return released;
}
static enum pvr_gpu_service_result performance_start(struct pvr_gpu_service *s,
    const struct pvr_gpu_service_message *m)
{
    if(!s->config.performance_begin || m->client!=s->config.performance_client || m->client==s->owner ||
        m->epoch!=s->epoch)return PVR_GPU_SERVICE_DENIED;
    if(s->phase==PVR_GPU_SERVICE_FAILED)return PVR_GPU_SERVICE_FAULT;
    if(s->phase!=PVR_GPU_SERVICE_READY || s->performance.ticket || attaching_compute_context(s))
        return PVR_GPU_SERVICE_BUSY;
    uint64_t now;
    if(!sample(s,&now))return PVR_GPU_SERVICE_FAULT;
    if(!m->request.timeout_us || now>=m->request.timeout_us ||
        m->request.timeout_us>m->performance_limit)return PVR_GPU_SERVICE_INVALID;
    const unsigned action=m->performance_action,value=m->performance_value;
    const int held=s->performance.clock.phase==PVR_GPU_CLOCK_HELD;
    if((action==A733_PERF_HOLD && (held || performance_controlling(s))) ||
        ((action==A733_PERF_RATE || action==A733_PERF_VOLTAGE) && !held) ||
        (action==A733_PERF_READ && performance_controlling(s)))return PVR_GPU_SERVICE_BUSY;
    if((action!=A733_PERF_HOLD && action!=A733_PERF_RELEASE && action!=A733_PERF_RATE &&
        action!=A733_PERF_VOLTAGE && action!=A733_PERF_READ) ||
        (action==A733_PERF_RATE && value!=600 && value!=1008) ||
        (action==A733_PERF_VOLTAGE && value!=800 && value!=960) ||
        ((action==A733_PERF_READ || action==A733_PERF_HOLD || action==A733_PERF_RELEASE) && value) ||
        (held && m->request.timeout_us>s->performance.clock.limit))return PVR_GPU_SERVICE_INVALID;
    s->performance.ticket=m->ticket;s->performance.client=m->client;s->performance.action=action;
    s->performance.value=value;s->performance.deadline=m->request.timeout_us;
    s->performance.limit=m->performance_limit;s->performance.stage=1;
    return PVR_GPU_SERVICE_OK;
}
static void performance_step(struct pvr_gpu_service *s)
{
    if(!s->config.performance_begin)return;
    int clock_result=0;
    if(performance_controlling(s)) {
        clock_result=pvr_gpu_clock_poll(&s->performance.clock);
        if(clock_result<0) {
            if(s->performance.ticket)performance_finish(s,A733_PERF_FAILED,(struct a733_perf_point){0});
            else fail(s,PVR_GPU_SERVICE_CONTROL);
            return;
        }
    }
    if(!s->performance.ticket)return;
    uint64_t now;
    if(!sample(s,&now) || now>=s->performance.deadline) {
        const int clean=s->performance.action==A733_PERF_HOLD && s->performance.stage==1;
        if (clean) (void)release_raw_contexts(s);
        performance_finish(s,clean ? A733_PERF_EXPIRED : A733_PERF_FAILED,(struct a733_perf_point){0});return;
    }
    const unsigned action=s->performance.action;
    if(action==A733_PERF_HOLD) {
        if(s->performance.stage==1) {
            if ((s->config.render_queue && a733_gpu_render_active(s->config.render_queue)) ||
                !hold_raw_contexts(s)) return;
            if(!pvr_gpu_clock_hold(&s->performance.clock,&s->control,&s->config.performance_clock,
                s->config.context,s->performance.deadline,s->performance.limit)) {
                performance_finish(s,A733_PERF_FAILED,(struct a733_perf_point){0});return;
            }
            s->performance.stage=2;
        } else if(clock_result==1 && s->performance.clock.phase==PVR_GPU_CLOCK_HELD)
            performance_finish(s,A733_PERF_DONE,(struct a733_perf_point){0});
        return;
    }
    if(action==A733_PERF_RELEASE) {
        if(s->performance.stage==1) {
            if(!performance_controlling(s)) {
                performance_finish(s,A733_PERF_DONE,(struct a733_perf_point){0});return;
            }
            if(!pvr_gpu_clock_resume(&s->performance.clock,SS_STACK_CALL(pvr_gpu_service_config.performance_rate, s->config.performance_rate)(s->config.context),
                s->performance.deadline)) {
                performance_finish(s,A733_PERF_FAILED,(struct a733_perf_point){0});return;
            }
            s->performance.stage=2;return;
        }
        if(clock_result==1 && s->performance.clock.phase==PVR_GPU_CLOCK_READY) {
            if(!release_raw_contexts(s)) {
                performance_finish(s,A733_PERF_FAILED,(struct a733_perf_point){0});return;
            }
            performance_finish(s,A733_PERF_DONE,(struct a733_perf_point){0});
        }
        return;
    }
    if(s->performance.stage==1) {
        if(!SS_STACK_CALL(pvr_gpu_service_config.performance_begin, s->config.performance_begin)(s->config.context,(enum a733_perf_action)action,
            s->performance.value,s->performance.deadline)) {
            performance_finish(s,A733_PERF_FAILED,(struct a733_perf_point){0});return;
        }
        s->performance.stage=2;
    }
    struct a733_perf_point point={0};
    int r=SS_STACK_CALL(pvr_gpu_service_config.performance_poll, s->config.performance_poll)(s->config.context,&point);
    if(r==1 || r<0)performance_finish(s,r==1 ? A733_PERF_DONE : A733_PERF_FAILED,point);
}
#endif
static void advance_locked(struct pvr_gpu_service *s)
{
    if (s->phase == PVR_GPU_SERVICE_FAILED) return;
    if (s->phase==PVR_GPU_SERVICE_READY && s->config.compute_queue && s->config.job_irq_ack &&
        !s->irq_masked && !s->recovery_stage && !attaching_compute_context(s) &&
        !(s->config.render_queue && a733_gpu_render_active(s->config.render_queue)) &&
#ifdef PVR_GPU_PERFORMANCE
        /* A session without the performance service has no begin hook: one pointer test, nothing more. */
        (!s->config.performance_begin || (!s->performance.ticket && !performance_controlling(s))) &&
#endif
        atomic_load_explicit(&s->config.compute_queue->fast.enabled,memory_order_acquire)) {
        /* The periodic safety deadline reads CPU fence state only. Successful
         * completion is acquired on an actual IRQ, never by this watchdog. */
        if (!poll_direct_contexts(s->config.compute_queue) && !begin_recovery(s))
            fail(s,PVR_GPU_SERVICE_COMPUTATION);
        return;
    }
    if (!interrupt_mask(s)) { fail(s, PVR_GPU_SERVICE_INTERRUPT); return; }
    int rearm = 0;
    switch (s->phase) {
    case PVR_GPU_SERVICE_BUILDING:
    case PVR_GPU_SERVICE_PUBLISHING_GRAPHICS:
    case PVR_GPU_SERVICE_PUBLISHING:
    case PVR_GPU_SERVICE_ENABLING: {
        if (!opening_clock(s)) return;
        int r = 0; enum pvr_gpu_service_error err = PVR_GPU_SERVICE_COMPUTATION;
        if (s->phase == PVR_GPU_SERVICE_BUILDING) {
            enum pvr_free_list_result fl = free_list_progress(s, 0);
            if (fl == PVR_FREE_LIST_FAULT) return;
            r = fl == PVR_FREE_LIST_OK;
        } else if (s->phase == PVR_GPU_SERVICE_PUBLISHING_GRAPHICS) {
            err = PVR_GPU_SERVICE_GRAPHICS; r = a733_gpu_graphics_memory_poll(s->config.graphics);
        } else if (s->phase == PVR_GPU_SERVICE_PUBLISHING) {
            r = s->config.compute_queue ? pvr_compute_queue_publish(s->config.compute_queue) :
                pvr_compute_service_poll(s->config.compute);
        } else {
            err = PVR_GPU_SERVICE_ENABLE; r = SS_STACK_CALL(pvr_gpu_service_enable_ops.poll, s->config.power.poll)(s->config.context);
            if (r != 0 && r != 1) r = -1;
        }
        if (r < 0) { fail(s, err); return; }
        if (!opening_clock(s) || r != 1) return;
        if (s->phase == PVR_GPU_SERVICE_BUILDING) (void)publish_resources(s);
        else if (s->phase == PVR_GPU_SERVICE_PUBLISHING_GRAPHICS) (void)publish_compute(s);
        else if (s->phase == PVR_GPU_SERVICE_PUBLISHING) (void)enable_firmware(s);
        else (void)start_firmware(s);
        return;
    }
    case PVR_GPU_SERVICE_STARTING: {
        enum pvr_gpu_start_result r = pvr_gpu_start_poll(&s->start);
        if (r == PVR_GPU_START_OK) {
            struct pvr_gpu_control_ops ops = s->config.control;
            ops.now = SS_STACK_BIND(pvr_gpu_control_ops.now, service_clock); ops.event = SS_STACK_BIND(pvr_gpu_control_ops.event, service_event);
            if (s->config.job_irq_ack) ops.write32=SS_STACK_BIND(pvr_gpu_control_ops.write32, service_ack);
            if (!pvr_gpu_control_init(&s->control, &s->start, &s->queue,
                    &ops, s->config.context, s->deadline) ||
                (s->config.executed && !pvr_gpu_control_count_executed(&s->control, s->config.executed))) {
                fail(s, PVR_GPU_SERVICE_CONTROL); return;
            }
            if (s->config.free_lists.count) {
                s->control.event_pending = &s->free_lists.request_count;
                s->control.event_capacity = s->free_lists.count;
            }
            s->flush = (struct pvr_gpu_flush){0};
            s->phase = PVR_GPU_SERVICE_CHECKING;
            sunstone_crumb(PVR_GPU_CRUMB_STARTED, s->start.count);
        } else if (r != PVR_GPU_START_AGAIN) { fail(s, PVR_GPU_SERVICE_START); return; }
        break;
    }
    case PVR_GPU_SERVICE_CHECKING:
    case PVR_GPU_SERVICE_READY: {
        /* Control stops enforcing its opening deadline at controller READY.
         * OPEN still owns this deadline until the service's MMU flush ends,
         * including polls that keep returning AGAIN for pending events. */
        if (s->phase == PVR_GPU_SERVICE_CHECKING && !opening_clock(s)) return;
        enum pvr_gpu_control_result r;
#ifdef PVR_GPU_PERFORMANCE
        if(performance_controlling(s))r=PVR_GPU_CONTROL_OK;
        else
#endif
        r=pvr_gpu_control_poll(&s->control,4);
        if (r != PVR_GPU_CONTROL_OK && r != PVR_GPU_CONTROL_AGAIN) {
            struct pvr_compute_queue *q=s->config.compute_queue;
            uint64_t now;
            if (s->phase==PVR_GPU_SERVICE_READY && q && q->phase==PVR_COMPUTE_QUEUE_IN_FLIGHT && q->kicked &&
                sample(s,&now) && (now>=q->deadline || now>=q->client.deadline)) {
                q->error=GPU_QUEUE_HANG;
                if (begin_recovery(s)) return;
            }
            fail(s, PVR_GPU_SERVICE_CONTROL); return;
        }
        if (s->phase == PVR_GPU_SERVICE_CHECKING && !opening_clock(s)) return;
        if (r == PVR_GPU_CONTROL_OK && s->phase == PVR_GPU_SERVICE_CHECKING && s->config.flush_mmu) {
            const int flushed = flush_step(s);
            if (flushed < 0) { fail(s, PVR_GPU_SERVICE_CONTROL); return; }
            if (!opening_clock(s)) return;
            if (flushed) { s->phase = PVR_GPU_SERVICE_READY; rearm = 1; }
        }
        else if (r == PVR_GPU_CONTROL_OK) { s->phase = PVR_GPU_SERVICE_READY; rearm = 1; }
        if (s->config.free_lists.count) {
            if (free_list_progress(s, 0) == PVR_FREE_LIST_FAULT) return;
        }
        if (compute_polled(s) && pvr_compute_service_poll(s->config.compute) < 0) {
            fail(s, PVR_GPU_SERVICE_COMPUTATION); return;
        }
        if (render_polled(s) && pvr_render_service_poll(s->config.render) < 0) {
            fail(s, PVR_GPU_SERVICE_GRAPHICS); return;
        }
        if (s->phase != PVR_GPU_SERVICE_READY) break;
        struct pvr_compute_queue *q=compute_context(s);
        if (s->restart_pending || (!s->recovery_stage && reset_context(s))) {
            if (!begin_recovery(s)) fail(s,PVR_GPU_SERVICE_COMPUTATION);
            return;
        }
        if (q && pvr_compute_queue_poll(q)<0) {
            if (!begin_recovery(s)) fail(s,PVR_GPU_SERVICE_COMPUTATION);
            return;
        }
        if (s->recovery_stage==2 && (!q || q->phase==PVR_COMPUTE_QUEUE_READY)) {
            if (!opening_clock(s)) return;
            s->recovery_stage=0; ++s->recovery_count;
            if (q) q->error=0;
            atomic_store(&s->config.compute_queue->recovering,0);
            sunstone_crumb(SUNSTONE_CRUMB_GPU_RECOVERY_READY,q ? q->timeline_serial : 0);
        }
        if (attaching_compute_context(s)) {
            if (pvr_compute_queue_attach_poll(q) < 0) {
                fail(s, PVR_GPU_SERVICE_COMPUTATION);
                return;
            }
        } else if (s->config.render_queue) {
            int render=a733_gpu_render_poll(s->config.render_queue);
            /* The Vulkan waiter sees DEVICE_LOST. Any legacy job in flight
             * is collateral to this timeout and receives RESET after STOP. */
            if (render == A733_GPU_RENDER_HANG) {
                s->restart_pending=1;
                if (begin_recovery(s)) return;
            }
            if (render < 0) { fail(s,PVR_GPU_SERVICE_GRAPHICS); return; }
        }
#ifdef PVR_GPU_PERFORMANCE
        if(s->phase==PVR_GPU_SERVICE_READY) {
            performance_step(s);
            if(s->phase==PVR_GPU_SERVICE_FAILED)return;
            if(s->config.performance_begin)
                atomic_store_explicit(&s->performance.published,PVR_GPU_PERF_OWNER|PVR_GPU_PERF_READY,memory_order_release);
        }
#endif
        break;
    }
    case PVR_GPU_SERVICE_RECOVERING: {
        uint64_t now;
        if (s->recovery_stage!=1 || !sample(s,&now) || now>=s->recovery_stop_deadline) {
            fail(s,PVR_GPU_SERVICE_STOP); return;
        }
        enum pvr_gpu_stop_result r=pvr_gpu_stop_poll(&s->stop);
        if (r==PVR_GPU_STOP_AGAIN) return;
        struct pvr_compute_queue *q=compute_context(s);
        if (r!=PVR_GPU_STOP_OK ||
            (q ? pvr_compute_queue_recovered(q)!=1 :
                (!a733_gpu_backend_stopped || !a733_gpu_backend_stopped(s->config.context,s)))) {
            fail(s,PVR_GPU_SERVICE_STOP); return;
        }
        for (struct pvr_compute_queue *c = q ? pvr_compute_queue_next(q) : NULL; c; c = pvr_compute_queue_next(c)) {
            if (c->retired) continue;
            if (pvr_compute_queue_recovered(c) != 1) {
                fail(s, PVR_GPU_SERVICE_COMPUTATION);
                return;
            }
            atomic_store(&c->retired, 1);
            atomic_store(&c->recovering, 0);
        }
        s->deadline=s->recovery_ready_deadline;
        if ((s->config.render_queue && !a733_gpu_render_reset_stopped(s->config.render_queue)) ||
            (!s->config.render_queue && s->config.compute_heap && (!pvr_fw_heap_reset_stopped || !pvr_fw_heap_reset_stopped(s->config.compute_heap))) ||
            !release_stopped_contexts(s) || (q && pvr_compute_queue_reopen(q)!=1)) {
            fail(s,PVR_GPU_SERVICE_PREPARATION); return;
        }
        ++s->epoch;
        atomic_store_explicit(&s->published_epoch,s->epoch,memory_order_release);
        s->recovery_stage=2;
#ifdef PVR_GPU_PERFORMANCE
        if(s->config.performance_begin) {
            s->performance.clock=(struct pvr_gpu_clock){0};
            atomic_store_explicit(&s->performance.published,PVR_GPU_PERF_OWNER,memory_order_release);
        }
#endif
        sunstone_crumb(SUNSTONE_CRUMB_GPU_RECOVERY_RESTART,q ? q->timeline_serial : 0);
        (void)prepare(s);
        return;
    }
    case PVR_GPU_SERVICE_COMPUTE_CLEANUP: {
        enum pvr_gpu_control_result control=pvr_gpu_control_poll(&s->control,4);
        if(control!=PVR_GPU_CONTROL_OK&&control!=PVR_GPU_CONTROL_AGAIN) {
            fail(s,PVR_GPU_SERVICE_CONTROL);return;
        }
        int result=pvr_compute_service_cleanup_poll(s->config.compute);
        if(result<0){fail(s,PVR_GPU_SERVICE_COMPUTATION);return;}
        if(result==1)(void)begin_stop(s);
        return;
    }
    case PVR_GPU_SERVICE_GRAPHICS_CLEANUP: {
        uint64_t current;
        if(!sample(s,&current) || current>=s->deadline) {
            fail(s,PVR_GPU_SERVICE_STOP);return;
        }
        enum pvr_gpu_control_result control=pvr_gpu_control_poll(&s->control,4);
        if((control!=PVR_GPU_CONTROL_OK && control!=PVR_GPU_CONTROL_AGAIN) ||
           s->free_lists.phase!=PVR_FREE_LIST_IDLE || s->free_lists.request_count) {
            fail(s,PVR_GPU_SERVICE_CONTROL);return;
        }
        if(s->config.render) {
            int formatted=pvr_render_service_cleanup_format(s->config.render);
            if(formatted<0){fail(s,PVR_GPU_SERVICE_GRAPHICS);return;}
            if(!formatted)return;
        }
        unsigned contexts=s->config.render?2:0,index=s->graphics_cleanup_index;
        if(index==contexts && s->config.compute->phase!=PVR_COMPUTE_SERVICE_CLEANED) {
            if(pvr_compute_service_cleanup_poll(s->config.compute)<0)fail(s,PVR_GPU_SERVICE_COMPUTATION);
            return;
        }
        if(index==s->graphics_cleanup_count) {
            if(s->config.render)s->config.render->phase=PVR_RENDER_SERVICE_CLEANED;
            (void)begin_stop(s);return;
        }
        if(!s->graphics_cleanup_tokens[index].serial) {
            uint32_t command[PVR_CCB_COMMAND_BYTES/4]={PVR_CCB_MAGIC|106u,0,
                s->graphics_cleanup_type[index],s->graphics_cleanup_address[index]};
            enum pvr_ccb_result r=pvr_ccb_submit(&s->queue,command,s->last_now,s->deadline,
                &s->graphics_cleanup_tokens[index]);
            if(r!=PVR_CCB_OK && r!=PVR_CCB_AGAIN)fail(s,PVR_GPU_SERVICE_GRAPHICS);
            return;
        }
        enum pvr_ccb_result r=pvr_ccb_collect(&s->queue,s->graphics_cleanup_tokens[index],
            &s->graphics_cleanup_status[index]);
        if(r==PVR_CCB_AGAIN)return;
        if(r!=PVR_CCB_OK || s->graphics_cleanup_status[index]!=1 ||
           !sample(s,&current) || current>=s->deadline) {
            fail(s,PVR_GPU_SERVICE_GRAPHICS);return;
        }
        ++s->graphics_cleanup_index;return;
    }
#ifdef SUNSTONE_GPU_LIFECYCLE
    case PVR_GPU_SERVICE_DISPOSING: {
        int result=a733_gpu_disposal_poll(s);
        if(result<0){fail(s,PVR_GPU_SERVICE_COMPUTATION);return;}
        if(result==1)s->phase=PVR_GPU_SERVICE_DISPOSED;
        return;
    }
#endif
    case PVR_GPU_SERVICE_DRAINING: {
        uint64_t current;
        if (!sample(s, &current)) { fail(s, PVR_GPU_SERVICE_CLOCK); return; }
        if (current >= s->deadline) { fail(s, PVR_GPU_SERVICE_STOP); return; }
        enum pvr_gpu_control_result r = pvr_gpu_control_poll(&s->control, 4);
        if (r != PVR_GPU_CONTROL_OK && r != PVR_GPU_CONTROL_AGAIN) {
            fail(s, PVR_GPU_SERVICE_CONTROL); return;
        }
        if (free_list_progress(s, 1) == PVR_FREE_LIST_FAULT) return;
        if (r == PVR_GPU_CONTROL_OK && !s->free_lists.request_count && s->free_lists.phase==PVR_FREE_LIST_IDLE) {
            if(s->graphics_cleanup_count) {
                s->graphics_events_retired=1;s->phase=PVR_GPU_SERVICE_GRAPHICS_CLEANUP;
            } else (void)begin_stop(s);
        }
        return;
    }
    case PVR_GPU_SERVICE_PARKING: {
        uint64_t now;
        if(!sample(s,&now) || now>=s->deadline) { fail(s,PVR_GPU_SERVICE_STOP);return; }
        int result=SS_STACK_CALL(pvr_gpu_service_config.park, s->config.park)(s->config.context,s->deadline);
        if(result<0 || result>1) { fail(s,PVR_GPU_SERVICE_STOP);return; }
        if(!sample(s,&now) || now>=s->deadline) { fail(s,PVR_GPU_SERVICE_STOP);return; }
        if(result==1)s->phase=PVR_GPU_SERVICE_PARKED;
        return;
    }
    case PVR_GPU_SERVICE_STOPPING: {
        if (s->config.free_lists.count) {
            /* Stop polling can itself dispatch events. Pause before advancing
             * another shutdown step while any response remains owned. */
            uint64_t current;
            if (!sample(s, &current)) { fail(s, PVR_GPU_SERVICE_CLOCK); return; }
            if (current >= s->deadline) { fail(s, PVR_GPU_SERVICE_STOP); return; }
            unsigned had_pending = s->free_lists.request_count;
            if (had_pending || s->stop.phase == PVR_GPU_STOP_RETIRE) {
                enum pvr_gpu_control_result progress = pvr_gpu_control_poll(&s->control, 4);
                if (progress != PVR_GPU_CONTROL_OK && progress != PVR_GPU_CONTROL_AGAIN) {
                    fail(s, PVR_GPU_SERVICE_CONTROL); return;
                }
                if (free_list_progress(s, 1) == PVR_FREE_LIST_FAULT) return;
                if (had_pending || s->free_lists.request_count || progress == PVR_GPU_CONTROL_AGAIN) return;
            }
        }
        enum pvr_gpu_stop_result r = pvr_gpu_stop_poll(&s->stop);
        if (r == PVR_GPU_STOP_OK) {
            if (compute_context(s) && s->config.compute_heap && pvr_compute_queue_next(compute_context(s)) &&
                (!pvr_fw_heap_reset_stopped(s->config.compute_heap) || !release_stopped_contexts(s))) {
                fail(s, PVR_GPU_SERVICE_STOP);
                return;
            }
            s->phase = PVR_GPU_SERVICE_STOPPED;
        } else if (r != PVR_GPU_STOP_AGAIN) { fail(s, PVR_GPU_SERVICE_STOP); return; }
        if (s->config.free_lists.count) {
            if (s->queue.phase == PVR_CCB_ACTIVE && free_list_progress(s, 1) == PVR_FREE_LIST_FAULT) return;
        }
        break;
    }
    default: return;
    }
    if (s->phase == PVR_GPU_SERVICE_STOPPED) s->owner = PVR_GPU_SERVICE_NO_CLIENT;
    if (rearm && !interrupt_rearm(s)) fail(s, PVR_GPU_SERVICE_INTERRUPT);
}
/* This predicate also governs a lifecycle caller's BUSY recheck. A false
 * sample never grants ownership; CLOSE repeats it under the transport lock. */
static int close_ready(const struct pvr_gpu_service *s, int worker)
{
    if(s->phase!=PVR_GPU_SERVICE_READY || attaching_compute_context(s))return 0;
#ifdef PVR_GPU_PERFORMANCE
    if(s->performance.ticket || performance_controlling(s))return 0;
#endif
    const struct pvr_compute_service *c=s->config.compute;
    if(c && ((c->phase!=PVR_COMPUTE_SERVICE_READY && c->phase!=PVR_COMPUTE_SERVICE_COMPLETE) ||
        atomic_load_explicit(&c->input_state,memory_order_acquire)))return 0;
    const struct pvr_render_service *r=s->config.render;
    if(r && ((r->phase!=PVR_RENDER_SERVICE_READY && r->phase!=PVR_RENDER_SERVICE_COMPLETE) ||
        atomic_load_explicit(&r->draw_state,memory_order_acquire) ||
        atomic_load_explicit(&r->texture_state,memory_order_acquire) ||
        atomic_load_explicit(&r->texture_output_state,memory_order_acquire) ||
        r->texture_draft || r->texture_preparing))return 0;
    const struct a733_gpu_render *render = s->config.render_queue;
    if (render && (atomic_load_explicit(&render->state, memory_order_acquire) != A733_GPU_RENDER_IDLE ||
        a733_gpu_render_objects_live(render))) return 0;
    for (struct pvr_compute_queue *q = compute_context(s); q; q = worker ? pvr_compute_queue_next(q) : NULL) {
        if (atomic_load(&q->attached_owed) || q->phase!=PVR_COMPUTE_QUEUE_READY || q->owed ||
            atomic_load(&q->lost) || !pvr_compute_queue_clients_idle(q)) return 0;
    }
    return 1;
}
#ifdef SUNSTONE_A733_OS
int pvr_gpu_service_close_ready(struct pvr_gpu_service *s)
{
    struct pvr_compute_queue *q=s->config.compute_queue;
    if(q && s->config.job_irq_ack && atomic_load_explicit(&q->fast.locked,memory_order_acquire))return 0;
    return close_ready(s, 0);
}
#endif
static enum pvr_gpu_service_result op_stopped_owner(struct pvr_gpu_service *s,
    const struct pvr_gpu_service_message *m, int supported)
{
    if (s->phase == PVR_GPU_SERVICE_FAILED) return PVR_GPU_SERVICE_FAULT;
    if (m->client != s->closed_owner || !s->closed_epoch || m->epoch != s->closed_epoch) return PVR_GPU_SERVICE_DENIED;
    if (!supported) return PVR_GPU_SERVICE_INVALID;
    if (s->phase != PVR_GPU_SERVICE_STOPPED) return PVR_GPU_SERVICE_BUSY;
    return deadline(s, m->request.timeout_us) ? PVR_GPU_SERVICE_OK : PVR_GPU_SERVICE_FAULT;
}
static enum pvr_gpu_service_result op_park(struct pvr_gpu_service *s, const struct pvr_gpu_service_message *m)
{
    enum pvr_gpu_service_result r = op_stopped_owner(s, m, s->config.park != NULL);
    if (r == PVR_GPU_SERVICE_OK) s->phase = PVR_GPU_SERVICE_PARKING;
    return r;
}
static enum pvr_gpu_service_result op_dispose(struct pvr_gpu_service *s, const struct pvr_gpu_service_message *m)
{
#ifdef SUNSTONE_GPU_LIFECYCLE
    enum pvr_gpu_service_result r = op_stopped_owner(s, m, 1);
    if (r != PVR_GPU_SERVICE_OK) return r;
    if (a733_gpu_disposal_begin(s, m->epoch) != 1) return PVR_GPU_SERVICE_INVALID;
    s->phase = PVR_GPU_SERVICE_DISPOSING;
    return PVR_GPU_SERVICE_OK;
#else
    (void)s; (void)m;
    return PVR_GPU_SERVICE_INVALID;
#endif
}
static enum pvr_gpu_service_result op_open(struct pvr_gpu_service *s, const struct pvr_gpu_service_message *m)
{
    const struct pvr_gpu_service_request *r = &m->request;
    if (r->operation == PVR_GPU_SERVICE_QUEUE_CREATE) {
        struct pvr_compute_queue *q = s->config.compute_queue;
        if (!q || s->phase != PVR_GPU_SERVICE_COLD || !q->create_pending || q->create_done ||
            pvr_compute_queue_create(q, &q->create_config) != 1) {
            if (q && q->error) { fail(s, PVR_GPU_SERVICE_COMPUTATION); return PVR_GPU_SERVICE_FAULT; }
            return PVR_GPU_SERVICE_INVALID;
        }
    }
    if (s->phase == PVR_GPU_SERVICE_FAILED) return PVR_GPU_SERVICE_FAULT;
    if (s->owner != PVR_GPU_SERVICE_NO_CLIENT) return PVR_GPU_SERVICE_BUSY;
    if (r->operation == PVR_GPU_SERVICE_RENDER_OPEN && m->client != 0) return PVR_GPU_SERVICE_DENIED;
    if (r->operation == PVR_GPU_SERVICE_RENDER_OPEN && (s->phase != PVR_GPU_SERVICE_COLD ||
        !s->config.render_queue || !s->config.compute_queue ||
        s->config.compute_queue->phase != PVR_COMPUTE_QUEUE_BOUND ||
        atomic_load(&s->config.compute_queue->create_pending))) return PVR_GPU_SERVICE_INVALID;
#ifdef SUNSTONE_GPU_LIFECYCLE
    if (s->phase == PVR_GPU_SERVICE_DISPOSED) {
        if (m->client != s->closed_owner || s->epoch == UINT64_MAX) return PVR_GPU_SERVICE_DENIED;
        if (!deadline(s, r->timeout_us)) return PVR_GPU_SERVICE_FAULT;
        struct a733_gpu_disposal *d = a733_gpu_disposal_owner(s);
        if (!d) return PVR_GPU_SERVICE_INVALID;
        if (s->deadline > d->limit) s->deadline = d->limit;
        s->phase = PVR_GPU_SERVICE_RECONSTRUCTING;
        if (a733_gpu_disposal_rebuild(s) != 1) { fail(s, PVR_GPU_SERVICE_COMPUTATION); return PVR_GPU_SERVICE_FAULT; }
        memset(&s->free_lists, 0, sizeof(s->free_lists)); memset(&s->free_list_events, 0, sizeof(s->free_list_events));
        memset(s->graphics_cleanup_tokens, 0, sizeof(s->graphics_cleanup_tokens));
        memset(s->graphics_cleanup_status, 0, sizeof(s->graphics_cleanup_status));
        memset(s->graphics_cleanup_address, 0, sizeof(s->graphics_cleanup_address));
        memset(s->graphics_cleanup_type, 0, sizeof(s->graphics_cleanup_type));
        s->graphics_cleanup_count = s->graphics_cleanup_index = s->graphics_events_retired = 0;
        s->owner = m->client; ++s->epoch;
        atomic_store_explicit(&s->published_epoch, s->epoch, memory_order_release);
        return prepare(s) ? PVR_GPU_SERVICE_OK : PVR_GPU_SERVICE_FAULT;
    }
#endif
    if ((s->phase != PVR_GPU_SERVICE_COLD && s->phase != PVR_GPU_SERVICE_STOPPED) ||
        s->epoch == UINT64_MAX) return PVR_GPU_SERVICE_BUSY;
    if ((s->config.free_lists.count || s->config.compute) && s->phase == PVR_GPU_SERVICE_STOPPED)
        return PVR_GPU_SERVICE_BUSY;
    int reopening_queue = s->config.compute_queue && s->phase == PVR_GPU_SERVICE_STOPPED;
    if (r->operation == PVR_GPU_SERVICE_RENDER_OPEN) s->render_only = 1;
    else if (compute_context(s) && s->config.compute_queue->phase == PVR_COMPUTE_QUEUE_BOUND)
        return PVR_GPU_SERVICE_INVALID;
    if (reopening_queue) {
        if (m->client != s->closed_owner || m->epoch != s->closed_epoch) return PVR_GPU_SERVICE_DENIED;
        if (!deadline(s, r->timeout_us)) return PVR_GPU_SERVICE_FAULT;
        int result = s->render_only ? 1 : pvr_compute_queue_reopen(s->config.compute_queue);
        if (result < 0) { fail(s, PVR_GPU_SERVICE_COMPUTATION); return PVR_GPU_SERVICE_FAULT; }
        if (!result) return PVR_GPU_SERVICE_BUSY;
    }
    s->owner = m->client; ++s->epoch;
#ifdef PVR_GPU_PERFORMANCE
    if (s->config.performance_begin) {
        s->performance.clock = (struct pvr_gpu_clock){0};
        atomic_store_explicit(&s->performance.published, PVR_GPU_PERF_OWNER, memory_order_release);
    }
#endif
    atomic_store_explicit(&s->published_epoch, s->epoch, memory_order_release);
    if ((!reopening_queue && !deadline(s, r->timeout_us)) || !prepare(s)) return PVR_GPU_SERVICE_FAULT;
    return PVR_GPU_SERVICE_OK;
}
static enum pvr_gpu_service_result op_close(struct pvr_gpu_service *s, const struct pvr_gpu_service_message *m)
{
    if (!close_ready(s, 1)) return PVR_GPU_SERVICE_BUSY;
    for (struct pvr_compute_queue *q = compute_context(s); q; q = pvr_compute_queue_next(q)) {
        if (!q->retired && !pvr_compute_queue_clients_closed(q) && !pvr_compute_queue_close(q))
            return PVR_GPU_SERVICE_BUSY;
    }
    s->closed_owner = m->client; s->closed_epoch = s->epoch;
#ifdef PVR_GPU_PERFORMANCE
    if (s->config.performance_begin)
        atomic_store_explicit(&s->performance.published, PVR_GPU_PERF_OWNER, memory_order_release);
#endif
    if (!interrupt_mask(s)) { fail(s, PVR_GPU_SERVICE_INTERRUPT); return PVR_GPU_SERVICE_FAULT; }
    if (!deadline(s, m->request.timeout_us)) return PVR_GPU_SERVICE_FAULT;
    if (s->config.graphics) {
        if (!a733_gpu_graphics_memory_cleanup_records(s->config.graphics, s->graphics_cleanup_address,
                s->graphics_cleanup_type, &s->graphics_cleanup_count) ||
            (s->config.render && pvr_render_service_cleanup_prepare(s->config.render, s->deadline) != 1) ||
            pvr_compute_service_cleanup_begin(s->config.compute, s->deadline) != 1) {
            fail(s, PVR_GPU_SERVICE_GRAPHICS); return PVR_GPU_SERVICE_FAULT;
        }
        s->phase = PVR_GPU_SERVICE_DRAINING; return PVR_GPU_SERVICE_OK;
    }
    if (s->config.compute && !s->config.graphics && !s->config.render && !s->config.free_lists.count) {
        if (pvr_compute_service_cleanup_begin(s->config.compute, s->deadline) != 1) {
            fail(s, PVR_GPU_SERVICE_COMPUTATION); return PVR_GPU_SERVICE_FAULT;
        }
        s->phase = PVR_GPU_SERVICE_COMPUTE_CLEANUP; return PVR_GPU_SERVICE_OK;
    }
    if (s->config.free_lists.count) { s->phase = PVR_GPU_SERVICE_DRAINING; return PVR_GPU_SERVICE_OK; }
    return begin_stop(s) ? PVR_GPU_SERVICE_OK : PVR_GPU_SERVICE_FAULT;
}
static enum pvr_gpu_service_result execute_locked(struct pvr_gpu_service *s,
                                                  const struct pvr_gpu_service_message *m)
{
    const struct pvr_gpu_service_request *r = &m->request;
    int zero_timeout = r->operation == PVR_GPU_SERVICE_STATUS || r->operation == PVR_GPU_SERVICE_RENDER_OUTPUT ||
        r->operation == PVR_GPU_SERVICE_COMPUTE_OUTPUT || r->operation == PVR_GPU_SERVICE_COMPUTE_CANCEL;
    if (((unsigned)r->operation > PVR_GPU_SERVICE_DISPOSE && r->operation != PVR_GPU_SERVICE_QUEUE_CREATE &&
         r->operation != PVR_GPU_SERVICE_QUEUE_ATTACH && r->operation != PVR_GPU_SERVICE_QUEUE_DESTROY &&
         !(r->operation == PVR_GPU_SERVICE_PARK && s->config.park) &&
         !((r->operation == PVR_GPU_SERVICE_RENDER_REPLAY || r->operation == PVR_GPU_SERVICE_RENDER_OPEN) &&
           s->config.render_queue)) ||
        (zero_timeout ? r->timeout_us != 0 : (!r->timeout_us || r->timeout_us > INT64_MAX)))
        return PVR_GPU_SERVICE_INVALID;
    if (r->operation == PVR_GPU_SERVICE_STATUS)
        return s->phase == PVR_GPU_SERVICE_FAILED ? PVR_GPU_SERVICE_FAULT : PVR_GPU_SERVICE_OK;
    if (m->epoch != s->epoch) return PVR_GPU_SERVICE_INVALID;
    switch (r->operation) {
    case PVR_GPU_SERVICE_PARK: return op_park(s, m);
    case PVR_GPU_SERVICE_DISPOSE: return op_dispose(s, m);
    case PVR_GPU_SERVICE_OPEN:
    case PVR_GPU_SERVICE_RENDER_OPEN:
    case PVR_GPU_SERVICE_QUEUE_CREATE: return op_open(s, m);
    default: break;
    }
    if (s->owner != m->client) return PVR_GPU_SERVICE_DENIED;
    if (s->phase == PVR_GPU_SERVICE_FAILED) return PVR_GPU_SERVICE_FAULT;
    if (s->phase != PVR_GPU_SERVICE_READY || attaching_compute_context(s)) return PVR_GPU_SERVICE_BUSY;
    switch (r->operation) {
    case PVR_GPU_SERVICE_QUEUE_ATTACH:
    case PVR_GPU_SERVICE_QUEUE_DESTROY: {
        struct pvr_compute_queue *q = compute_context(s);
        if (!q || !pvr_compute_queue_attach_begin || !pvr_compute_queue_attach_poll ||
            !s->config.compute_heap || !pvr_compute_queue_clients_idle(q) ||
            (s->config.render_queue && a733_gpu_render_active(s->config.render_queue))) return PVR_GPU_SERVICE_BUSY;
#ifdef PVR_GPU_PERFORMANCE
        if (s->performance.ticket || performance_controlling(s)) return PVR_GPU_SERVICE_BUSY;
#endif
        if (!deadline(s, r->timeout_us)) return PVR_GPU_SERVICE_FAULT;
        if (r->operation == PVR_GPU_SERVICE_QUEUE_DESTROY)
            return pvr_compute_queue_destroy_begin && pvr_compute_queue_destroy_begin(q, s->deadline) ?
                PVR_GPU_SERVICE_OK : PVR_GPU_SERVICE_BUSY;
        return pvr_compute_queue_attach_begin(q, s->deadline) ? PVR_GPU_SERVICE_OK : PVR_GPU_SERVICE_INVALID;
    }
    case PVR_GPU_SERVICE_CLOSE: return op_close(s, m);
    case PVR_GPU_SERVICE_COMPUTE:
    case PVR_GPU_SERVICE_COMPUTE_OUTPUT:
    case PVR_GPU_SERVICE_COMPUTE_INPUT:
    case PVR_GPU_SERVICE_COMPUTE_CANCEL:
        return pvr_compute_service_exec_op ? pvr_compute_service_exec_op(s, m) : PVR_GPU_SERVICE_INVALID;
    case PVR_GPU_SERVICE_RENDER:
    case PVR_GPU_SERVICE_RENDER_OUTPUT:
    case PVR_GPU_SERVICE_DRAW:
    case PVR_GPU_SERVICE_TEXTURE:
        return pvr_render_service_exec_op ? pvr_render_service_exec_op(s, m) : PVR_GPU_SERVICE_INVALID;
    case PVR_GPU_SERVICE_RENDER_REPLAY:
#ifdef PVR_GPU_PERFORMANCE
        if (s->performance.ticket || performance_controlling(s)) return PVR_GPU_SERVICE_BUSY;
#endif
        return a733_gpu_render_begin(s->config.render_queue, m) ? PVR_GPU_SERVICE_OK : PVR_GPU_SERVICE_INVALID;
    default:
        return PVR_GPU_SERVICE_INVALID;
    }
}
/* Coarse progress identity of the controllers the worker advances. It only
 * decides whether another step may follow without waiting. A missed change
 * falls back to the worker's wait and never affects a protocol decision. */
static enum pvr_gpu_service_result execute(struct pvr_gpu_service *s,const struct pvr_gpu_service_message *m)
{
    struct pvr_compute_queue *q=s->config.compute_queue;
    if (q && s->config.job_irq_ack && !pvr_compute_fast_lock(q)) return PVR_GPU_SERVICE_BUSY;
    enum pvr_gpu_service_result result=execute_locked(s,m);
    if (q && s->config.job_irq_ack) pvr_compute_fast_unlock(q);
    return result;
}
static uint64_t progress(const struct pvr_gpu_service *s)
{
    const struct pvr_compute_service *c = s->config.compute;
    const struct pvr_render_service *r = s->config.render;
    const uint64_t values[] = {s->phase, s->start.phase, s->start.index, s->control.phase,
        s->control.health_done, s->stop.phase, s->stop.index, s->queue.serial, s->queue.host_read,
        s->queue.firmware_read, s->free_lists.phase,
        s->free_lists.stage, s->free_lists.list, s->free_lists.cursor, s->free_lists.request_count,
        s->graphics_cleanup_index,
        c ? c->phase : 0, c ? c->job.phase : 0, c ? c->client.phase : 0, c ? c->client.index : 0,
        c ? c->client.cursor : 0,
        r ? r->phase : 0, r ? r->checked : 0, r ? r->texture_cursor : 0, r ? r->pair.phase : 0,
        r ? r->geometry.phase : 0, r ? r->geometry.index : 0, r ? r->geometry.cursor : 0,
        r ? r->fragment.phase : 0, r ? r->fragment.index : 0, r ? r->fragment.cursor : 0,
        s->config.compute_queue ? pvr_compute_queue_progress(s->config.compute_queue) : 0,
        s->config.render_queue ? s->config.render_queue->phase : 0,
        s->config.render_queue ? s->config.render_queue->copied + s->config.render_queue->cleaned : 0};
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (unsigned i = 0; i < sizeof(values) / sizeof(*values); ++i)
        hash = (hash ^ values[i]) * UINT64_C(0x100000001b3);
    return hash;
}
/* Return 1 when the step progressed and another may follow at once. OPEN
 * preparation and disposal perform CPU-only work and never wait on the GPU. */
static int step_locked(struct pvr_gpu_service *s)
{
    enum pvr_gpu_service_phase phase = s->phase;
    uint64_t before = progress(s);
    advance_locked(s);
    if (s->phase == PVR_GPU_SERVICE_FAILED) return 0;
    /* A READY step whose control poll left events pending (the firmware
     * raised its interrupt again while the step drained them) keeps the
     * interrupt masked. Step again at once, as drm/imagination's interrupt
     * thread loops while pvr_fw_irq_pending(); sleeping masked would hide
     * completions until the masked retry timer. A rearm the GIC deferred
     * keeps that timer, which spaces its bounded attempts. */
    if (phase == PVR_GPU_SERVICE_READY && s->phase == PVR_GPU_SERVICE_READY && s->config.irq.mask &&
        s->irq_masked && !s->irq_fault && !s->irq_deferred && s->control.phase == PVR_GPU_CONTROL_READY)
        return 1;
#ifdef SUNSTONE_A733_OS
    if((s->phase==PVR_GPU_SERVICE_STARTING && s->start.wait.next_wait_us) ||
       (s->phase==PVR_GPU_SERVICE_STOPPING && s->stop.wait.next_wait_us))return 0;
#endif
    /* The next slot wake, interrupt or backup poll advances an idle queue. */
    if (phase == PVR_GPU_SERVICE_READY && s->phase == PVR_GPU_SERVICE_READY &&
        s->config.compute_queue && !s->irq_masked && !attaching_compute_context(s) &&
        !pvr_compute_queue_submitting(s->config.compute_queue) &&
        !(s->config.render_queue && a733_gpu_render_busy(s->config.render_queue))) return 0;
    /* A replay step reports its own progress: busy means it progressed and
     * does not wait for the firmware, whether or not the progress hash
     * covers what it changed. */
    if (phase == PVR_GPU_SERVICE_READY && s->phase == PVR_GPU_SERVICE_READY &&
        s->config.render_queue && a733_gpu_render_busy(s->config.render_queue)) return 1;
    if (phase == PVR_GPU_SERVICE_BUILDING || phase == PVR_GPU_SERVICE_PUBLISHING_GRAPHICS ||
        phase == PVR_GPU_SERVICE_PUBLISHING || phase == PVR_GPU_SERVICE_DISPOSING) return 1;
    return progress(s) != before;
}
static __attribute__((noinline)) int step(struct pvr_gpu_service *s)
{
    struct pvr_compute_queue *q = s->config.compute_queue;
    if (q && s->config.job_irq_ack && !pvr_compute_fast_lock(q)) return 0;
    int more = step_locked(s);
    if (q && s->config.job_irq_ack) pvr_compute_fast_unlock(q);
    return more;
}
unsigned pvr_gpu_service_quiesce(struct pvr_gpu_service *s,uint64_t end)
{
    if (!s || !s->initialized || !s->config.compute_queue || !s->config.park || !end) return 3;
    unsigned state=atomic_load_explicit(&s->quiesce.state,memory_order_acquire);
    if (state) return state;
    atomic_store_explicit(&s->config.compute_queue->final_close,1,memory_order_release);
    s->quiesce.deadline=end;
    atomic_store_explicit(&s->quiesce.state,1,memory_order_release);
    const struct pvr_gpu_service_message wake={.client=PVR_GPU_SERVICE_NO_CLIENT,.ticket=PVR_GPU_SERVICE_QUEUE_WAKE};
    /* A full request queue already wakes the worker. */
    (void)request_send(s,&wake,0);
    return 1;
}
/* The worker retains its authority over firmware, interrupts and power. A
 * fault stops this owner only; the OS collects it while other owners retire. */
static void quiesce_step(struct pvr_gpu_service *s)
{
    if (atomic_load_explicit(&s->quiesce.state,memory_order_acquire)!=1) return;
    uint64_t now;
    if (s->phase==PVR_GPU_SERVICE_FAILED || !sample(s,&now) || now>=s->quiesce.deadline) goto fault;
    /* Drain queued control requests before publishing the final proof. New
     * requests are refused by the worker while this request is active. */
    if (uxQueueMessagesWaiting(s->requests)) return;
    if (s->phase==PVR_GPU_SERVICE_COLD || s->phase==PVR_GPU_SERVICE_PARKED) {
        atomic_store_explicit(&s->quiesce.state,2,memory_order_release);
        vTaskSuspend(NULL);
        return;
    }
    struct pvr_gpu_service_message message={.client=s->owner,.epoch=s->epoch,
        .request={PVR_GPU_SERVICE_CLOSE,s->quiesce.deadline-now}};
    if (s->phase==PVR_GPU_SERVICE_READY) {
        if (attaching_compute_context(s)) return;
        for (struct pvr_compute_queue *q = compute_context(s); q; q = pvr_compute_queue_next(q)) {
            atomic_store_explicit(&q->final_close,1,memory_order_release);
            int drained = pvr_compute_queue_quiesce(q, &s->quiesce.abandoned);
            if (drained < 0) goto fault;
            if (!drained) return;
        }
    } else if (s->phase==PVR_GPU_SERVICE_STOPPED) {
        message.client=s->closed_owner;message.request.operation=PVR_GPU_SERVICE_PARK;
    } else return;
    enum pvr_gpu_service_result result=execute(s,&message);
    if (result==PVR_GPU_SERVICE_OK || result==PVR_GPU_SERVICE_BUSY) return;
fault:
    /* A producer can have failed while holding its transport lock. Preserve
     * that owner's state instead of aborting its queue concurrently. */
    {
        struct pvr_compute_queue *q=s->config.compute_queue;
        const int direct=s->config.job_irq_ack!=NULL;
        if(!direct||pvr_compute_fast_lock(q)){
            if(s->phase!=PVR_GPU_SERVICE_FAILED)fail(s,PVR_GPU_SERVICE_STOP);
            if(direct)pvr_compute_fast_unlock(q);
        }
    }
    atomic_store_explicit(&s->quiesce.state,3,memory_order_release);
    vTaskSuspend(NULL);
}
static int is_idle_phase(enum pvr_gpu_service_phase phase)
{
    return phase == PVR_GPU_SERVICE_COLD || phase == PVR_GPU_SERVICE_STOPPED ||
        phase == PVR_GPU_SERVICE_FAILED || phase == PVR_GPU_SERVICE_DISPOSED ||
        phase == PVR_GPU_SERVICE_RECONSTRUCTING || phase == PVR_GPU_SERVICE_PARKED;
}
/* Earliest deadline across in-flight compute, render, non-direct queue and free-list work. */
static uint64_t ready_work_deadline(struct pvr_gpu_service *s, int *busy)
{
    uint64_t earliest = UINT64_MAX;
    if (attaching_compute_context(s)) { *busy = 1; earliest = s->config.compute_queue->attach.deadline; }
    if (compute_polled(s)) { *busy = 1; if (s->config.compute->deadline < earliest) earliest = s->config.compute->deadline; }
    if (render_polled(s)) { *busy = 1; if (s->config.render->deadline < earliest) earliest = s->config.render->deadline; }
    if (s->config.render_queue && a733_gpu_render_active(s->config.render_queue)) {
        uint64_t now = s->last_now, wake = a733_gpu_render_wake(s->config.render_queue, now);
        *busy = 1; if (wake < earliest) earliest = wake;
    }
    uint64_t job;
    if (s->config.compute_queue && !s->config.job_irq_ack &&
        pvr_compute_queue_deadline(s->config.compute_queue, &job)) {
        *busy = 1; if (job < earliest) earliest = job;
    }
    if (s->config.free_lists.count && (s->free_lists.phase != PVR_FREE_LIST_IDLE || s->free_lists.request_count)) {
        uint64_t fl = free_list_deadline(s);
        *busy = 1; if (fl && fl < earliest) earliest = fl;
    }
    return earliest;
}
#ifndef SUNSTONE_A733_OS
static TickType_t ticks(uint64_t us)
{
    const uint64_t period = 1000000u / configTICK_RATE_HZ;
    uint64_t n = (us + period - 1) / period;
    return n ? (TickType_t)n : 1;
}
static TickType_t wait_ticks(struct pvr_gpu_service *s)
{
    if (atomic_load_explicit(&s->quiesce.state, memory_order_acquire) == 1) return 1;
#ifdef PVR_GPU_PERFORMANCE
    if (s->phase == PVR_GPU_SERVICE_READY && (s->performance.ticket || performance_controlling(s))) return ticks(1000);
#endif
    if (is_idle_phase(s->phase)) return portMAX_DELAY;
    if (s->phase != PVR_GPU_SERVICE_READY) return 1;
    if ((s->config.compute_queue && s->config.job_irq_ack) || (s->config.irq.mask && s->irq_masked)) return 1;
    int busy = 0;
    uint64_t earliest = ready_work_deadline(s, &busy);
    if (!busy) return s->config.irq.mask ? portMAX_DELAY : ticks(PVR_GPU_SERVICE_IDLE_POLL_US);
    uint64_t now, bound = PVR_GPU_SERVICE_JOB_POLL_US;
    if (sample(s, &now)) bound = earliest <= now ? 0 : earliest - now < bound ? earliest - now : bound;
    return ticks(bound);
}
static inline void worker_publish_phase(struct pvr_gpu_service *s) { (void)s; }
static int worker_yield_wait(struct pvr_gpu_service *s, struct pvr_gpu_service_message *m, int block)
{
    if (xQueueReceive(s->requests, m, block ? 1 : 0) == pdTRUE) return 1;
    if (!block) taskYIELD();
    return 0;
}
static int worker_idle_wait(struct pvr_gpu_service *s, struct pvr_gpu_service_message *m)
{
    int ready = s->phase == PVR_GPU_SERVICE_READY;
    TickType_t wait = wait_ticks(s);
    if (wait != portMAX_DELAY) ++*(ready ? &s->ready_timed_waits : &s->lifecycle_timed_waits);
    if (xQueueReceive(s->requests, m, wait) == pdTRUE) return 1;
    if (wait != portMAX_DELAY) ++*(ready ? &s->ready_wait_expiries : &s->lifecycle_wait_expiries);
    return 0;
}
#else
#define GPU_LIFECYCLE_RETRY_US UINT64_C(1000)
#define PVR_GPU_SERVICE_WAIT_CONTENTION UINT64_MAX
static uint64_t wait_deadline(struct pvr_gpu_service *s)
{
    uint64_t now = sunstone_deadline_now_us(), end = UINT64_MAX;
    unsigned closing = atomic_load_explicit(&s->quiesce.state, memory_order_acquire) == 1;
    if (closing) end = s->quiesce.deadline;
    if (s->phase != PVR_GPU_SERVICE_READY) {
        if (is_idle_phase(s->phase)) return closing ? end : 0;
        if (s->deadline < end) end = s->deadline;
        uint64_t pending = 0;
        if (s->phase == PVR_GPU_SERVICE_STARTING) pending = a733_gpu_wait_until(&s->start.wait, now, s->start.deadline);
        else if (s->phase == PVR_GPU_SERVICE_STOPPING) pending = a733_gpu_wait_until(&s->stop.wait, now, s->stop.deadline);
        if (!pending && s->config.next_wait) pending = SS_STACK_CALL(pvr_gpu_service_config.next_wait, s->config.next_wait)(s->config.context, now);
        if (pending) return pending < end ? pending : end;
        return now + GPU_LIFECYCLE_RETRY_US < end ? now + GPU_LIFECYCLE_RETRY_US : end;
    }
#ifdef PVR_GPU_PERFORMANCE
    if (s->performance.ticket || performance_controlling(s)) {
        if (s->performance.ticket && s->performance.deadline < end) end = s->performance.deadline;
        if (now + GPU_LIFECYCLE_RETRY_US < end) end = now + GPU_LIFECYCLE_RETRY_US;
    }
#endif
    if (compute_context(s) && s->config.job_irq_ack) {
        struct pvr_compute_queue *q = s->config.compute_queue;
        if (!pvr_compute_fast_lock(q)) {
            atomic_store_explicit(&q->owner_waiting, 1, memory_order_release);
            if (!atomic_load_explicit(&q->fast.locked, memory_order_acquire)) xTaskNotifyGive(s->worker);
            return PVR_GPU_SERVICE_WAIT_CONTENTION;
        }
        if (atomic_load_explicit(&q->fast.irq_error, memory_order_acquire)) {
            atomic_store_explicit(&q->fast.armed_deadline, 0, memory_order_release);
            pvr_compute_fast_unlock(q);
            xTaskNotifyGive(s->worker);
            return PVR_GPU_SERVICE_WAIT_CONTENTION;
        }
        for (struct pvr_compute_queue *c = q; c; c = pvr_compute_queue_next(c)) {
            if (!atomic_load(&c->fast.enabled)) continue;
            const uint32_t complete = atomic_load_explicit(&c->fast.completed, memory_order_acquire);
            const uint32_t submitted = atomic_load_explicit(&c->fast.submitted, memory_order_acquire);
            uint64_t job_end = 0;
            unsigned collectable = 0;
            if (c->fast.capacity) {
                /* Consecutive serials 1, 2, ... occupy slot (serial - 1) % capacity with
                 * non-decreasing deadlines, so slot (complete % capacity) gives the
                 * earliest uncompleted deadline in O(1), independent of ring capacity. */
                const struct pvr_compute_fast_entry *next = &c->fast.entry[complete % c->fast.capacity];
                if (next->serial == complete + 1 && !next->fault) {
                    job_end = next->deadline;
                } else if (submitted > complete) {
                    uint32_t span = submitted - complete;
                    if (span > c->fast.capacity) span = c->fast.capacity;
                    for (uint32_t k = 0; k < span; ++k) {
                        const struct pvr_compute_fast_entry *e =
                            &c->fast.entry[(complete + k) % c->fast.capacity];
                        if (e->serial > complete && !e->fault && (!job_end || e->deadline < job_end))
                            job_end = e->deadline;
                    }
                }
                if (closing && c->fast.used) {
                    const uint32_t in_flight = submitted > complete ? submitted - complete : 0u;
                    if (!job_end || c->fast.used > in_flight) collectable = 1;
                }
            }
            atomic_store_explicit(&c->fast.armed_deadline, job_end, memory_order_release);
            if (collectable) {
                pvr_compute_fast_unlock(q);
                xTaskNotifyGive(s->worker);
                return PVR_GPU_SERVICE_WAIT_CONTENTION;
            }
            if (job_end && job_end < end) end = job_end;
        }
        pvr_compute_fast_unlock(q);
    }
    int busy = 0;
    uint64_t work = ready_work_deadline(s, &busy);
    if (work < end) end = work;
    if (s->irq_masked || !s->config.irq.mask) {
        uint64_t retry = now + (s->config.irq.mask ? GPU_LIFECYCLE_RETRY_US : PVR_GPU_SERVICE_IDLE_POLL_US);
        if (retry < end) end = retry;
    }
    return end == UINT64_MAX ? 0 : end;
}
static __attribute__((noinline)) int wait_request(struct pvr_gpu_service *s, struct pvr_gpu_service_message *m, uint64_t until)
{
    if (xQueueReceive(s->requests, m, 0) == pdTRUE) return 1;
    int result;
    if (until == PVR_GPU_SERVICE_WAIT_CONTENTION) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        result = SUNSTONE_DEADLINE_NOTIFIED;
    } else if (until) {
        result = sunstone_deadline_wait_until(until);
    } else {
        uint64_t began = sunstone_deadline_now_us();
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        uint64_t ended = sunstone_deadline_now_us();
        if (ended < began || UINT64_MAX - s->idle_wait_us < ended - began) s->idle_wait_us = UINT64_MAX;
        else s->idle_wait_us += ended - began;
        result = SUNSTONE_DEADLINE_NOTIFIED;
    }
    if (result == SUNSTONE_DEADLINE_ERROR) { fail(s, PVR_GPU_SERVICE_CLOCK); return 0; }
    if (result == SUNSTONE_DEADLINE_EXPIRED) ++s->deadline_wakes;
    else ++s->event_wakes;
    if (!until && !uxQueueMessagesWaiting(s->requests)) ++s->idle_wakes;
    return xQueueReceive(s->requests, m, 0) == pdTRUE;
}
static inline void worker_publish_phase(struct pvr_gpu_service *s) { publish_phase(s); }
static int worker_yield_wait(struct pvr_gpu_service *s, struct pvr_gpu_service_message *m, int block)
{
    if (block) return wait_request(s, m, sunstone_deadline_now_us() + PVR_GPU_SERVICE_CPU_RUN_US);
    if (xQueueReceive(s->requests, m, 0) == pdTRUE) return 1;
    taskYIELD();
    return 0;
}
static int worker_idle_wait(struct pvr_gpu_service *s, struct pvr_gpu_service_message *m)
{ return wait_request(s, m, wait_deadline(s)); }
#endif
/* Steps that progress continue while nothing is queued, for at most
 * PVR_GPU_SERVICE_BURST_US. Return 1 when CPU work remains. */
static int burst(struct pvr_gpu_service *s, uint64_t *start)
{
    uint64_t now;
    int clocked = sample(s, start), more = step(s);
    if (!clocked) *start = s->last_now;
    while (more && clocked && !uxQueueMessagesWaiting(s->requests) &&
           sample(s, &now) && now - *start < PVR_GPU_SERVICE_BURST_US) more = step(s);
    return more;
}
static void worker(void *argument)
{
    struct pvr_gpu_service *s = argument;
    uint64_t level, stack;
    __asm__ volatile("mrs %0, CurrentEL\n mrs %1, spsel" : "=r"(level), "=r"(stack));
    configASSERT(level == 4);
#if configNUMBER_OF_CORES > 1
    configASSERT(stack == 0);
#else
    (void)stack;
#endif
#ifdef SUNSTONE_A733_OS
    configASSERT(sunstone_deadline_register());
#endif
    for (;;) {
        struct pvr_gpu_service_message message;
        uint64_t started, before = progress(s);
        int more = burst(s, &started);
        quiesce_step(s);
        if (progress(s) != before) worker_publish_phase(s);
        if (more) {
            int block = 0;
            if (submitting(s)) s->yield_running = 0;
            else {
                if (!s->yield_running) { s->yield_running = 1; s->yield_start = started; }
                uint64_t run = s->last_now - s->yield_start;
                if (run > s->longest_yield_us) s->longest_yield_us = run;
                if (run >= PVR_GPU_SERVICE_CPU_RUN_US) { s->yield_running = 0; ++s->yield_blocks; block = 1; }
            }
            if (!worker_yield_wait(s, &message, block)) continue;
        } else {
            s->yield_running = 0;
            if (!worker_idle_wait(s, &message)) continue;
        }
        if (message.client == PVR_GPU_SERVICE_NO_CLIENT && !message.ticket) {
            pvr_gpu_service_irq_lock(s);
            s->irq_wake_pending = 0;
            pvr_gpu_service_irq_unlock(s);
            continue;
        }
        if (message.client == PVR_GPU_SERVICE_NO_CLIENT && message.ticket == PVR_GPU_SERVICE_QUEUE_WAKE &&
            s->config.compute_queue) { pvr_compute_queue_wake(s->config.compute_queue); continue; }
        configASSERT(message.client < s->client_count && message.ticket);
        struct pvr_gpu_service_reply reply = {.ticket = message.ticket};
#ifdef PVR_GPU_PERFORMANCE
        if (message.request.operation == PVR_GPU_SERVICE_PERFORMANCE &&
            !atomic_load_explicit(&s->quiesce.state, memory_order_acquire)) {
            reply.result = performance_start(s, &message);
            if (reply.result == PVR_GPU_SERVICE_OK) continue;
            reply.performance_status = reply.result == PVR_GPU_SERVICE_FAULT ? A733_PERF_FAILED : A733_PERF_REFUSED;
        } else
#endif
        reply.result = atomic_load_explicit(&s->quiesce.state, memory_order_acquire) ?
            PVR_GPU_SERVICE_DENIED : execute(s, &message);
        reply.phase = s->phase; reply.error = s->error; reply.epoch = s->epoch;
        reply.owns_session = s->owner == message.client;
        reply.start_error = s->start.error; reply.control_error = s->control.error;
        reply.stop_error = s->stop.error;
        if (s->config.graphics) reply.graphics_phase = s->config.graphics->phase;
        reply.free_list_error = s->free_lists.error; reply.free_list_pending = s->free_lists.request_count;
        if (pvr_render_service_fill_reply) pvr_render_service_fill_reply(s, &message, &reply);
        if (pvr_compute_service_fill_reply) pvr_compute_service_fill_reply(s, &message, &reply);
        configASSERT(xQueueSend(s->clients[message.client].replies, &reply, 0) == pdTRUE);
        worker_publish_phase(s);
    }
}
int pvr_gpu_service_init(struct pvr_gpu_service *s, const struct pvr_gpu_service_config *c,
                         UBaseType_t priority, UBaseType_t affinity, void *table, size_t bytes)
{
    const size_t entry = sizeof(struct pvr_gpu_service_client) + sizeof(struct pvr_gpu_service_message);
    const size_t wakes = 2 * sizeof(struct pvr_gpu_service_message);
    if (!a733_span_excl_nonempty(table, bytes) || (uintptr_t)table % _Alignof(struct pvr_gpu_service_client) ||
        bytes <= wakes || (bytes - wakes) % entry) return 0;
    size_t count = (bytes - wakes) / entry;
    if (count > PVR_GPU_SERVICE_NO_CLIENT || (UBaseType_t)(count + 2) != count + 2) return 0;
    if (!s || instance || s->initialized || !c || !priority || priority >= configMAX_PRIORITIES ||
        !affinity || (affinity >> configNUMBER_OF_CORES) ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED ||
        (!!c->job_irq_ack != !!c->job_now) || (c->job_irq_ack &&
            (!c->compute_queue || !c->irq.mask || !pvr_compute_fast_snapshot || !pvr_compute_fast_poll)) ||
        (c->job_kick && !c->job_irq_ack) ||
        ((c->compute || c->compute_queue) && !c->compute_mode) ||
        (!!c->power.begin != !!c->power.poll) || (!!c->enable == !!c->power.begin) ||
        !c->queue.read || !c->queue.write || !c->queue.barrier || !c->queue.kick ||
        !c->start.now || !c->start.read || !c->start.write || !c->start.started || !c->start.publish ||
        c->control.now != c->start.now || !c->control.read32 || !c->control.write32 || !c->control.compat ||
        c->stop.now != c->start.now || !c->stop.read || !c->stop.write ||
        !c->stop.sync_write || !c->stop.sync_read || !c->stop.isolate ||
        (!!c->irq.mask != !!c->irq.rearm) || !allocations(s, c, table, bytes)) return 0;
#ifdef PVR_GPU_PERFORMANCE
    if(c->performance_begin && (!c->compute_queue || c->compute || c->render || c->free_lists.count ||
        !c->performance_poll || !c->performance_rate || !c->performance_client ||
        c->performance_client>=count || !c->performance_clock.now ||
        !c->performance_clock.sync_write || !c->performance_clock.sync_read ||
        !c->performance_clock.power_state || !c->performance_clock.publish))return 0;
    atomic_init(&s->performance.published,0);
#endif
    s->config = *c; s->owner = PVR_GPU_SERVICE_NO_CLIENT; s->irq_masked = 1;
    s->client_count = (unsigned)count;
    s->clients = table;
    memset(s->clients, 0, count * sizeof(*s->clients));
    s->requests = xQueueCreateStatic(PVR_GPU_SERVICE_REQUESTS(count), sizeof(struct pvr_gpu_service_message),
                                     (uint8_t *)table + count * sizeof(*s->clients), &s->request_state);
    configASSERT(s->requests);
    for (unsigned i = 0; i < s->client_count; ++i) {
        struct pvr_gpu_service_client *client = &s->clients[i];
        client->replies = xQueueCreateStatic(1, sizeof(struct pvr_gpu_service_reply),
                                            client->reply_storage, &client->reply_state);
        configASSERT(client->replies);
    }
#ifdef SUNSTONE_A733_OS
    const uint32_t worker_words = OS_TASK_STACK_WORDS(worker, PVR_GPU_SERVICE_STACK_WORDS);
    StackType_t *worker_stack = os_guarded_task_stack(worker_words);
    if (!worker_stack) return 0;
#else
    const uint32_t worker_words = PVR_GPU_SERVICE_STACK_WORDS;
    StackType_t *worker_stack = s->worker_stack;
#endif
    instance = s; s->initialized = 1; creating_worker = 1;
#if configNUMBER_OF_CORES > 1
    s->worker = xTaskCreateStaticAffinitySet(worker, "gpu-service", worker_words,
        s, priority, worker_stack, &s->worker_state, affinity);
#else
    s->worker = xTaskCreateStatic(worker, "gpu-service", worker_words,
        s, priority, worker_stack, &s->worker_state);
#endif
    creating_worker = 0; configASSERT(s->worker); return 1;
}
int pvr_gpu_service_bind(struct pvr_gpu_service *s, unsigned slot, TaskHandle_t task)
{
    if (!s || s != instance || !s->initialized || slot >= s->client_count || !task ||
        task == s->worker || s->clients[slot].task ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    for (unsigned i = 0; i < s->client_count; ++i)
        if (s->clients[i].task == task) return 0;
    s->clients[slot].task = task; return 1;
}
struct pvr_gpu_service_client *pvr_gpu_service_caller(struct pvr_gpu_service *s, unsigned *slot)
{
    if (!s || s != instance || !s->initialized ||
        xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) return NULL;
    TaskHandle_t task = xTaskGetCurrentTaskHandle();
    for (unsigned i = 0; i < s->client_count; ++i)
        if (s->clients[i].task == task) { *slot = i; return &s->clients[i]; }
    return NULL;
}
uint64_t pvr_gpu_service_epoch(const struct pvr_gpu_service *s)
{ return s && s == instance ? atomic_load_explicit(&s->published_epoch, memory_order_acquire) : 0; }
int pvr_gpu_service_enqueue(struct pvr_gpu_service *s, struct pvr_gpu_service_client *c,
    struct pvr_gpu_service_message *m, TickType_t wait, uint64_t *ticket)
{
    if (!c || c->pending || c->next_ticket == UINT64_MAX) return 0;
    m->ticket = c->next_ticket + 1;
    c->pending = m->ticket;
    if (request_send(s, m, wait) != pdTRUE) { c->pending = 0; return 0; }
    c->next_ticket = m->ticket; *ticket = m->ticket;
    return 1;
}
#ifdef SUNSTONE_A733_OS
extern unsigned sunstone_deadline_notify_index(void);
int pvr_gpu_service_wait_event(struct pvr_gpu_service *s, uint64_t sequence, uint64_t until)
{
    unsigned slot;
    struct pvr_gpu_service_client *c = pvr_gpu_service_caller(s, &slot); (void)slot;
    if (!c || !until) return SUNSTONE_DEADLINE_ERROR;
    taskENTER_CRITICAL();
    c->event_index = sunstone_deadline_notify_index();
    atomic_store_explicit(&c->event_waiting, 1, memory_order_seq_cst);
    c->event_gave = 0;
    int changed = sequence != atomic_load_explicit(&s->event_sequence, memory_order_seq_cst);
    if (changed) atomic_store_explicit(&c->event_waiting, 0, memory_order_release);
    taskEXIT_CRITICAL();
    if (changed) return SUNSTONE_DEADLINE_NOTIFIED;
    int result = sunstone_deadline_task_wait_until(until, c->event_index);
    taskENTER_CRITICAL();
    atomic_store_explicit(&c->event_waiting, 0, memory_order_release);
    if (c->event_gave) (void)ulTaskNotifyTakeIndexed(c->event_index, pdTRUE, 0);
    c->event_gave = 0;
    taskEXIT_CRITICAL();
    return result;
}
#endif
#ifdef PVR_GPU_PERFORMANCE
unsigned pvr_gpu_service_performance_state(const struct pvr_gpu_service *s)
{
    return s && s == instance && s->initialized && s->config.performance_begin ?
        atomic_load_explicit(&s->performance.published, memory_order_acquire) : 0;
}
int pvr_gpu_service_performance(struct pvr_gpu_service *s, enum a733_perf_action action, uint32_t value,
    uint64_t deadline, uint64_t limit, uint64_t *ticket)
{
    unsigned slot;
    struct pvr_gpu_service_client *c = pvr_gpu_service_caller(s, &slot);
    if (!c || atomic_load_explicit(&s->quiesce.state, memory_order_acquire) ||
        !ticket || !s->config.performance_begin || slot != s->config.performance_client ||
        !deadline || deadline > limit) return 0;
    struct pvr_gpu_service_message m = {.request = {PVR_GPU_SERVICE_PERFORMANCE, deadline},
        .epoch = pvr_gpu_service_epoch(s), .client = slot,
        .performance_limit = limit, .performance_action = action, .performance_value = value};
    return pvr_gpu_service_enqueue(s, c, &m, 0, ticket);
}
#endif
int pvr_gpu_service_send_epoch(struct pvr_gpu_service *s, uint64_t epoch, const struct pvr_gpu_service_request *r,
                               TickType_t wait, uint64_t *ticket)
{
    if (!r || !ticket || wait == portMAX_DELAY || r->operation == PVR_GPU_SERVICE_PERFORMANCE ||
        r->operation == PVR_GPU_SERVICE_COMPUTE_INPUT || r->operation == PVR_GPU_SERVICE_DRAW ||
        r->operation == PVR_GPU_SERVICE_TEXTURE) return 0;
    unsigned slot; struct pvr_gpu_service_client *c = pvr_gpu_service_caller(s, &slot);
    if (!c || atomic_load_explicit(&s->quiesce.state, memory_order_acquire)) return 0;
    struct pvr_gpu_service_message message = {.request = *r, .epoch = epoch, .client = slot};
    return pvr_gpu_service_enqueue(s, c, &message, wait, ticket);
}
int pvr_gpu_service_send(struct pvr_gpu_service *s, const struct pvr_gpu_service_request *r,
                         TickType_t wait, uint64_t *ticket)
{ return pvr_gpu_service_send_epoch(s, pvr_gpu_service_epoch(s), r, wait, ticket); }
int pvr_gpu_service_collect(struct pvr_gpu_service *s, uint64_t ticket,
                            struct pvr_gpu_service_reply *reply, TickType_t wait)
{
    if (!reply || !ticket || wait == portMAX_DELAY) return 0;
    unsigned slot; struct pvr_gpu_service_client *c = pvr_gpu_service_caller(s, &slot); (void)slot;
    if (!c || c->pending != ticket) return 0;
    struct pvr_gpu_service_reply value;
    if (xQueueReceive(c->replies, &value, wait) != pdTRUE) return 0;
    configASSERT(value.ticket == ticket); c->pending = 0; *reply = value; return 1;
}
