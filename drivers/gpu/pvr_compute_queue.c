/* Unified PowerVR compute queue: queued worker-polled and direct caller-submitted
 * paths share slot init, admission, staging, cache maintenance, CCCB encoding,
 * completion validation, fault latching, and recovery. */
#include "sunstone_accel_obs.h"
#include "pvr_compute_queue.h"
#include "pvr_gpu_service.h"
#include "gpu_queue_dispatch_probe.h"
#include "pvr_internal.h"
#include "a733_gpu_queue.h"
#include "a733_mmio.h"
#include "a733_range.h"
#include "aarch64_device_memory.h"
#include "pvr_compute_job.h"
#include "pvr_gpu_crumb.h"
#include "pvr_gpu_events.h"
#include "sunstone_crumb.h"
#include "sunstone_latency.h"
#include <string.h>

extern const unsigned char __start_sunstone_gpu_program[];
extern const unsigned char __stop_sunstone_gpu_program[];
extern int a733_gpu_backend_stopped(const void *, const struct pvr_gpu_service *);

enum { CONTEXT, STATE, CONTROL, RING, VM, TIMELINE };
#define PAGE UINT32_C(4096)

int pvr_compute_queue_client_view(struct pvr_compute_queue *q, unsigned client,
    struct pvr_compute_queue_client_view *out)
{
    if (!q || !out || client >= q->client_count) return 0;
    struct pvr_compute_queue_client *c = &q->clients[client];
    if (!c->completions) return 0;
    *out = (struct pvr_compute_queue_client_view){c->completions, &c->slot_state,
        &c->client_owed, &c->sequence, &c->not_after, &c->slot};
    return 1;
}
int pvr_compute_queue_clients_idle(struct pvr_compute_queue *q)
{
    if (!q || !q->client_count) return 0;
    for (unsigned i = 0; i < q->client_count; ++i) {
        const struct pvr_compute_queue_client *c = &q->clients[i];
        unsigned state = atomic_load(&c->slot_state);
        if ((state != PVR_COMPUTE_QUEUE_IDLE && state != PVR_COMPUTE_QUEUE_CLOSED) ||
            atomic_load(&c->client_owed) || !c->completions || uxQueueMessagesWaiting(c->completions)) return 0;
    }
    return 1;
}
static int client_in_state(const struct pvr_compute_queue *q, unsigned state)
{
    for (unsigned i = 0; i < q->client_count; ++i)
        if (atomic_load(&q->clients[i].slot_state) == state) return 1;
    return 0;
}
int pvr_compute_queue_clients_closed(const struct pvr_compute_queue *q)
{
    if (!q || !q->client_count) return 0;
    for (unsigned i = 0; i < q->client_count; ++i)
        if (atomic_load(&q->clients[i].slot_state) != PVR_COMPUTE_QUEUE_CLOSED) return 0;
    return 1;
}
int pvr_compute_queue_clients_owed(const struct pvr_compute_queue *q)
{
    if (q && atomic_load(&q->attached_owed)) return 1;
    for (unsigned i = 0; i < q->client_count; ++i)
        if (atomic_load(&q->clients[i].client_owed)) return 1;
    return 0;
}

/* ---- Shared ring I/O, barriers, cache maintenance, staging, and faults ---- */
static inline uint32_t read_nc32_acquire(const volatile void *addr)
{
    /* Arm ARM B2.3 / Linux dma_rmb() (arch/arm64/include/asm/io.h): DMB OSHLD
     * orders a Normal-NC firmware load before later CPU reads or ring reuse. */
#if defined(__aarch64__)
    return a733_mmio_read32_dmb_oshld_after((uintptr_t)addr);
#elif defined(__arm__)
    return a733_mmio_read32_dsb_sy_after((uintptr_t)addr);
#else
    uint32_t v = a733_mmio_read32((uintptr_t)addr);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return v;
#endif
}
static uint32_t timeline(const struct pvr_compute_queue *q)
{ return *(const volatile uint32_t *)q->firmware[TIMELINE].storage.cpu; }
static int ring_now(void *ctx, uint64_t *now)
{ return pvr_gpu_service_now(((struct pvr_compute_queue *)ctx)->service, now); }
static int ring_read(void *ctx, enum pvr_cccb_region r, uint32_t off, void *out, size_t n)
{
    struct pvr_compute_queue *q = ctx;
    if (r != PVR_CCCB_CONTROL || n != 4 || (off & 3) || off >= PVR_CCCB_CONTROL_BYTES) return 0;
    uint32_t v = read_nc32_acquire((const unsigned char *)q->firmware[CONTROL].storage.cpu + off);
    memcpy(out, &v, 4);
    return 1;
}
static int ring_write(void *ctx, enum pvr_cccb_region r, uint32_t off, const void *in, size_t n)
{
    struct pvr_compute_queue *q = ctx;
    size_t limit = r == PVR_CCCB_CONTROL ? PVR_CCCB_CONTROL_BYTES : q->client.size;
    if ((unsigned)r > PVR_CCCB_COMMANDS || !n || off > limit || n > limit - off ||
        (r == PVR_CCCB_CONTROL && q->phase != PVR_COMPUTE_QUEUE_FORMAT)) return 0;
    volatile unsigned char *d =
        (volatile unsigned char *)q->firmware[r == PVR_CCCB_CONTROL ? CONTROL : RING].storage.cpu + off;
    const unsigned char *s = in;
    if (!((off | n) & 7)) {
        for (size_t i = 0; i < n; i += 8) {
            uint64_t v; __builtin_memcpy(&v, s + i, 8); *(volatile uint64_t *)(d + i) = v;
        }
    } else for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return 1;
}
static int ring_barrier(void *ctx, enum pvr_ccb_barrier kind)
{
    (void)ctx;
    if ((unsigned)kind > PVR_CCB_DEVICE_COMPLETE) return 0;
    /* Arm ARM B2.3 / Linux drivers/gpu/drm/imagination/pvr_cccb.c: dma_wmb()
     * (DMB OSHST) orders Normal-NC CCCB bytes before the Normal-NC KCCB KICK;
     * dma_rmb() (DMB OSHLD) orders cursor reads; DSB SY guards Device MMIO. */
#if defined(__aarch64__)
    if (kind == PVR_CCB_ACQUIRE) __asm__ volatile("dmb oshld" ::: "memory");
    else if (kind == PVR_CCB_RELEASE) __asm__ volatile("dmb oshst" ::: "memory");
    else a733_mmio_dsb_sy();
#elif defined(__arm__)
    a733_mmio_dsb_sy();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    return 1;
}
/* Return the prior fault, or zero if this caller claimed it. The worker
 * needs the cause even while the IRQ is still publishing the diagnostics
 * through irq_error. Only a timeout can identify a guilty job. */
static unsigned latch_fault(struct pvr_compute_queue *q, unsigned error, uint32_t input, unsigned line)
{
    unsigned prior = 0;
    if (!atomic_compare_exchange_strong_explicit(&q->fast.fault_claimed, &prior, error,
            memory_order_acq_rel, memory_order_relaxed)) return prior;
    q->fast.fault_observed = input;
    q->fast.fault_submitted = atomic_load_explicit(&q->fast.submitted, memory_order_acquire);
    q->fast.fault_line = line;
    if (error == GPU_QUEUE_HANG) q->fast.guilty = input;
    atomic_store_explicit(&q->fast.irq_error, error, memory_order_release);
    return 0;
}
static int fast_fail(struct pvr_compute_queue *q, unsigned detail, uint32_t input, unsigned line)
{
    unsigned prior = latch_fault(q, detail, input, line);
    if (!prior)
        pvr_gpu_crumb_fail(PVR_GPU_CRUMB_QUEUE, detail, line, input, PVR_GPU_CRUMB_HERE());
    q->error = prior ? prior : detail;
    return GPU_QUEUE_FAULT;
}
#define FAST_FAIL(q, d, i) fast_fail((q), (d), (i), __LINE__)
static int fault(struct pvr_compute_queue *q, unsigned detail) { q->error = detail; return -1; }
static int queue_now(struct pvr_compute_queue *q, int direct, uint64_t *now)
{
    if (!direct) return pvr_gpu_service_now(q->service, now) == 1;
    if (!q->service->config.job_now(q->service->config.context, now) || *now < q->fast.last_now) return 0;
    q->fast.last_now = *now;
    return 1;
}
static int cache_range(const struct gpu_queue_lease_info *l, uint64_t off, uint64_t bytes, int output)
{
    if (!bytes || (l->access & SS_ACCESS_UNCACHED) ||
        (output ? !(l->access & SS_ACCESS_GPU_WRITE) : !(l->access & SS_ACCESS_WRITE))) return 1;
    uint64_t first = off & ~UINT64_C(63), end = (off + bytes + 63) & ~UINT64_C(63);
    return aarch64_device_cache(output ? AARCH64_CACHE_CLEAN_INVALIDATE : AARCH64_CACHE_CLEAN,
        (uintptr_t)(l->address + first), (size_t)(end - first));
}
static int maintain(const struct pvr_compute_queue *q, const struct gpu_queue_binding *binding,
    unsigned count, int output)
{
    for (unsigned i = 0; i < count; ++i)
        if (!cache_range(&q->lease[binding[i].lease], binding[i].sync_offset, binding[i].sync_bytes, output)) return 0;
    return 1;
}
static int timely(uint64_t kicked, uint64_t completed, uint64_t deadline)
{
    return completed >= kicked && completed < deadline;
}
static int finish_job_output(struct pvr_compute_queue *q, const struct gpu_queue_binding *binding, unsigned count,
    uint64_t kicked, uint64_t completed, uint64_t deadline, uint32_t *duration_out)
{
    if (!timely(kicked, completed, deadline)) return GPU_QUEUE_HANG;
    if (!maintain(q, binding, count, 1)) return GPU_QUEUE_MAINTENANCE;
    ++q->completed_jobs;
    if (q->transport_owner) ++q->transport_owner->completed_jobs;
    *duration_out = (uint32_t)(completed - kicked);
    return 0;
}
static void init_slot_pds(struct pvr_compute_queue *q, unsigned char *slot, uint64_t gpu,
    unsigned index, uint64_t b0)
{
    const uint32_t zero[3] = {0, 0, 0};
    pvr_compute_job_grid_pds_abi(slot, q->abi, q->task_word, zero,
        q->abi == GPU_QUEUE_ABI_GRID_INLINE ? 0 : gpu + PVR_COMPUTE_QUEUE_ARGUMENTS, b0);
    pvr_compute_job_fence_pds(slot + PVR_COMPUTE_QUEUE_FENCE);
    q->fast.entry[index].binding0 = b0;
}
struct payload_dirty {
    unsigned char *page;
    unsigned bytes;
    int line0, line1, cdm;
};
static int clean_payload(const struct payload_dirty *d)
{
    if ((d->line0 || d->line1) && !aarch64_device_cache(AARCH64_CACHE_CLEAN,
            (uintptr_t)d->page + (d->line0 ? 0 : 64), d->line0 && d->line1 ? 128 : 64)) return 0;
    unsigned start = d->cdm ? PVR_COMPUTE_QUEUE_CDM : PVR_COMPUTE_QUEUE_ARGUMENTS;
    unsigned bytes = (PVR_COMPUTE_QUEUE_ARGUMENTS - start + d->bytes + 63) & ~63u;
    return !bytes || aarch64_device_cache(AARCH64_CACHE_CLEAN, (uintptr_t)d->page + start, bytes);
}
/* Unified admission, pre/post-stage deadline check, slot encoding and cache maintenance.
 * Returns: 0 = staged (now/deadline filled when !direct), >0 = refused detail, -1 = service fault, -2 = cache fault. */
static int prepare_job(struct pvr_compute_queue *q, unsigned client, unsigned slot_index,
    unsigned char *page, uint64_t gpu, const struct gpu_queue_job *job, int direct,
    uint64_t *now_out, uint64_t *deadline_out, struct payload_dirty *dirty_out)
{
    unsigned detail = direct ? GPU_QUEUE_NO_DETAIL : pvr_compute_queue_admit_job(q, client, job, 1, 0);
    uint64_t now = 0;
    if (!direct || job->not_after_us) {
        if (!queue_now(q, direct, &now)) return -1;
        if (job->not_after_us && now >= job->not_after_us) detail = GPU_QUEUE_DEADLINE;
    }
    if (detail) return (int)detail;
    struct pvr_compute_fast_entry *slot = &q->fast.entry[slot_index];
    const struct gpu_queue_binding *bindings = gpu_queue_job_bindings(job);
    uint64_t b0 = q->lease[bindings[0].lease].address + bindings[0].address;
    int ptr_chg = slot->binding0 != b0;
    int grid_changed = memcmp(slot->groups, job->groups, sizeof(job->groups));
    int grp_chg = q->coefficients == 7 && grid_changed;
    const int inline_block = q->abi == GPU_QUEUE_ABI_GRID_INLINE;
    if (ptr_chg || grp_chg) {
        if (!direct) {
            const uint32_t zero[3] = {0, 0, 0};
            pvr_compute_job_grid_pds_abi(page, q->abi, q->task_word, q->coefficients == 7 ? job->groups : zero,
                inline_block ? 0 : gpu + PVR_COMPUTE_QUEUE_ARGUMENTS, b0);
        } else {
            if (ptr_chg) *(uint64_t *)(page + 96) = b0;
            if (grp_chg) for (unsigned i = 0; i < 3; ++i) *(uint32_t *)(page + 48 + 4 * i) = job->groups[i];
        }
        slot->binding0 = b0;
    }
    unsigned bytes = 0;
    if (inline_block) {
        (void)pvr_compute_job_grid_inline(page, q->lease, job);
    } else {
        unsigned char *args = page + PVR_COMPUTE_QUEUE_ARGUMENTS;
        for (unsigned i = 1; i < job->bindings; ++i)
            pvr_put64(args + 8 * (i - 1), q->lease[bindings[i].lease].address + bindings[i].address);
        bytes = 8 * (job->bindings - 1) + job->argument_bytes;
        memcpy(args + 8 * (job->bindings - 1), gpu_queue_job_arguments(job), job->argument_bytes);
    }
    /* The GPU can only read the slot. Its program and addresses stay fixed.
     * Zeroed group counts force the first encode because admission rejects zero. */
    const int cdm = grid_changed || slot->cdm_linked;
    if (cdm) {
        uint32_t pds = (uint32_t)(gpu - UINT64_C(0xda00000000));
        (void)pvr_compute_job_grid_cdm_data(page + PVR_COMPUTE_QUEUE_CDM, pds, pds + PVR_COMPUTE_QUEUE_FENCE,
            job->groups, q->common_words, pvr_compute_job_pds_data_units(q->abi));
        memcpy(slot->groups, job->groups, sizeof(job->groups));
        slot->cdm_linked = 0;
    }
    if (!maintain(q, bindings, job->bindings, 0)) return -2;
    const struct payload_dirty dirty = {page, bytes, grp_chg, ptr_chg || inline_block, cdm};
    if (direct) {
        if (dirty_out) *dirty_out = dirty;
        return 0;
    }
    if (!clean_payload(&dirty)) return -2;
    if (!queue_now(q, 0, &now)) return -1;
    if (job->not_after_us && now >= job->not_after_us) return GPU_QUEUE_DEADLINE;
    if (!a733_deadline_after(now, q->job_us, deadline_out)) return -1;
    *now_out = now;
    return 0;
}
static void prepare_commands(struct pvr_compute_queue *q, uint64_t gpu, uint32_t ext_ref,
    uint32_t int_ref, uint32_t serial, struct pvr_cccb_command out[2])
{
    /* q->command and q->update's timeline address are built once at context
     * creation/activation; each kick patches only the CDM base and serial. */
    pvr_put64(q->command + 40, gpu + PVR_COMPUTE_QUEUE_CDM);
    pvr_put32(q->update + 4, serial);
    out[0] = (struct pvr_cccb_command){PVR_CCB_MAGIC | PVR_CCCB_TASK | 205u, 96, ext_ref, int_ref, q->command};
    out[1] = (struct pvr_cccb_command){PVR_CCB_MAGIC | 213u, 8, 0, 0, q->update};
}
static int post(struct pvr_compute_queue *q, uint32_t sequence, unsigned result,
    unsigned detail, uint32_t duration)
{
    struct pvr_compute_queue_client_view v;
    if (!pvr_compute_queue_client_view(q, q->active_client, &v)) return fault(q, GPU_QUEUE_SERVICE);
    const struct gpu_queue_record r = {sequence, (uint16_t)result, (uint16_t)detail, duration, 0};
    if (q->crumb_pending) {
        q->crumb_pending = 0;
        sunstone_crumb(q->active_client ? SUNSTONE_CRUMB_GPU_PEER_COMPLETE : SUNSTONE_CRUMB_GPU_COMPLETE, sequence);
    }
    if (xQueueSend(v.completions, &r, 0) != pdTRUE) return fault(q, GPU_QUEUE_SERVICE);
    q->owed = 0;
#ifdef SUNSTONE_A733_OS
    pvr_gpu_service_notify_clients(q->service);
#endif
    return 1;
}

/* ---- Direct caller-owned lock, ISR snapshot, submission, and collection ---- */
/* A stop must let a submitter or collector release the transport lock
 * (include/os_space.h). Only shutdown bounds the worker's wait for it.
 * Host checks and images without the OS omit the stop hook. */
extern void os_space_lock_count(int change) __attribute__((weak));
static void lock_count(int change) { if (os_space_lock_count) os_space_lock_count(change); }
int pvr_compute_fast_lock(struct pvr_compute_queue *q)
{
    uintptr_t unlocked = 0;
    lock_count(1);
    if (atomic_compare_exchange_strong_explicit(&pvr_compute_queue_transport(q)->fast.locked, &unlocked,
        (uintptr_t)xTaskGetCurrentTaskHandle(),
        memory_order_acquire, memory_order_relaxed)) return 1;
    lock_count(-1);
    return 0;
}
static unsigned ready_waiter(struct pvr_compute_queue *q, unsigned i)
{
    unsigned target = atomic_load_explicit(&q->clients[i].waiter, memory_order_seq_cst);
    return target && pvr_compute_fence_ready(q, i, target) ? target : 0;
}
static void notify_waiters(struct pvr_compute_queue *q)
{
    for (unsigned i = 0; i < q->client_count; ++i) {
        if (atomic_exchange_explicit(&q->clients[i].lock_waiter, 0, memory_order_acq_rel))
            xTaskNotifyGiveIndexed(q->clients[i].task, PVR_COMPUTE_FAST_NOTIFY);
        unsigned target = ready_waiter(q, i);
        if (target && atomic_compare_exchange_strong(&q->clients[i].waiter, &target, 0))
            xTaskNotifyGiveIndexed(q->clients[i].task, PVR_COMPUTE_FAST_NOTIFY);
    }
}
void pvr_compute_queue_read_leave(struct pvr_compute_queue *primary, BaseType_t *woken)
{
    if (atomic_fetch_sub(&primary->list_readers, 1) != 1 ||
        atomic_load(&primary->attach.phase) != PVR_COMPUTE_ATTACH_DRAIN_READERS) return;
    if (woken) vTaskNotifyGiveFromISR(primary->service->worker, woken);
    else xTaskNotifyGive(primary->service->worker);
}
void pvr_compute_fast_unlock(struct pvr_compute_queue *q)
{
    q = pvr_compute_queue_transport(q);
    const int has_children = pvr_compute_queue_next(q) != NULL;
    if (has_children) pvr_compute_queue_read_enter(q);
    /* wait_transport stores lock_waiter and then loads locked.
     * Both sides use seq_cst for this pair, so at least one
     * side sees the other. Keep the C ordering independent of code generation:
     * release/acquire permits both loads to miss, including with STLR and
     * RCpc LDAPR. */
    atomic_store_explicit(&q->fast.locked, 0, memory_order_seq_cst);
#ifdef SUNSTONE_A733_OS
    /* The seq_cst load pairs with the worker's locked recheck. Only a
     * contended unlock needs to claim the wake from other unlockers. */
    if (atomic_load_explicit(&q->owner_waiting, memory_order_seq_cst) &&
        atomic_exchange_explicit(&q->owner_waiting, 0, memory_order_seq_cst))
        xTaskNotifyGive(q->service->worker);
    /* A pending fence has its own IRQ or recovery wake. Only enter the
     * scheduler critical section for contention or an already ready fence. */
    unsigned waiting = 0;
    for (struct pvr_compute_queue *context = q; context && !waiting; context = has_children ? pvr_compute_queue_next(context) : NULL)
        for (unsigned i = 0; i < context->client_count; ++i)
            waiting |= atomic_load_explicit(&context->clients[i].lock_waiter, memory_order_seq_cst) |
                ready_waiter(context, i);
    if (waiting) {
        taskENTER_CRITICAL();
        for (struct pvr_compute_queue *context = q; context; context = has_children ? pvr_compute_queue_next(context) : NULL)
            notify_waiters(context);
        taskEXIT_CRITICAL();
    }
    if (atomic_load_explicit(&q->lifecycle_waiting, memory_order_acquire))
        pvr_gpu_service_notify_clients(q->service);
#else
    for (struct pvr_compute_queue *context = q; context; context = has_children ? pvr_compute_queue_next(context) : NULL)
        notify_waiters(context);
#endif
    if (has_children) pvr_compute_queue_read_leave(q, NULL);
    lock_count(-1);
}
uint32_t pvr_compute_fast_snapshot_locked(struct pvr_compute_queue *q
#ifdef SUNSTONE_GPU_FAST_TIMING
    , uint64_t irq_counter
#endif
    )
{
    if (!atomic_load_explicit(&q->fast.enabled, memory_order_acquire)) return 0;
    uint32_t value = read_nc32_acquire(q->firmware[TIMELINE].storage.cpu);
    uint32_t submitted = atomic_load_explicit(&q->fast.submitted, memory_order_acquire);
    uint32_t completed = atomic_load_explicit(&q->fast.completed, memory_order_relaxed);
    if (value < completed || value > submitted) { latch_fault(q, GPU_QUEUE_TIMELINE, value, __LINE__); return 0; }
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    /* Hold both records until isolation, even if firmware finishes before
     * the worker seals the queue. Restart sets completed to the last serial. */
    if (!completed) value = 0;
#endif
    if (value > completed) {
        uint64_t now;
        if (!q->service->config.job_now || !q->service->config.job_now(q->service->config.context, &now) ||
            value - completed > q->fast.capacity) {
            latch_fault(q, GPU_QUEUE_SERVICE, value, __LINE__); return 0;
        }
        unsigned index = completed % q->fast.capacity;
        /* Firmware writes one UPDATE per chain. A partial chain cannot
         * release any slot. This keeps completed + 1 at a chain head. */
        if (q->fast.entry[(value - 1) % q->fast.capacity].cdm_linked) {
            latch_fault(q, GPU_QUEUE_TIMELINE, value, __LINE__); return 0;
        }
        /* Every newly completed job has the same observation time. Check
         * the earliest deadline before publishing the new completion. */
        const struct pvr_compute_fast_entry *first = &q->fast.entry[index];
        if (!timely(first->kicked, now, first->deadline))
            latch_fault(q, GPU_QUEUE_HANG, completed + 1, __LINE__);
        for (unsigned s = completed; s < value; ++s) {
            struct pvr_compute_fast_entry *entry = &q->fast.entry[index];
            atomic_store_explicit(&entry->done_us, now, memory_order_relaxed);
#ifdef SUNSTONE_GPU_FAST_TIMING
            atomic_store_explicit(&entry->irq_counter, irq_counter, memory_order_relaxed);
#endif
            if (++index == q->fast.capacity) index = 0;
        }
        /* Store-buffering pair with direct_wait_until (store waiter, load
         * completed): seq_cst on both sides, as in pvr_compute_fast_unlock. */
        os_accel_compute_event(&q->observations, OS_ACCEL_FENCE_DONE, value);
        atomic_store_explicit(&q->fast.completed, value, memory_order_seq_cst);
    }
    return value;
}
void pvr_compute_fast_notify_completed(struct pvr_compute_queue *q, uint32_t completed, BaseType_t *woken)
{
    for (unsigned i = 0; i < q->client_count; ++i) {
        struct pvr_compute_queue_client *c = &q->clients[i];
        unsigned target = atomic_load_explicit(&c->waiter, memory_order_seq_cst);
        if (!target || target > completed || !atomic_compare_exchange_strong_explicit(
                &c->waiter, &target, 0, memory_order_acq_rel, memory_order_relaxed)) continue;
        if (woken) vTaskNotifyGiveIndexedFromISR(c->task, PVR_COMPUTE_FAST_NOTIFY, woken);
        else xTaskNotifyGiveIndexed(c->task, PVR_COMPUTE_FAST_NOTIFY);
    }
}
void pvr_compute_fast_snapshot(struct pvr_compute_queue *q, BaseType_t *woken
#ifdef SUNSTONE_GPU_FAST_TIMING
    , uint64_t irq_counter
#endif
    )
{
    uint32_t completed = pvr_compute_fast_snapshot_locked(q
#ifdef SUNSTONE_GPU_FAST_TIMING
        , irq_counter
#endif
        );
    if (completed && !atomic_load_explicit(&q->fast.irq_error, memory_order_acquire))
        pvr_compute_fast_notify_completed(q, completed, woken);
}
void pvr_compute_fast_ready(struct pvr_compute_queue *q)
{
    const struct pvr_gpu_service_config *c = &q->service->config;
    if (!q->transport_owner && c->job_kick) q->service->queue.direct = (struct pvr_ccb_direct){
        .control = c->resources[PVR_FW_HOST_CONTROL].storage.cpu,
        .commands = c->resources[PVR_FW_HOST_COMMANDS].storage.cpu,
        .returns = c->resources[PVR_FW_RETURNS].storage.cpu,
        .doorbell = c->job_kick, .context = c->context};
    if (!pvr_get32(q->command + 60)) {
        memset(q->command, 0, sizeof(q->command));
        pvr_compute_job_command_flags(q->command, 0, q->job_gpu + PVR_COMPUTE_QUEUE_CDM, q->resume, q->command_flags);
    }
    pvr_put32(q->update, q->firmware_address[TIMELINE]);
    atomic_store_explicit(&q->fast.submitted, q->timeline_serial, memory_order_release);
    atomic_store_explicit(&q->fast.completed, q->timeline_serial, memory_order_release);
#ifdef SUNSTONE_A733_OS
    atomic_store_explicit(&q->fast.armed_deadline, 0, memory_order_release);
#endif
    pvr_gpu_service_irq_lock(q->service);
    os_accel_compute_event(&q->observations, OS_ACCEL_FENCE_BASE, q->timeline_serial);
    atomic_store_explicit(&q->fast.enabled, 1, memory_order_release);
    pvr_gpu_service_irq_unlock(q->service);
}
void pvr_compute_fast_seal(struct pvr_compute_queue *q)
{
    if (!q->transport_owner) q->service->queue.direct = (struct pvr_ccb_direct){0};
#ifdef SUNSTONE_A733_OS
    atomic_store_explicit(&q->fast.armed_deadline, 0, memory_order_release);
#endif
    pvr_gpu_service_irq_lock(q->service);
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    /* Sample only on the first seal. Recovery seals again after OFF. */
    unsigned enabled = atomic_exchange(&q->fast.enabled, 0);
    if (enabled && q->fast.peer_observation && q->timeline_serial == 2)
        q->fast.peer_pending_at_seal = read_nc32_acquire(q->firmware[TIMELINE].storage.cpu) < 2;
#else
    atomic_store_explicit(&q->fast.enabled, 0, memory_order_release);
#endif
    pvr_gpu_service_irq_unlock(q->service);
}
static int conflicts(const struct pvr_compute_queue *q, const struct gpu_queue_job *job,
                     const struct pvr_compute_queue *retained, int job_writes,
                     unsigned cursor, unsigned remaining)
{
    const struct gpu_queue_binding *bindings = gpu_queue_job_bindings(job);
    /* Walk back from the insertion cursor. Out-of-order collection can
     * leave holes. Only live serials count toward the locked total. */
    for (unsigned n = 0; remaining && n < retained->fast.capacity; ++n) {
        if (!cursor) cursor = retained->fast.capacity;
        const struct pvr_compute_fast_entry *e = &retained->fast.entry[--cursor];
        if (!e->serial) continue;
        --remaining;
        if (!job_writes && !e->has_write) continue;
        for (unsigned i = 0; i < job->bindings; ++i) {
            const struct gpu_queue_binding *a = &bindings[i];
            const struct gpu_queue_lease_info *al = &q->lease[a->lease];
            const int aw = (al->access & SS_ACCESS_GPU_WRITE) != 0;
            /* CREATE admits disjoint leases within a context. Only bindings to
             * the same writable lease can conflict there. Across contexts compare addresses. */
            if (!aw && (q == retained || !e->has_write)) continue;
            const uint64_t af = al->address + (a->sync_bytes ? a->sync_offset : 0);
            const uint64_t an = a->sync_bytes ? a->sync_bytes : al->bytes;
            for (unsigned j = 0; j < e->bindings; ++j) {
                const struct gpu_queue_binding *b = &e->binding[j];
                if (q == retained && a->lease != b->lease) continue;
                const struct gpu_queue_lease_info *bl = &retained->lease[b->lease];
                if (!aw && !(bl->access & SS_ACCESS_GPU_WRITE)) continue;
                const uint64_t bf = bl->address + (b->sync_bytes ? b->sync_offset : 0);
                const uint64_t bn = b->sync_bytes ? b->sync_bytes : bl->bytes;
                if (af < bf + bn && bf < af + an) return 1;
            }
        }
    }
    return 0;
}
#ifdef SUNSTONE_GPU_FAST_TIMING
static int probe_before(struct pvr_compute_queue *q, struct gpu_queue_dispatch_probe *probe)
{
    const struct pvr_gpu_service_config *config = &q->service->config;
    const struct pvr_ccb *kccb = q->client.queue;
    if (!config->job_probe_sample || q->firmware[TIMELINE].storage.bytes < 24) return GPU_QUEUE_REFUSED;
    for (const struct pvr_compute_queue *c = pvr_compute_queue_transport(q); c; c = pvr_compute_queue_next(c))
        if (c->fast.used) return GPU_QUEUE_BUSY;
    if (pvr_ccb_direct_read_cursor(kccb) != kccb->host_write) return GPU_QUEUE_BUSY;
    return config->job_probe_sample(config->context, probe, 0) ? GPU_QUEUE_OK : GPU_QUEUE_REFUSED;
}
static void probe_after(struct pvr_compute_queue *q, struct gpu_queue_dispatch_probe *probe,
    struct pvr_ccb_doorbell_span span, uint32_t serial)
{
#if defined(__aarch64__)
    const struct pvr_gpu_service_config *config = &q->service->config;
    const struct pvr_ccb *kccb = q->client.queue;
    const volatile uint64_t *timestamps =
        (const volatile uint64_t *)((const unsigned char *)q->firmware[TIMELINE].storage.cpu + 8);
    const volatile uint32_t *cccb_read =
        (const volatile uint32_t *)((const unsigned char *)q->firmware[2].storage.cpu + 4);
    const uint32_t cccb_target = q->client.write;
    probe->kick_before = span.before;
    probe->kick_after = span.after;
    /* Firmware can read the published cursor before the doorbell. Set
     * initial lower bounds before publication and advance only while the
     * pre-update value remains observable. */
    probe->kccb_last = span.publication_before;
    probe->cccb_last = span.publication_before;
    probe->timeline_last = span.publication_before;
    if (!span.after) return;
    /* Two p99 empty-job round trips fit in 240 us. Diagnostic reads end
     * here even if the ordinary job is still waiting on its fence. */
    const uint64_t until = span.after + 240u * 24u;
    uint64_t began;
    do {
        began = gpu_dispatch_counter();
        if (!probe->kccb_first) {
            if (pvr_ccb_direct_read_cursor(kccb) == kccb->host_write)
                probe->kccb_first = gpu_dispatch_counter();
            else probe->kccb_last = began;
        }
        if (!probe->cccb_first) {
            if (read_nc32_acquire(cccb_read) == cccb_target)
                probe->cccb_first = gpu_dispatch_counter();
            else probe->cccb_last = began;
        }
        /* UPDATE publishes both halves of each MIPS-written timestamp.
         * The lock keeps this context on its one submitted serial. */
        if (!probe->timeline_first) {
            if (read_nc32_acquire(q->firmware[TIMELINE].storage.cpu) == serial) {
                probe->timeline_first = gpu_dispatch_counter();
                probe->firmware_pre = timestamps[0];
                probe->firmware_post = timestamps[1];
            } else probe->timeline_last = began;
        }
    } while ((!probe->kccb_first || !probe->cccb_first || !probe->timeline_first) && began < until);
    probe->sampled_after = config->job_probe_sample(config->context, probe, 1);
#else
    (void)q; (void)probe; (void)span; (void)serial;
#endif
}
#endif
static int admission_result(unsigned detail)
{
    return detail == GPU_QUEUE_DEADLINE ? GPU_QUEUE_EXPIRED : GPU_QUEUE_REFUSED;
}
static int stage_job_locked(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *job, unsigned index, unsigned staged_count, uint32_t staged_sequence,
    struct payload_dirty *dirty_out)
{
    if (job->sequence <= staged_sequence || pvr_compute_queue_admit_job(q, client, job, 0, 1))
        return GPU_QUEUE_REFUSED;
    struct pvr_compute_fast_entry *e = &q->fast.entry[index];
    if (e->serial) return GPU_QUEUE_BUSY;
    const struct gpu_queue_binding *bindings = gpu_queue_job_bindings(job);
    int job_writes = 0;
    for (unsigned i = 0; i < job->bindings; ++i)
        if (q->lease[bindings[i].lease].access & SS_ACCESS_GPU_WRITE) { job_writes = 1; break; }
    for (struct pvr_compute_queue *other = pvr_compute_queue_transport(q); other; other = pvr_compute_queue_next(other)) {
        /* The staged prefix owns its ranges before publication increments fast.used. */
        unsigned live = other->fast.used + (other == q ? staged_count : 0);
        if (live && conflicts(q, job, other, job_writes, other == q ? index : other->fast.head, live))
            return GPU_QUEUE_BUSY;
    }
    unsigned char *page = q->job_cpu + (size_t)index * q->job_stride;
    uint64_t gpu = q->job_gpu + (size_t)index * q->job_stride;
    int staged = prepare_job(q, client, index, page, gpu, job, 1, NULL, NULL, dirty_out);
    if (staged > 0) return admission_result((unsigned)staged);
    if (staged < 0) return FAST_FAIL(q, staged == -2 ? GPU_QUEUE_MAINTENANCE : GPU_QUEUE_SERVICE, job->sequence);
    e->sequence = job->sequence;
    e->bindings = job->bindings;
    memcpy(e->binding, bindings, job->bindings * sizeof(*e->binding));
    e->serial = q->timeline_serial + staged_count + 1;
    e->client = client;
    e->fault = 0;
    e->has_write = (uint32_t)job_writes;
    return GPU_QUEUE_OK;
}
static int clean_payload_batch(const struct pvr_compute_queue *q, unsigned head, unsigned staged,
    const struct payload_dirty *first_dirty)
{
    if (q->payload_cache) return 1;
    if (staged == 1) return clean_payload(first_dirty);
    unsigned first_count = staged;
    if (head + first_count > q->fast.capacity) first_count = q->fast.capacity - head;
    if (!aarch64_device_cache(AARCH64_CACHE_CLEAN,
            (uintptr_t)(q->job_cpu + (size_t)head * q->job_stride), (size_t)first_count * q->job_stride)) return 0;
    if (first_count < staged && !aarch64_device_cache(AARCH64_CACHE_CLEAN,
            (uintptr_t)q->job_cpu, (size_t)(staged - first_count) * q->job_stride)) return 0;
    return 1;
}
static int submit_batch(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *jobs, unsigned count, struct gpu_queue_fence *fences, uint32_t *accepted,
    uint32_t *single_serial, struct gpu_queue_dispatch_probe *probe)
{
    *accepted = 0;
    if (!count || !jobs) return GPU_QUEUE_REFUSED;
    if (!pvr_compute_fast_lock(q)) return PVR_COMPUTE_FAST_LOCKED;
    int result = GPU_QUEUE_REFUSED;
    unsigned arm_owner = 0;
    if (count > q->fast.capacity) goto out;
    result = GPU_QUEUE_PARKED;
    if (atomic_load(&q->lost) || atomic_load(&q->fast.irq_error) || atomic_load(&q->retired)) { result = GPU_QUEUE_FAULT; goto out; }
    if (!atomic_load_explicit(&q->fast.enabled, memory_order_acquire) || q->held ||
        atomic_load(&q->close_pending) || atomic_load(&q->recovering) ||
        atomic_load(&q->final_close) || q->service->phase != PVR_GPU_SERVICE_READY ||
        atomic_load(&pvr_compute_queue_transport(q)->final_close) || pvr_compute_queue_transport(q)->held ||
        pvr_compute_queue_attaching(pvr_compute_queue_transport(q))) goto out;
#ifdef SUNSTONE_GPU_FAST_TIMING
    if (probe) {
        result = probe_before(q, probe);
        if (result != GPU_QUEUE_OK) goto out;
#if defined(__aarch64__)
        probe->stage_before = gpu_dispatch_counter();
#endif
    }
#endif

    unsigned tail = q->fast.head, staged = 0;
    uint32_t last_sequence = 0;
    uint64_t not_after = UINT64_MAX;
    struct payload_dirty first_dirty = {0};
    result = GPU_QUEUE_OK;
    while (staged < count) {
        if (staged == UINT32_MAX - q->timeline_serial) {
            result = GPU_QUEUE_REFUSED;
            break;
        }
        const struct gpu_queue_job job = jobs[staged];
        result = stage_job_locked(q, client, &job, tail, staged, last_sequence,
            staged ? NULL : &first_dirty);
        if (result != GPU_QUEUE_OK) break;
        if (job.not_after_us && job.not_after_us < not_after) not_after = job.not_after_us;
        if (++tail == q->fast.capacity) tail = 0;
        last_sequence = job.sequence;
        ++staged;
    }
    if (!staged) goto out;
    if (result == GPU_QUEUE_FAULT) goto discard;
    /* Chain multiple staged dispatches into one hardware CDM control stream so
     * the entire batch executes behind one firmware CDM task, one timeline
     * UPDATE and one KICK. */
    if (staged > 1) {
        unsigned cur = q->fast.head;
        for (unsigned i = 0; i + 1 < staged; ++i) {
            unsigned next = cur + 1 == q->fast.capacity ? 0 : cur + 1;
            pvr_compute_job_grid_cdm_link(q->job_cpu + (size_t)cur * q->job_stride + PVR_COMPUTE_QUEUE_CDM,
                q->job_gpu + (size_t)next * q->job_stride + PVR_COMPUTE_QUEUE_CDM);
            q->fast.entry[cur].cdm_linked = 1;
            cur = next;
        }
    }
    if (!clean_payload_batch(q, q->fast.head, staged, &first_dirty)) {
        result = FAST_FAIL(q, GPU_QUEUE_MAINTENANCE, last_sequence);
        goto discard;
    }
    uint64_t now, deadline;
    if (!queue_now(q, 1, &now) || !a733_deadline_after(now, q->job_us, &deadline)) {
        result = FAST_FAIL(q, GPU_QUEUE_SERVICE, last_sequence);
        goto discard;
    }
    /* Discard a staged prefix too if the next job expired. Clean its
     * cached PDS fields above so a retry can reuse unchanged fields. */
    if (result == GPU_QUEUE_EXPIRED || now >= not_after) {
        result = GPU_QUEUE_EXPIRED;
        goto discard;
    }
    if (atomic_load(&q->fast.irq_error)) {
        result = GPU_QUEUE_FAULT;
        goto discard;
    }

    uint32_t last_serial = q->timeline_serial + staged;
    struct pvr_cccb_command commands[2];
    prepare_commands(q, q->job_gpu + (size_t)q->fast.head * q->job_stride,
        last_sequence, last_serial, last_serial, commands);
#ifdef SUNSTONE_GPU_FAST_TIMING
    enum pvr_cccb_result written;
    if (probe) {
        volatile uint64_t *timestamps = (volatile uint64_t *)((unsigned char *)q->firmware[TIMELINE].storage.cpu + 8);
        timestamps[0] = 0;
        timestamps[1] = 0;
        const uint32_t pre[] = {q->firmware_address[TIMELINE] + 8, 0};
        const uint32_t post[] = {q->firmware_address[TIMELINE] + 16, 0};
        const struct pvr_cccb_command expanded[] = {
            {PVR_CCB_MAGIC | PVR_CCCB_TASK | 209u, 8, 0, 0, pre},
            commands[0],
            {PVR_CCB_MAGIC | 217u, 8, 0, 0, post},
            commands[1],
        };
        written = pvr_cccb_try_append(&q->client, expanded, 4, now, deadline);
    } else written = pvr_cccb_try_append(&q->client, commands, 2, now, deadline);
#else
    (void)probe;
    enum pvr_cccb_result written = pvr_cccb_try_append(&q->client, commands, 2, now, deadline);
#endif
    if (written != PVR_CCCB_OK) {
        if (written == PVR_CCCB_AGAIN) result = GPU_QUEUE_BUSY;
        else if (written == PVR_CCCB_INVALID) result = GPU_QUEUE_REFUSED;
        else result = FAST_FAIL(q, GPU_QUEUE_SERVICE, last_sequence);
        goto discard;
    }

    /* Ring writes can outlast a job's admission window. The chained jobs
     * share one KICK, so discard them together while the tail is private. */
    if (not_after != UINT64_MAX) {
        if (!queue_now(q, 1, &now) || !a733_deadline_after(now, q->job_us, &deadline)) {
            result = FAST_FAIL(q, GPU_QUEUE_SERVICE, last_sequence);
            goto discard;
        }
        if (now >= not_after) {
            result = GPU_QUEUE_EXPIRED;
            goto discard;
        }
    }
    /* Only the chain head needs timestamps before the doorbell. The IRQ
     * can observe its UPDATE while the submitter still holds the lock. */
    q->fast.entry[q->fast.head].kicked = now;
    q->fast.entry[q->fast.head].deadline = deadline;
    atomic_store_explicit(&q->fast.submitted, last_serial, memory_order_release);
#ifdef SUNSTONE_GPU_FAST_TIMING
    struct pvr_ccb_doorbell_span span = {0};
    if (probe) q->client.queue->direct.span = &span;
#endif
    enum pvr_cccb_result sent = pvr_cccb_try_publish(&q->client, now, deadline);
#ifdef SUNSTONE_GPU_FAST_TIMING
    if (probe) {
        q->client.queue->direct.span = NULL;
        if (sent == PVR_CCCB_OK) probe_after(q, probe, span, last_serial);
    }
#endif
    if (sent == PVR_CCCB_AGAIN || sent == PVR_CCCB_INVALID) {
        atomic_store_explicit(&q->fast.submitted, q->timeline_serial, memory_order_release);
        result = sent == PVR_CCCB_AGAIN ? GPU_QUEUE_BUSY : GPU_QUEUE_REFUSED;
        goto discard;
    }
    /* An uncertain KICK retains and returns the same prefix as a successful
     * one. The recovery owner resolves every fence after isolation. */
    unsigned index = q->fast.head;
    for (unsigned i = 0; i < staged; ++i) {
        struct pvr_compute_fast_entry *e = &q->fast.entry[index];
        if (i) {
            e->kicked = now;
            e->deadline = deadline;
        }
        if (fences) fences[i] = (struct gpu_queue_fence){{q->generation, client}, e->serial, e->sequence};
        if (++index == q->fast.capacity) index = 0;
    }
    struct pvr_compute_queue_client *owner = &q->clients[client];
    /* The transport lock serializes submit and collect. Readers outside
     * the lock still need the atomic publication of the new count. */
    const unsigned owed = atomic_load_explicit(&owner->client_owed, memory_order_relaxed);
    atomic_store(&owner->client_owed, owed + staged);
    if (!owed)
        atomic_store_explicit(&owner->pending, q->timeline_serial + 1, memory_order_release);
    if (q->transport_owner) atomic_fetch_add(&q->transport_owner->attached_owed, staged);
    atomic_store(&owner->sequence, last_sequence);
    atomic_store(&owner->slot_state, PVR_COMPUTE_QUEUE_TAKEN);
    q->fast.head = tail;
    q->fast.used += staged;
    q->timeline_serial = last_serial;
    q->sequence = last_sequence;
    q->active_client = client;
    q->owed = 1;
    q->phase = PVR_COMPUTE_QUEUE_IN_FLIGHT;
    q->kicked = now;
    q->deadline = deadline;
    os_accel_compute_event(&q->observations, OS_ACCEL_FENCE_SUBMIT, last_serial);
    *accepted = staged;
    if (single_serial) *single_serial = last_serial;
#ifdef SUNSTONE_A733_OS
    uint64_t armed = atomic_load_explicit(&q->fast.armed_deadline, memory_order_relaxed);
    if (!armed || deadline < armed) arm_owner = 1;
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    if (last_serial == 2) arm_owner = 1;
#endif
#endif
    if (sent != PVR_CCCB_OK) result = FAST_FAIL(q, GPU_QUEUE_SERVICE, last_sequence);
    goto out;

discard:
    pvr_cccb_discard_batch(&q->client);
    tail = q->fast.head;
    for (unsigned i = 0; i < staged; ++i) {
        q->fast.entry[tail].serial = 0;
        if (++tail == q->fast.capacity) tail = 0;
    }
out:
#ifdef SUNSTONE_A733_OS
    if (atomic_load_explicit(&q->fast.irq_error, memory_order_acquire)) arm_owner = 1;
#endif
    pvr_compute_fast_unlock(q);
#ifdef SUNSTONE_A733_OS
    if (arm_owner) xTaskNotifyGive(q->service->worker);
#else
    (void)arm_owner;
#endif
    return result;
}
int pvr_compute_fast_submit_batch(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *jobs, unsigned count, struct gpu_queue_fence *fences, uint32_t *accepted)
{
    return submit_batch(q, client, jobs, count, fences, accepted, NULL, NULL);
}
int pvr_compute_fast_submit(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *job, uint32_t *fence)
{
    uint32_t accepted;
    return submit_batch(q, client, job, 1, NULL, &accepted, fence, NULL);
}
#ifdef SUNSTONE_GPU_FAST_TIMING
int pvr_compute_fast_submit_probe(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *job, uint32_t *fence, struct gpu_queue_dispatch_probe *probe)
{
    uint32_t accepted;
    return submit_batch(q, client, job, 1, NULL, &accepted, fence, probe);
}
#endif
/* Name the job whose deadline expired, as drm_sched_stop() does
 * (drivers/gpu/drm/scheduler/sched_main.c:438). The recovery breadcrumb
 * carries its serial whether the worker or the collector saw it first. */
static void missed_deadline(struct pvr_compute_queue *q, uint32_t serial, unsigned line)
{
    unsigned prior = latch_fault(q, GPU_QUEUE_HANG, serial, line);
    q->error = prior ? prior : GPU_QUEUE_HANG;
}
int pvr_compute_fast_collect(struct pvr_compute_queue *q, unsigned client, uint32_t serial,
    uint32_t sequence, struct gpu_queue_record *out)
{
    if (!pvr_compute_fast_lock(q)) return GPU_QUEUE_BUSY;
    if (atomic_load(&q->lost)) { pvr_compute_fast_unlock(q); return GPU_QUEUE_FAULT; }
    struct pvr_compute_queue_client *owner = &q->clients[client];
    const uint32_t pending = atomic_load_explicit(&owner->pending, memory_order_relaxed);
    const uint32_t target = serial ? serial : pending;
    struct pvr_compute_fast_entry *e = NULL;
    unsigned index = 0;
    if (target && q->fast.capacity) {
        index = (target - 1) % q->fast.capacity;
        struct pvr_compute_fast_entry *slot = &q->fast.entry[index];
        if (slot->serial == target && slot->client == client && (!serial || slot->sequence == sequence))
            e = slot;
    }
    int result = GPU_QUEUE_REFUSED, drained = 0;
#ifdef SUNSTONE_A733_OS
    unsigned wake_owner = 0;
#endif
    if (!e) goto done;
    if (!e->fault && !pvr_compute_fence_ready(q, client, target)) {
        result = PVR_COMPUTE_FAST_PENDING; goto done;
    }
    uint32_t duration = 0;
    if (!e->fault) {
        uint64_t completed = atomic_load_explicit(&e->done_us, memory_order_relaxed);
        int ferr = finish_job_output(q, e->binding, e->bindings, e->kicked, completed, e->deadline, &duration);
        if (ferr) {
            if (q->retired) e->fault = (unsigned)ferr;
            else {
                if (ferr == GPU_QUEUE_HANG) missed_deadline(q, e->serial, __LINE__);
                else FAST_FAIL(q, (unsigned)ferr, e->serial);
                result = PVR_COMPUTE_FAST_PENDING;
                goto done;
            }
        }
    }
    result = e->fault ? GPU_QUEUE_FAULT : GPU_QUEUE_OK;
    *out = (struct gpu_queue_record){e->sequence, (uint16_t)result, (uint16_t)e->fault, duration, 0};
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    if (e->serial == 1 && e->fault == GPU_QUEUE_HANG) out->reserved = q->fast.peer_observation;
#endif
#ifdef SUNSTONE_GPU_FAST_TIMING
    atomic_store_explicit(&owner->last_irq, e->fault ? 0 :
        atomic_load_explicit(&e->irq_counter, memory_order_relaxed),
        memory_order_release);
#endif
    e->serial = 0; --q->fast.used;
    if (!q->fast.used && !atomic_load(&q->recovering) &&
        (q->phase == PVR_COMPUTE_QUEUE_IN_FLIGHT || q->phase == PVR_COMPUTE_QUEUE_READY)) {
        q->phase = PVR_COMPUTE_QUEUE_READY; q->owed = 0;
    }
    /* Direct submit and collect serialize count updates under the transport lock. */
    const unsigned remaining = atomic_load_explicit(&owner->client_owed, memory_order_relaxed) - 1;
    if (target == pending) {
        uint32_t next = 0;
        /* Submission cannot pass a live slot. Walking forward from the
         * oldest owed serial therefore visits this client's jobs in order. */
        for (unsigned n = 1; remaining && n < q->fast.capacity; ++n) {
            if (++index == q->fast.capacity) index = 0;
            const struct pvr_compute_fast_entry *entry = &q->fast.entry[index];
            if (entry->serial && entry->client == client) {
                next = entry->serial;
                break;
            }
        }
        atomic_store_explicit(&owner->pending, next, memory_order_release);
    }
    /* Finish checks slot state after seeing zero owed. Publish it first. */
    drained = !remaining;
    if (drained)
        atomic_store(&owner->slot_state, atomic_load(&q->fast.enabled) ? PVR_COMPUTE_QUEUE_IDLE : PVR_COMPUTE_QUEUE_CLOSED);
    atomic_store(&owner->client_owed, remaining);
    if (q->transport_owner) atomic_fetch_sub(&q->transport_owner->attached_owed, 1);
done:
#ifdef SUNSTONE_A733_OS
    wake_owner = result == PVR_COMPUTE_FAST_PENDING &&
        atomic_load_explicit(&q->fast.irq_error, memory_order_acquire);
#endif
    pvr_compute_fast_unlock(q);
#ifdef SUNSTONE_A733_OS
    if (wake_owner) xTaskNotifyGive(q->service->worker);
    if (drained) pvr_gpu_service_notify_clients(q->service);
#endif
    return result;
}
int pvr_compute_fast_poll(struct pvr_compute_queue *q)
{
    uint64_t now;
    if (!queue_now(q, 1, &now)) { FAST_FAIL(q, GPU_QUEUE_SERVICE, q->timeline_serial); return -1; }
    /* The IRQ can publish a completion during the clock read. Read its
     * fault after acquiring the corresponding completion frontier. */
    const uint32_t completed = atomic_load_explicit(&q->fast.completed, memory_order_acquire);
    unsigned error = atomic_load_explicit(&q->fast.irq_error, memory_order_acquire);
    if (error) { q->error = error; return -1; }
    const uint32_t submitted = atomic_load_explicit(&q->fast.submitted, memory_order_acquire);
    const struct pvr_compute_fast_entry *first = pvr_compute_fast_first_pending(&q->fast, completed, submitted);
    if (!first) { q->phase = PVR_COMPUTE_QUEUE_READY; q->owed = 0; return 0; }
    q->phase = PVR_COMPUTE_QUEUE_IN_FLIGHT; q->deadline = first->deadline; q->kicked = first->kicked; q->owed = 1;
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    /* Sample the firmware UPDATE itself, independent of the withheld IRQ.
     * If the peer already finished, keep the ordinary deadline test and
     * leave its result distinguishable from an injection under load. */
    if (first->serial == 1 && submitted == 2 && q->fast.capacity >= 2 &&
        q->fast.entry[1].client == 1 && now < first->deadline &&
        read_nc32_acquire(q->firmware[TIMELINE].storage.cpu) < submitted) {
        q->fast.peer_observation = (uint32_t)(now - q->fast.entry[1].kicked) + 1;
        missed_deadline(q, first->serial, __LINE__);
        return -1;
    }
#endif
    if (now >= first->deadline) {
        missed_deadline(q, first->serial, __LINE__);
        return -1;
    }
    return 0;
}

/* ---- Lifecycle, queued worker submission, and recovery ---- */
int pvr_compute_queue_bind(struct pvr_compute_queue *q, struct pvr_gpu_service *g,
    struct pvr_gpu_service_config *c)
{
    if (!q || !g || !c || !q->owner || q->phase || g->initialized || c->compute_queue ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    q->service = g;
    q->phase = PVR_COMPUTE_QUEUE_BOUND; c->compute_queue = q;
    return 1;
}
int pvr_compute_queue_create(struct pvr_compute_queue *q, const struct gpu_queue_context_config *c)
{
    if (!q || !q->owner || !c || q->phase != PVR_COMPUTE_QUEUE_BOUND ||
        q->service->phase != (q->owner->heap ? PVR_GPU_SERVICE_READY : PVR_GPU_SERVICE_COLD) ||
        !c->program || !c->job_us) return 0;
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    if (c->job_us != 200000) return 0;
#endif
    struct gpu_queue_program p = *c->program;
    const uintptr_t begin = (uintptr_t)__start_sunstone_gpu_program;
    const uintptr_t end = (uintptr_t)__stop_sunstone_gpu_program;
    const uintptr_t code = (uintptr_t)p.code;
    uint64_t local = (uint64_t)p.local_size[0] * p.local_size[1];
    unsigned common_words = pvr_compute_job_common_words(&p);
    if (!common_words || p.reserved || !p.code || !p.code_bytes || (p.code_bytes & 3) ||
        p.temps > 252 ||
        (p.coefficients != 3 && p.coefficients != 7) || !p.local_size[0] || !p.local_size[1] ||
        !p.local_size[2] || local > 32 || local * p.local_size[2] != 32 ||
        !a733_span_excl_nonempty(p.code, p.code_bytes) || begin >= end || code < begin || code >= end ||
        p.code_bytes > end - code) return 0;
    if (!a733_gpu_queue_create(q->owner, c, p.code_bytes)) return 0;
    unsigned char *program = (unsigned char *)q->owner->payload_extent.cpu + q->owner->program_offset;
    memcpy(program, p.code, p.code_bytes);
    q->task_word = (A733_GPU_QUEUE_PROGRAM_GPU - UINT64_C(0xe000000000)) | ((uint64_t)((p.temps + 3) / 4) << 35);
    q->coefficients = p.coefficients; q->common_words = common_words; q->job_us = c->job_us; q->abi = p.abi;
    q->command_flags = p.barriers ? PVR_COMPUTE_CMD_PREVENT_ALL_OVERLAP : 0u;
    uint64_t b0 = q->lease[0].address;
    for (unsigned i = 0; i < q->fast.capacity; ++i) {
        unsigned char *slot = q->job_cpu + i * q->job_stride;
        init_slot_pds(q, slot, q->job_gpu + i * q->job_stride, i, b0);
    }
    memset(q->command, 0, sizeof(q->command));
    pvr_compute_job_command_flags(q->command, 0, A733_GPU_QUEUE_JOB_GPU + PVR_COMPUTE_QUEUE_CDM, q->resume,
        q->command_flags);
    pvr_put32(q->update, q->firmware_address[TIMELINE]);
    for (unsigned i = 0; i < q->lease_count; ++i)
        if (!cache_range(&q->lease[i], 0, q->lease[i].bytes, 1)) { q->error = GPU_QUEUE_MAINTENANCE; return 0; }
    if (!q->generation) q->generation = q->owner->heap ? q->owner->allocation.id : 1;
    if (!q->transport_owner) q->last_generation = q->generation;
    q->phase = PVR_COMPUTE_QUEUE_CREATED;
    return 1;
}
unsigned pvr_compute_queue_objects(struct pvr_compute_queue *q, struct pvr_mips_object *out, unsigned n)
{
    if (!q || !q->owner || q->owner->heap || !out || n < PVR_COMPUTE_QUEUE_OBJECTS) return 0;
    memcpy(out, q->objects, sizeof(q->objects));
    return PVR_COMPUTE_QUEUE_OBJECTS;
}
int pvr_compute_queue_prepare(struct pvr_compute_queue *q, uint64_t deadline)
{
    if (!q || q->phase != PVR_COMPUTE_QUEUE_CREATED || !q->service->epoch) return 0;
    q->epoch = q->service->epoch; q->deadline = deadline;
    if (!q->create_done) q->owed = 1;
    *(volatile uint32_t *)q->firmware[TIMELINE].storage.cpu = q->timeline_serial;
    /* Arm ARM B2.3: DSB SY completes initial timeline store to DRAM before firmware boot. */
#if defined(__aarch64__) || defined(__arm__)
    a733_mmio_dsb_sy();
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    if (!aarch64_device_cache(AARCH64_CACHE_CLEAN, q->owner->payload_extent.cpu,
            q->owner->program_offset + q->owner->program_bytes)) {
        q->error = GPU_QUEUE_MAINTENANCE; return 0;
    }
    q->publish_index = q->publish_page = 0; q->phase = PVR_COMPUTE_QUEUE_PUBLISHING;
    return 1;
}
int pvr_compute_queue_publish(struct pvr_compute_queue *q)
{
    if (!q || q->epoch != q->service->epoch) return -1;
    struct a733_gpu_vm_memory *vm = &q->owner->vm;
    if (q->phase == PVR_COMPUTE_QUEUE_PUBLISHING) {
        const struct pvr_mips_buffer *b = &q->publish[q->publish_index];
        if (!aarch64_device_cache(AARCH64_CACHE_CLEAN, (uintptr_t)b->storage.cpu + q->publish_page * PAGE, PAGE))
            return fault(q, GPU_QUEUE_MAINTENANCE);
        if (++q->publish_page == b->page_count) { q->publish_page = 0; ++q->publish_index; }
        if (q->publish_index == 10) {
            if (vm->phase == A733_GPU_VM_MEMORY_PUBLISHED) { q->phase = PVR_COMPUTE_QUEUE_PUBLISHED; return 1; }
            if (a733_gpu_vm_memory_publish_begin(vm) != A733_GPU_VM_MEMORY_AGAIN)
                return fault(q, GPU_QUEUE_MAINTENANCE);
            q->phase = PVR_COMPUTE_QUEUE_TABLES;
        }
        return 0;
    }
    if (q->phase != PVR_COMPUTE_QUEUE_TABLES) return -1;
    enum a733_gpu_vm_memory_result r = a733_gpu_vm_memory_poll(vm);
    if (r == A733_GPU_VM_MEMORY_AGAIN) return 0;
    if (r != A733_GPU_VM_MEMORY_OK) return fault(q, GPU_QUEUE_MAINTENANCE);
    q->phase = PVR_COMPUTE_QUEUE_PUBLISHED;
    return 1;
}
static int drive_to_kick(struct pvr_compute_queue *q)
{
    while (q->client.phase >= PVR_CCCB_SPACE && q->client.phase <= PVR_CCCB_SUBMIT) {
        uint32_t phase = q->client.phase, cursor = q->client.cursor, index = q->client.index;
        enum pvr_cccb_result r = q->job.not_after_us ?
            pvr_cccb_poll_until(&q->client, q->job.not_after_us) : pvr_cccb_poll(&q->client);
        if (r == PVR_CCCB_EXPIRED) {
            struct pvr_compute_queue_client_view v;
            if (!pvr_compute_queue_client_view(q, q->active_client, &v)) return fault(q, GPU_QUEUE_SERVICE);
            atomic_store(v.sequence, q->previous_sequence);
            q->timeline_serial = q->timeline_previous; q->phase = PVR_COMPUTE_QUEUE_READY;
            atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
            os_accel_compute_event(&q->observations, OS_ACCEL_CANCEL, 0);
            return post(q, q->job.sequence, GPU_QUEUE_EXPIRED, GPU_QUEUE_DEADLINE, 0);
        }
        if (r == PVR_CCCB_FAULT || r == PVR_CCCB_INVALID)
            return fault(q, q->client.error == PVR_CCCB_TIMEOUT ? GPU_QUEUE_HANG : GPU_QUEUE_SERVICE);
        if (q->client.phase == phase && q->client.cursor == cursor && q->client.index == index) break;
    }
    if (q->client.phase == PVR_CCCB_WAIT && !q->kicked &&
        (pvr_gpu_service_now(q->service, &q->kicked) != 1 || !a733_deadline_after(q->kicked, q->job_us, &q->deadline)))
        return fault(q, GPU_QUEUE_SERVICE);
    return 1;
}
static int take(struct pvr_compute_queue *q)
{
    struct pvr_compute_queue_client_view v = {0};
    unsigned selected = q->client_count, client = q->next_client;
    for (unsigned i = 0; i < q->client_count; ++i) {
        unsigned state = PVR_COMPUTE_QUEUE_SUBMITTED;
        unsigned index = client;
        if (++client == q->client_count) client = 0;
        if (!pvr_compute_queue_client_view(q, index, &v)) continue;
        if (q->held) {
            uint64_t end = atomic_load(v.not_after), now;
            if (!end || atomic_load(v.slot_state) != PVR_COMPUTE_QUEUE_SUBMITTED) continue;
            if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
            if (now < end) continue;
        }
        if (atomic_compare_exchange_strong(v.slot_state, &state, PVR_COMPUTE_QUEUE_TAKEN)) { selected = index; break; }
    }
    if (selected == q->client_count) return 0;
    q->active_client = selected; q->next_client = client;
    q->job = *v.slot; q->owed = 1; atomic_store(v.not_after, 0);
    q->crumb_pending = 1;
    sunstone_crumb(q->active_client ? SUNSTONE_CRUMB_GPU_PEER_SUBMIT : SUNSTONE_CRUMB_GPU_SUBMIT, q->job.sequence);
    if (timeline(q) != q->timeline_serial || q->client.phase != PVR_CCCB_IDLE) {
        unsigned detail = pvr_compute_queue_admit_job(q, q->active_client, &q->job, 1, 0);
        uint64_t now;
        if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
        if (q->job.not_after_us && now >= q->job.not_after_us) detail = GPU_QUEUE_DEADLINE;
        if (detail) {
            atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
            return post(q, q->job.sequence, admission_result(detail), detail, 0);
        }
        return fault(q, GPU_QUEUE_TIMELINE);
    }
    uint64_t now = 0, deadline = 0;
    int staged = prepare_job(q, q->active_client, 0, (unsigned char *)q->owner->payload_extent.cpu,
        A733_GPU_QUEUE_JOB_GPU, &q->job, 0, &now, &deadline, NULL);
    if (staged > 0) {
        atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
        return post(q, q->job.sequence, admission_result((unsigned)staged), (unsigned)staged, 0);
    }
    if (staged < 0) return fault(q, staged == -2 ? GPU_QUEUE_MAINTENANCE : GPU_QUEUE_SERVICE);
    os_accel_compute_event(&q->observations, OS_ACCEL_SUBMIT, 0);
    q->deadline = deadline; q->timeline_previous = q->timeline_serial;
    struct pvr_cccb_command commands[2];
    prepare_commands(q, A733_GPU_QUEUE_JOB_GPU, 1, 1, ++q->timeline_serial, commands);
    q->previous_sequence = atomic_load(v.sequence); atomic_store(v.sequence, q->job.sequence);
    q->sequence = q->job.sequence; q->kicked = 0; q->phase = PVR_COMPUTE_QUEUE_IN_FLIGHT;
    SS_LATENCY_GPU_ARM();
    if (!pvr_cccb_begin(&q->client, commands, 2, NULL, 0, q->deadline)) return fault(q, GPU_QUEUE_SERVICE);
    return drive_to_kick(q);
}
static int complete(struct pvr_compute_queue *q)
{
    if (q->client.phase != PVR_CCCB_WAIT && q->client.phase != PVR_CCCB_IDLE) return drive_to_kick(q);
    if (q->client.phase == PVR_CCCB_WAIT) {
        enum pvr_cccb_result r = pvr_cccb_poll(&q->client);
        if (r == PVR_CCCB_FAULT || r == PVR_CCCB_INVALID)
            return fault(q, q->client.error == PVR_CCCB_TIMEOUT ? GPU_QUEUE_HANG : GPU_QUEUE_SERVICE);
    }
    uint64_t now;
    if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
    if (now >= q->deadline) return fault(q, GPU_QUEUE_HANG);
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
    if (q->active_client == 0 && q->timeline_serial == 1) return 0;
#endif
    if (q->client.phase == PVR_CCCB_IDLE) {
        uint32_t value = timeline(q);
        if (value == q->timeline_serial) {
            uint32_t duration = 0;
            int ferr = finish_job_output(q, gpu_queue_job_bindings(&q->job), q->job.bindings,
                q->kicked, now, q->deadline, &duration);
            if (ferr) return fault(q, (unsigned)ferr);
            if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
            if (now >= q->deadline) return fault(q, GPU_QUEUE_HANG);
            q->phase = PVR_COMPUTE_QUEUE_READY;
            struct pvr_compute_queue_client_view v;
            if (!pvr_compute_queue_client_view(q, q->active_client, &v)) return fault(q, GPU_QUEUE_SERVICE);
            atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
            os_accel_compute_event(&q->observations, OS_ACCEL_COMPLETE, 0);
            return post(q, q->sequence, GPU_QUEUE_OK, GPU_QUEUE_NO_DETAIL, duration);
        }
        if (value >= q->timeline_serial || value != q->timeline_previous) return fault(q, GPU_QUEUE_TIMELINE);
    }
    return 0;
}
int pvr_compute_queue_poll(struct pvr_compute_queue *q)
{
    if (!q || q->phase == PVR_COMPUTE_QUEUE_FAILED || q->epoch != q->service->epoch) return -1;
    if (q->phase == PVR_COMPUTE_QUEUE_PUBLISHED) {
        static const struct pvr_cccb_ops ops = {ring_now, ring_read, ring_write, ring_barrier};
        /* The ring occupies one GPU page. Use the mapped capacity up to the
         * firmware interface's maximum CCCB size. */
        size_t ring_bytes = q->firmware[RING].storage.bytes;
        if (ring_bytes > PVR_CCCB_MAX_BYTES ||
            !pvr_cccb_init(&q->client, &ops, q, &q->service->queue, (uint32_t)ring_bytes,
                q->firmware_address[CONTEXT], q->deadline)) return fault(q, GPU_QUEUE_SERVICE);
        q->phase = PVR_COMPUTE_QUEUE_FORMAT;
    }
    if (q->phase == PVR_COMPUTE_QUEUE_FORMAT) {
        enum pvr_cccb_result r = pvr_cccb_poll(&q->client);
        if (r == PVR_CCCB_FAULT || r == PVR_CCCB_INVALID) return fault(q, GPU_QUEUE_SERVICE);
        if (q->client.phase != PVR_CCCB_IDLE) return 0;
        q->phase = PVR_COMPUTE_QUEUE_READY;
        if (q->service->config.job_irq_ack) pvr_compute_fast_ready(q);
        for (unsigned i = 0; i < q->client_count; ++i) {
            unsigned closed = PVR_COMPUTE_QUEUE_CLOSED;
            (void)atomic_compare_exchange_strong(&q->clients[i].slot_state, &closed, PVR_COMPUTE_QUEUE_IDLE);
        }
        if (q->create_pending && !q->create_done) { q->owed = 1; return post(q, 0, GPU_QUEUE_OK, 0, 0); }
        return 1;
    }
    if (q->service->config.job_irq_ack &&
        (q->phase == PVR_COMPUTE_QUEUE_READY || q->phase == PVR_COMPUTE_QUEUE_IN_FLIGHT))
        return pvr_compute_fast_poll(q);
    if (q->phase == PVR_COMPUTE_QUEUE_READY) return take(q);
    if (q->phase == PVR_COMPUTE_QUEUE_IN_FLIGHT) return complete(q);
    return fault(q, GPU_QUEUE_SERVICE);
}
static void attach_reply(struct pvr_compute_queue *primary, int result)
{
    primary->attach.result = result;
    atomic_store_explicit(&primary->attach.phase, PVR_COMPUTE_ATTACH_DONE, memory_order_release);
#ifdef SUNSTONE_A733_OS
    pvr_gpu_service_notify_clients(primary->service);
#endif
}

int pvr_compute_queue_attach_begin(struct pvr_compute_queue *primary, uint64_t deadline)
{
    if (!primary || !deadline || !primary->create_done || !primary->service->config.compute_heap ||
        !primary->service->config.job_irq_ack || primary->final_close ||
        primary->last_generation == UINT32_MAX || primary->service->phase != PVR_GPU_SERVICE_READY ||
        atomic_load_explicit(&primary->attach.phase, memory_order_acquire) != PVR_COMPUTE_ATTACH_REQUEST)
        return 0;
    primary->attach.deadline = deadline;
    atomic_store(&primary->attach.phase, PVR_COMPUTE_ATTACH_BUILD);
    return 1;
}

static int unlink_context(struct pvr_compute_queue *primary, struct pvr_compute_queue *q)
{
    if (!a733_gpu_queue_release_live(q->owner)) return 0;
    _Atomic(struct pvr_compute_queue *) *link = &primary->next;
    for (struct pvr_compute_queue *c = atomic_load(link); c; c = atomic_load(link)) {
        if (c == q) {
            atomic_store(link, pvr_compute_queue_next(q));
            primary->attach.candidate = q;
            atomic_store(&primary->attach.phase, PVR_COMPUTE_ATTACH_DRAIN_READERS);
            return 1;
        }
        link = &c->next;
    }
    return 0;
}

int pvr_compute_queue_destroy_begin(struct pvr_compute_queue *primary, uint64_t deadline)
{
    struct pvr_compute_attach *a = &primary->attach;
    if (atomic_load(&a->phase) != PVR_COMPUTE_ATTACH_REQUEST || !a->destroy_generation) return 0;
    struct pvr_compute_queue *q = pvr_compute_queue_next(primary);
    while (q && q->generation != a->destroy_generation) q = pvr_compute_queue_next(q);
    if (!q) { attach_reply(primary, GPU_QUEUE_REFUSED); return 1; }
    if (!pvr_compute_queue_clients_idle(q)) return 0;
    a->deadline = deadline;
    if (!q->owner->allocation.id) return unlink_context(primary, q);
    if (!pvr_compute_queue_clients_closed(q) && !pvr_compute_queue_close(q)) return 0;
    atomic_store(&q->retired, 1);
    a->candidate = q;
    a->deadline = deadline;
    a->cleanup = (struct pvr_ccb_token){0};
    atomic_store(&a->phase, PVR_COMPUTE_ATTACH_CLEANUP);
    return 1;
}

int pvr_compute_queue_attach_poll(struct pvr_compute_queue *primary)
{
    struct pvr_compute_attach *a = &primary->attach;
    struct pvr_gpu_service *service = primary->service;
    struct pvr_fw_heap *heap = service->config.compute_heap;
    struct pvr_compute_queue *q = a->candidate;
    const unsigned phase = atomic_load(&a->phase);
    uint64_t now;
    if (pvr_gpu_service_now(service, &now) != 1 || now >= a->deadline) return -1;
    if (phase == PVR_COMPUTE_ATTACH_BUILD) {
        q = a733_gpu_queue_alloc_live(primary->owner, heap);
        if (!q) { attach_reply(primary, GPU_QUEUE_REFUSED); return 1; }
        a->candidate = q;
        q->generation = ++primary->last_generation;
        if (!pvr_compute_queue_create(q, &primary->create_config)) {
            if (q->error) return -1;
            if (q->owner->allocation.retiring) {
                atomic_store(&a->phase, PVR_COMPUTE_ATTACH_FLUSH_BEGIN);
                return 0;
            }
            if (!a733_gpu_queue_free_live(q->owner)) return -1;
            a->candidate = NULL;
            attach_reply(primary, GPU_QUEUE_REFUSED);
            return 1;
        }
        if (!pvr_compute_queue_prepare(q, a->deadline)) return -1;
        atomic_store(&a->phase, PVR_COMPUTE_ATTACH_PUBLISH);
        return 0;
    }
    if (!q) return -1;
    if (phase == PVR_COMPUTE_ATTACH_DRAIN_READERS) {
        if (atomic_load(&primary->list_readers)) return 0;
        if (!a733_gpu_queue_free_live(q->owner)) return -1;
        a->candidate = NULL;
        attach_reply(primary, GPU_QUEUE_OK);
        return 1;
    }
    if (phase == PVR_COMPUTE_ATTACH_CLEANUP) {
        if (!a->cleanup.serial) {
            /* Linux pvr_fw_structure_cleanup sends KCCB 106, type zero,
             * with the firmware address of the common context. */
            const uint32_t command[PVR_CCB_COMMAND_BYTES / 4] = {
                PVR_CCB_MAGIC | 106u, 0, 0, q->firmware_address[CONTEXT]};
            const enum pvr_ccb_result r = pvr_ccb_submit(&service->queue, command, now, a->deadline, &a->cleanup);
            return r == PVR_CCB_AGAIN || r == PVR_CCB_OK ? 0 : -1;
        }
        uint32_t status;
        const enum pvr_ccb_result r = pvr_ccb_collect(&service->queue, a->cleanup, &status);
        if (r == PVR_CCB_AGAIN) return 0;
        if (r != PVR_CCB_OK) return -1;
        if (status == 3) {
            /* EXECUTED | BUSY leaves the firmware context owned. */
            a->cleanup = (struct pvr_ccb_token){0};
            return 0;
        }
        if (status != 1 || !pvr_fw_heap_unmap(heap, &q->owner->allocation)) return -1;
        atomic_store(&a->phase, PVR_COMPUTE_ATTACH_FLUSH_BEGIN);
        return 0;
    }
    if (phase == PVR_COMPUTE_ATTACH_PUBLISH) {
        int published = pvr_compute_queue_publish(q);
        if (published <= 0) return published;
        atomic_store(&a->phase, PVR_COMPUTE_ATTACH_FLUSH_BEGIN);
        return 0;
    }
    if (phase == PVR_COMPUTE_ATTACH_FLUSH_BEGIN) {
        if (!pvr_fw_heap_publish(heap) || pvr_gpu_service_mmu_flush(service, 1, a->deadline) < 0)
            return -1;
        atomic_store(&a->phase, PVR_COMPUTE_ATTACH_FLUSH);
        return 0;
    }
    if (phase == PVR_COMPUTE_ATTACH_FLUSH) {
        int flushed = pvr_gpu_service_mmu_flush(service, 0, a->deadline);
        if (flushed <= 0) return flushed;
        if (!pvr_fw_heap_flushed(heap)) return -1;
        if (!q->owner->allocation.id) {
            if (a->destroy_generation) return unlink_context(primary, q) ? 0 : -1;
            if (!a733_gpu_queue_free_live(q->owner)) return -1;
            a->candidate = NULL;
            attach_reply(primary, GPU_QUEUE_REFUSED);
            return 1;
        }
        atomic_store(&a->phase, PVR_COMPUTE_ATTACH_FORMAT);
        return 0;
    }
    if (phase != PVR_COMPUTE_ATTACH_FORMAT) return -1;
    const int formatted = pvr_compute_queue_poll(q);
    if (formatted <= 0) return formatted;
    atomic_store(&q->next, pvr_compute_queue_next(primary));
    atomic_store(&primary->next, q);
    a->generation = q->generation;
    a->candidate = NULL;
    attach_reply(primary, GPU_QUEUE_OK);
    return 1;
}

void pvr_compute_queue_attach_abort(struct pvr_compute_queue *primary)
{
    if (atomic_load(&primary->attach.phase) != PVR_COMPUTE_ATTACH_IDLE)
        attach_reply(primary, GPU_QUEUE_FAULT);
}

int pvr_compute_queue_event(struct pvr_compute_queue *q, const unsigned char command[88])
{
    struct pvr_gpu_event event;
    if (!q || pvr_gpu_event_decode(command, 88, &event) != PVR_GPU_EVENT_DECODE_OK) {
        if (q) q->error = GPU_QUEUE_RESET;
        return 0;
    }
    if (event.kind == PVR_GPU_EVENT_RESET) {
        /* pvr_rogue_fwif.h:1343-1355 reports the server common-context ID.
         * The firmware address is the KICK destination, not the event ID. */
        const uint32_t context_id = q->owner->heap ? q->owner->allocation.id : 1;
        if (!(event.data.reset.flags & PVR_GPU_RESET_ALL_CONTEXTS) && event.data.reset.context != context_id)
            return 1;
        q->error = GPU_QUEUE_RESET;
        q->reset_pending = 1;
        return 2;
    }
    return 1;
}
void pvr_compute_queue_abort(struct pvr_compute_queue *q)
{
    if (!q || q->phase == PVR_COMPUTE_QUEUE_FAILED) return;
    if (q->service->config.job_irq_ack) pvr_compute_fast_seal(q);
    q->phase = PVR_COMPUTE_QUEUE_FAILED;
    os_accel_compute_event(&q->observations, OS_ACCEL_ABORT, 0);
    if (q->client.phase != PVR_CCCB_NEW) (void)pvr_cccb_abort(&q->client);
    atomic_store(&q->lost, 1); atomic_store(&q->recovering, 0);
    if (q->service->config.job_irq_ack) for (unsigned i = 0; i < q->client_count; ++i)
        if (q->clients[i].task) xTaskNotifyGiveIndexed(q->clients[i].task, PVR_COMPUTE_FAST_NOTIFY);
}
#define REC_FAIL(code, val) do { pvr_gpu_crumb_fail(PVR_GPU_CRUMB_RECOVERY, (code), __LINE__, (val), PVR_GPU_CRUMB_HERE()); return 0; } while (0)
int pvr_compute_queue_recovered(struct pvr_compute_queue *q)
{
    if (!q) return 0;
    if (!atomic_load(&q->recovering) || atomic_load(&q->lost) || q->service->phase != PVR_GPU_SERVICE_RECOVERING)
        REC_FAIL(1, (uint32_t)q->service->phase << 16 | !!atomic_load(&q->lost) << 1 | !!atomic_load(&q->recovering));
    if (!a733_gpu_backend_stopped(q->service->config.context, q->service))
        REC_FAIL(2, (uint32_t)q->service->stop.phase << 16 | q->service->stop.isolation_observed);
    os_accel_compute_event(&q->observations, OS_ACCEL_ABORT, 0);
    if (q->service->config.job_irq_ack) {
        pvr_compute_fast_seal(q);
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
        /* The retained NC timeline still belongs to this epoch. Read it
         * before prepare() seeds the next epoch with the submitted serial.
         * This observation never advances the completion frontier. */
        if (q->fast.peer_pending_at_seal && q->timeline_serial == 2 &&
            read_nc32_acquire(q->firmware[TIMELINE].storage.cpu) == 2)
            q->fast.peer_observation |= GPU_QUEUE_PEER_UPDATE_AFTER_SEAL;
#endif
        /* The guilty job fails with the latched error. Every other job in flight
         * lost its execution to the reset and fails with GPU_QUEUE_RESET; its
         * submitter decides whether to resubmit, and the driver never replays it.
         * Linux marks the context with unfinished jobs faulty after a reset
         * (bsp/drivers/gpu/imagination/pvr_queue.c:790-815), and drm_sched
         * deprecates resubmission (drivers/gpu/drm/scheduler/sched_main.c:559-575).
         * Without a guilty job (a device error) every job carries that error. */
        const uint32_t guilty = q->fast.guilty;
        const uint32_t completed = atomic_load_explicit(&q->fast.completed, memory_order_acquire);
        for (unsigned i = 0; i < q->fast.capacity; ++i) {
            struct pvr_compute_fast_entry *e = &q->fast.entry[i];
            if (!e->serial || e->fault) continue;
            if (e->serial <= completed) {
                /* A single timeline update can cover a late batch. Preserve
                 * timely outputs and resolve every missed deadline here so
                 * collecting another fence cannot reset the device again. */
                uint64_t done = atomic_load_explicit(&e->done_us, memory_order_relaxed);
                if (!timely(e->kicked, done, e->deadline)) e->fault = GPU_QUEUE_HANG;
                continue;
            }
            e->fault = guilty && e->serial != guilty ? GPU_QUEUE_RESET : q->error ? q->error : GPU_QUEUE_RESET;
        }
        q->fast.guilty = 0;
        for (unsigned i = 0; i < q->client_count; ++i) {
            atomic_store_explicit(&q->clients[i].fault_through, q->timeline_serial, memory_order_seq_cst);
            if (atomic_exchange_explicit(&q->clients[i].waiter, 0, memory_order_seq_cst) && q->clients[i].task)
                xTaskNotifyGiveIndexed(q->clients[i].task, PVR_COMPUTE_FAST_NOTIFY);
        }
        atomic_store(&q->fast.irq_error, 0); atomic_store(&q->fast.fault_claimed, 0); q->owed = 0;
    } else if (q->owed) {
        struct pvr_compute_queue_client_view v;
        if (!pvr_compute_queue_client_view(q, q->active_client, &v)) REC_FAIL(3, q->active_client);
        if (atomic_load(v.slot_state) != PVR_COMPUTE_QUEUE_TAKEN) REC_FAIL(4, atomic_load(v.slot_state));
        atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_CLOSED);
        if (post(q, q->job.sequence, GPU_QUEUE_FAULT, q->error, 0) != 1) REC_FAIL(5, q->job.sequence);
    }
    q->reset_pending = 0; q->held = 0; q->phase = PVR_COMPUTE_QUEUE_READY;
    return 1;
}
#undef REC_FAIL
int pvr_compute_queue_close(struct pvr_compute_queue *q)
{
    if (!q || q->phase != PVR_COMPUTE_QUEUE_READY || q->owed ||
        !pvr_compute_queue_clients_idle(q) || atomic_load(&q->lost)) return 0;
    for (unsigned i = 0; i < q->client_count; ++i) {
        unsigned idle = PVR_COMPUTE_QUEUE_IDLE;
        if (!atomic_compare_exchange_strong(&q->clients[i].slot_state, &idle, PVR_COMPUTE_QUEUE_CLOSED)) {
            while (i) atomic_store(&q->clients[--i].slot_state, PVR_COMPUTE_QUEUE_IDLE);
            return 0;
        }
    }
    if (q->service->config.job_irq_ack) pvr_compute_fast_seal(q);
    return 1;
}
int pvr_compute_queue_quiesce(struct pvr_compute_queue *q, uint32_t *abandoned)
{
    if (!q || !abandoned || !atomic_load(&q->final_close) ||
        xTaskGetCurrentTaskHandle() != q->service->worker || atomic_load(&q->lost)) return -1;
    if (atomic_load(&q->recovering)) return 0;
    const int direct = q->service->config.job_irq_ack != NULL;
    for (unsigned i = 0; i < q->client_count; ++i) {
        struct pvr_compute_queue_client_view v;
        if (!pvr_compute_queue_client_view(q, i, &v)) continue;
        if (direct) {
            while (atomic_load(v.client_owed)) {
                struct gpu_queue_record record = {0};
                int r = pvr_compute_fast_collect(q, i, 0, 0, &record);
                if (r == GPU_QUEUE_OK) ++*abandoned;
                else if (r == GPU_QUEUE_FAULT) {
                    /* Isolation retires HANG and RESET without output.
                     * A lost queue returns FAULT without writing a record. */
                    if (record.detail != GPU_QUEUE_HANG && record.detail != GPU_QUEUE_RESET) return -1;
                } else break;
            }
            continue;
        }
        if (q->phase != PVR_COMPUTE_QUEUE_READY || q->owed ||
            atomic_load(v.slot_state) != PVR_COMPUTE_QUEUE_IDLE) continue;
        struct gpu_queue_record record;
        (void)xQueueReceive(v.completions, &record, 0);
        *abandoned += atomic_exchange(v.client_owed, 0);
    }
    if (direct && !pvr_compute_fast_lock(q)) return 0;
    int idle = q->phase == PVR_COMPUTE_QUEUE_READY && !q->owed && pvr_compute_queue_clients_idle(q);
    if (direct) pvr_compute_fast_unlock(q);
    return idle;
}
int pvr_compute_queue_deadline(const struct pvr_compute_queue *q, uint64_t *out)
{
    if (!q || !out) return 0;
    if (q->phase == PVR_COMPUTE_QUEUE_IN_FLIGHT) {
        *out = q->deadline;
        if (!q->kicked && q->job.not_after_us && q->job.not_after_us < *out) *out = q->job.not_after_us;
        return 1;
    }
    uint64_t end = UINT64_MAX;
    for (unsigned i = 0; i < q->client_count; ++i) {
        struct pvr_compute_queue_client_view v;
        if (pvr_compute_queue_client_view((struct pvr_compute_queue *)q, i, &v) &&
            atomic_load(v.slot_state) == PVR_COMPUTE_QUEUE_SUBMITTED) {
            uint64_t candidate = atomic_load(v.not_after);
            if (candidate && candidate < end) end = candidate;
        }
    }
    if (end == UINT64_MAX) return 0;
    *out = end;
    return 1;
}
int pvr_compute_queue_submitting(const struct pvr_compute_queue *q)
{
    return q && (q->phase == PVR_COMPUTE_QUEUE_PUBLISHED || q->phase == PVR_COMPUTE_QUEUE_FORMAT ||
        (q->phase == PVR_COMPUTE_QUEUE_READY && !q->held &&
         client_in_state(q, PVR_COMPUTE_QUEUE_SUBMITTED)));
}
uint64_t pvr_compute_queue_progress(const struct pvr_compute_queue *q)
{
    if (!q) return 0;
    uint64_t progress = (uint64_t)q->phase | (uint64_t)q->client.phase << 8 |
        (uint64_t)q->client.cursor << 16 | (uint64_t)q->sequence << 32;
    const unsigned attach_phase = atomic_load(&q->attach.phase);
    if (attach_phase >= PVR_COMPUTE_ATTACH_BUILD && attach_phase <= PVR_COMPUTE_ATTACH_DRAIN_READERS) {
        progress ^= ((uint64_t)attach_phase << 24) ^ q->attach.cleanup.serial;
        const struct pvr_compute_queue *candidate = q->attach.candidate;
        if (candidate) progress ^= (uint64_t)candidate->publish_index << 12 |
            (uint64_t)candidate->publish_page << 16 | (uint64_t)candidate->owner->vm.cursor << 32;
    }
    return progress;
}
int pvr_compute_queue_hold(struct pvr_compute_queue *q)
{
    if (!q || atomic_load(&q->lost)) return 0;
    q->held = 1;
    return q->phase == PVR_COMPUTE_QUEUE_READY && !client_in_state(q, PVR_COMPUTE_QUEUE_RESERVED);
}
int pvr_compute_queue_release(struct pvr_compute_queue *q)
{ if (!q || !q->held || atomic_load(&q->lost)) return 0; q->held = 0; return 1; }
int pvr_compute_queue_reopen(struct pvr_compute_queue *q)
{ return q ? a733_gpu_queue_reopen(q->owner) : 0; }
int pvr_compute_queue_wake(struct pvr_compute_queue *q)
{ if (!q) return 0; atomic_store(&q->wake, 0); return 1; }
