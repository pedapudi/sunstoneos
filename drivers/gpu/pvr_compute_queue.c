/* Unified PowerVR compute queue: queued worker-polled and direct caller-submitted
 * paths share slot init, admission, staging, cache maintenance, CCCB encoding,
 * completion validation, fault latching, and recovery. */
#include "sunstone_accel_obs.h"
#include "pvr_compute_queue.h"
#include "pvr_gpu_service.h"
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
#define RING_BYTES 1024u
#define PREFIX_BYTES ((A733_GPU_QUEUE_JOB_PAGES + GPU_QUEUE_PROGRAM_PAGES) * PAGE)

int pvr_compute_queue_client_view(struct pvr_compute_queue *q, unsigned client,
    struct pvr_compute_queue_client_view *out)
{
    if (!q || !out || client >= GPU_QUEUE_CLIENTS) return 0;
    if (!client) {
        if (!q->completions) return 0;
        *out = (struct pvr_compute_queue_client_view){q->completions, &q->slot_state,
            &q->client_owed, &q->application_sequence, &q->not_after, &q->slot};
        return 1;
    }
    if (!q->peer.completions) return 0;
    *out = (struct pvr_compute_queue_client_view){q->peer.completions, &q->peer.slot_state,
        &q->peer.client_owed, &q->peer.sequence, &q->peer.not_after, &q->peer.slot};
    return 1;
}
int pvr_compute_queue_clients_idle(struct pvr_compute_queue *q)
{
    if (!q) return 0;
    for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i) {
        struct pvr_compute_queue_client_view v;
        if (!pvr_compute_queue_client_view(q, i, &v)) { if (!i) return 0; continue; }
        unsigned s = atomic_load(v.slot_state);
        if ((s != PVR_COMPUTE_QUEUE_IDLE && s != PVR_COMPUTE_QUEUE_CLOSED) ||
            atomic_load(v.client_owed) || uxQueueMessagesWaiting(v.completions)) return 0;
    }
    return 1;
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
    size_t limit = r == PVR_CCCB_CONTROL ? PVR_CCCB_CONTROL_BYTES : RING_BYTES;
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
static int latch_fault(struct pvr_compute_queue *q, unsigned error, uint32_t input, unsigned line)
{
    unsigned unclaimed = 0;
    if (!atomic_compare_exchange_strong_explicit(&q->fast.fault_claimed, &unclaimed, 1,
            memory_order_acq_rel, memory_order_relaxed)) return 0;
    q->fast.fault_observed = input;
    q->fast.fault_submitted = atomic_load_explicit(&q->fast.submitted, memory_order_acquire);
    q->fast.fault_line = line;
    atomic_store_explicit(&q->fast.irq_error, error, memory_order_release);
    return 1;
}
static int fast_fail(struct pvr_compute_queue *q, unsigned detail, uint32_t input, unsigned line)
{
    if (latch_fault(q, detail, input, line))
        pvr_gpu_crumb_fail(PVR_GPU_CRUMB_QUEUE, detail, line, input, PVR_GPU_CRUMB_HERE());
    q->error = detail;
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
    if (!bytes || (output ? !(l->access & SS_ACCESS_GPU_WRITE) : !(l->access & SS_ACCESS_WRITE))) return 1;
    uint64_t first = off & ~UINT64_C(63), end = (off + bytes + 63) & ~UINT64_C(63);
    return aarch64_device_cache(output ? AARCH64_CACHE_CLEAN_INVALIDATE : AARCH64_CACHE_CLEAN,
        (uintptr_t)(l->address + first), (size_t)(end - first));
}
static int maintain(const struct pvr_compute_queue *q, const struct gpu_queue_job *job, int output)
{
    for (unsigned i = 0; i < job->bindings; ++i)
        if (!cache_range(&q->lease[job->binding[i].lease], job->binding[i].sync_offset,
                job->binding[i].sync_bytes, output)) return 0;
    return 1;
}
static int finish_job_output(struct pvr_compute_queue *q, const struct gpu_queue_job *job,
    uint64_t kicked, uint64_t completed, uint64_t deadline, uint32_t *duration_out)
{
    if (completed < kicked || completed >= deadline) return GPU_QUEUE_HANG;
    if (!maintain(q, job, 1)) return GPU_QUEUE_MAINTENANCE;
    ++q->completed_jobs;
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
    q->fast.payload[index].binding0 = b0;
}
/* Unified admission, pre/post-stage deadline check, slot encoding and cache maintenance.
 * Returns: 0 = staged (now/deadline filled), >0 = refused detail, -1 = service fault, -2 = cache fault. */
static int prepare_job(struct pvr_compute_queue *q, unsigned client, unsigned slot_index,
    unsigned char *page, uint64_t gpu, const struct gpu_queue_job *job, int direct,
    uint64_t *now_out, uint64_t *deadline_out)
{
    unsigned detail = pvr_compute_queue_admit_job(q, client, job, 1);
    uint64_t now;
    if (!direct || job->not_after_us) {
        if (!queue_now(q, direct, &now)) return -1;
        if (job->not_after_us && now >= job->not_after_us) detail = GPU_QUEUE_DEADLINE;
    }
    if (detail) return (int)detail;
    uint64_t *last_b0 = &q->fast.payload[slot_index].binding0;
    uint32_t *last_groups = q->fast.payload[slot_index].groups;
    uint64_t b0 = q->lease[job->binding[0].lease].address + job->binding[0].address;
    int ptr_chg = *last_b0 != b0;
    int grp_chg = q->coefficients == 7 && memcmp(last_groups, job->groups, sizeof(job->groups));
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
        *last_b0 = b0;
        memcpy(last_groups, job->groups, sizeof(job->groups));
    }
    unsigned bytes = 0;
    if (inline_block) {
        (void)pvr_compute_job_grid_inline(page, q->lease, job);
    } else {
        unsigned char *args = page + PVR_COMPUTE_QUEUE_ARGUMENTS;
        for (unsigned i = 1; i < job->bindings; ++i)
            pvr_put64(args + 8 * (i - 1), q->lease[job->binding[i].lease].address + job->binding[i].address);
        bytes = 8 * (job->bindings - 1) + job->argument_bytes;
        memcpy(args + 8 * (job->bindings - 1), job->arguments, job->argument_bytes);
    }
    uint32_t pds = (uint32_t)(gpu - UINT64_C(0xda00000000));
    (void)pvr_compute_job_grid_cdm_data(page + PVR_COMPUTE_QUEUE_CDM, pds, pds + PVR_COMPUTE_QUEUE_FENCE,
        job->groups, q->common_words, pvr_compute_job_pds_data_units(q->abi));
    if (!maintain(q, job, 0)) return -2;
    if (!(direct && q->payload_cache)) {
        const int line1 = ptr_chg || inline_block;
        if ((line1 || grp_chg) && !aarch64_device_cache(AARCH64_CACHE_CLEAN,
                (uintptr_t)page + (grp_chg ? 0 : 64), grp_chg && line1 ? 128 : 64)) return -2;
        if (!aarch64_device_cache(AARCH64_CACHE_CLEAN, (uintptr_t)page + PVR_COMPUTE_QUEUE_CDM,
                (PVR_COMPUTE_QUEUE_ARGUMENTS - PVR_COMPUTE_QUEUE_CDM + bytes + 63) & ~63u)) return -2;
    }
    if (!queue_now(q, direct, &now)) return -1;
    if (job->not_after_us && now >= job->not_after_us) return GPU_QUEUE_DEADLINE;
    if (!a733_deadline_after(now, q->job_us, deadline_out)) return -1;
    *now_out = now;
    return 0;
}
static void prepare_commands(const struct pvr_compute_queue *q, uint64_t gpu, uint32_t ext_ref,
    uint32_t int_ref, uint32_t serial, unsigned char cmd[96], unsigned char upd[8],
    struct pvr_cccb_command out[2])
{
    memset(cmd, 0, 96);
    pvr_compute_job_command(cmd, 0, gpu + PVR_COMPUTE_QUEUE_CDM, q->resume);
    pvr_put32(upd, q->firmware_address[TIMELINE]);
    pvr_put32(upd + 4, serial);
    out[0] = (struct pvr_cccb_command){PVR_CCB_MAGIC | PVR_CCCB_TASK | 205u, 96, ext_ref, int_ref, cmd};
    out[1] = (struct pvr_cccb_command){PVR_CCB_MAGIC | 213u, 8, 0, 0, upd};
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
int pvr_compute_fast_lock(struct pvr_compute_queue *q)
{
    unsigned unlocked = 0;
    return atomic_compare_exchange_strong_explicit(&q->fast.locked, &unlocked, 1,
        memory_order_acquire, memory_order_relaxed);
}
static void notify_waiters(struct pvr_compute_queue *q)
{
    uint32_t completed = atomic_load_explicit(&q->fast.completed, memory_order_acquire);
    for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i) {
        if (atomic_exchange_explicit(&q->fast.lock_waiter[i], 0, memory_order_acq_rel))
            xTaskNotifyGiveIndexed(q->fast.task[i], PVR_COMPUTE_FAST_NOTIFY);
        unsigned target = atomic_load_explicit(&q->fast.waiter[i], memory_order_acquire);
        if (target && ((target <= completed && !atomic_load(&q->fast.irq_error)) ||
                target <= atomic_load_explicit(&q->fast.fault_through[i], memory_order_acquire)) &&
            atomic_compare_exchange_strong(&q->fast.waiter[i], &target, 0))
            xTaskNotifyGiveIndexed(q->fast.task[i], PVR_COMPUTE_FAST_NOTIFY);
    }
}
void pvr_compute_fast_unlock(struct pvr_compute_queue *q)
{
    /* Store-buffering pair with direct_wait_core, which stores lock_waiter or
     * waiter and then loads locked: both sides are seq_cst, so at least one
     * side sees the other. Release/acquire alone permits both to miss (an
     * RCpc LDAPR may pass the earlier STLR); on armv8-a both compile to
     * STLR/LDAR either way. */
    atomic_store_explicit(&q->fast.locked, 0, memory_order_seq_cst);
#ifdef SUNSTONE_A733_OS
    if (atomic_exchange_explicit(&q->owner_waiting, 0, memory_order_acq_rel))
        xTaskNotifyGive(q->service->worker);
    unsigned waiting = 0;
    for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i)
        waiting |= atomic_load_explicit(&q->fast.lock_waiter[i], memory_order_seq_cst) |
            atomic_load_explicit(&q->fast.waiter[i], memory_order_seq_cst);
    if (waiting) { taskENTER_CRITICAL(); notify_waiters(q); taskEXIT_CRITICAL(); }
    if (atomic_load_explicit(&q->lifecycle_waiting, memory_order_acquire))
        pvr_gpu_service_notify_clients(q->service);
#else
    notify_waiters(q);
#endif
}
unsigned pvr_compute_fast_snapshot_locked(struct pvr_compute_queue *q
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
    /* Qualification image only: until the first completion of the session is
     * observed, observe none, so the owner's first job reaches its deadline on
     * the path applications use and jobs submitted behind it are in flight at
     * the reset. The firmware still executes every job. */
    if (!completed) value = 0;
#endif
    if (value > completed) {
        uint64_t now;
        if (!q->service->config.job_now || !q->service->config.job_now(q->service->config.context, &now) ||
            value - completed > PVR_COMPUTE_FAST_DEPTH) {
            latch_fault(q, GPU_QUEUE_SERVICE, value, __LINE__); return 0;
        }
        for (unsigned s = completed; s < value; ++s) {
            atomic_store_explicit(&q->fast.done_us[s % PVR_COMPUTE_FAST_DEPTH], now, memory_order_relaxed);
#ifdef SUNSTONE_GPU_FAST_TIMING
            atomic_store_explicit(&q->fast.irq_counter[s % PVR_COMPUTE_FAST_DEPTH], irq_counter, memory_order_relaxed);
#endif
        }
        /* Store-buffering pair with direct_wait_core (store waiter, load
         * completed): seq_cst on both sides, as in pvr_compute_fast_unlock. */
        os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_FENCE_DONE, value);
        atomic_store_explicit(&q->fast.completed, value, memory_order_seq_cst);
    }
    unsigned mask = 0;
    for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i) {
        unsigned target = atomic_load_explicit(&q->fast.waiter[i], memory_order_seq_cst);
        if (target && target <= value && atomic_compare_exchange_strong_explicit(
                &q->fast.waiter[i], &target, 0, memory_order_acq_rel, memory_order_relaxed))
            mask |= 1u << i;
    }
    return mask;
}
void pvr_compute_fast_notify_mask(struct pvr_compute_queue *q, unsigned mask, BaseType_t *woken)
{
    for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i) {
        if (!(mask & (1u << i))) continue;
        if (woken) vTaskNotifyGiveIndexedFromISR(q->fast.task[i], PVR_COMPUTE_FAST_NOTIFY, woken);
        else xTaskNotifyGiveIndexed(q->fast.task[i], PVR_COMPUTE_FAST_NOTIFY);
    }
}
void pvr_compute_fast_snapshot(struct pvr_compute_queue *q, BaseType_t *woken
#ifdef SUNSTONE_GPU_FAST_TIMING
    , uint64_t irq_counter
#endif
    )
{
    unsigned mask = pvr_compute_fast_snapshot_locked(q
#ifdef SUNSTONE_GPU_FAST_TIMING
        , irq_counter
#endif
        );
    if (mask) pvr_compute_fast_notify_mask(q, mask, woken);
}
void pvr_compute_fast_ready(struct pvr_compute_queue *q)
{
    const struct pvr_gpu_service_config *c = &q->service->config;
    if (c->job_kick) q->service->queue.direct = (struct pvr_ccb_direct){
        c->resources[PVR_FW_HOST_CONTROL].storage.cpu, c->resources[PVR_FW_HOST_COMMANDS].storage.cpu,
        c->resources[PVR_FW_RETURNS].storage.cpu, c->job_kick, c->context};
    q->fast.task[0] = q->service->clients[0].task; q->fast.task[1] = q->peer.task;
    atomic_store_explicit(&q->fast.submitted, q->timeline_serial, memory_order_release);
    atomic_store_explicit(&q->fast.completed, q->timeline_serial, memory_order_release);
#ifdef SUNSTONE_A733_OS
    atomic_store_explicit(&q->fast.armed_deadline, 0, memory_order_release);
#endif
    pvr_gpu_service_irq_lock(q->service);
    os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_FENCE_BASE, q->timeline_serial);
    atomic_store_explicit(&q->fast.enabled, 1, memory_order_release);
    pvr_gpu_service_irq_unlock(q->service);
}
void pvr_compute_fast_seal(struct pvr_compute_queue *q)
{
    q->service->queue.direct = (struct pvr_ccb_direct){0};
#ifdef SUNSTONE_A733_OS
    atomic_store_explicit(&q->fast.armed_deadline, 0, memory_order_release);
#endif
    pvr_gpu_service_irq_lock(q->service);
    atomic_store_explicit(&q->fast.enabled, 0, memory_order_release);
    pvr_gpu_service_irq_unlock(q->service);
}
static int conflicts(const struct pvr_compute_queue *q, const struct gpu_queue_job *job)
{
    for (unsigned n = 0; n < PVR_COMPUTE_FAST_DEPTH; ++n) {
        const struct pvr_compute_fast_entry *e = &q->fast.entry[n];
        if (!e->serial) continue;
        for (unsigned i = 0; i < job->bindings; ++i) {
            const struct gpu_queue_binding *a = &job->binding[i];
            if (!(q->lease[a->lease].access & SS_ACCESS_GPU_WRITE)) continue;
            uint64_t af = a->sync_bytes ? a->sync_offset : 0;
            uint64_t an = a->sync_bytes ? a->sync_bytes : q->lease[a->lease].bytes;
            for (unsigned j = 0; j < e->job.bindings; ++j) {
                const struct gpu_queue_binding *b = &e->job.binding[j];
                if (a->lease != b->lease) continue;
                uint64_t bf = b->sync_bytes ? b->sync_offset : 0;
                uint64_t bn = b->sync_bytes ? b->sync_bytes : q->lease[b->lease].bytes;
                if (af < bf + bn && bf < af + an) return 1;
            }
        }
    }
    return 0;
}
static int submit_one_locked(struct pvr_compute_queue *q, unsigned client, const struct gpu_queue_job *job,
    uint32_t *fence, unsigned *arm_owner)
{
    unsigned index = q->fast.head;
    if (q->fast.entry[index].serial || conflicts(q, job))
        return pvr_compute_queue_admit_job(q, client, job, 1) ? GPU_QUEUE_REFUSED : GPU_QUEUE_BUSY;
    uint64_t now = 0, deadline = 0;
    unsigned char *page = q->job_cpu + index * PVR_COMPUTE_FAST_STRIDE;
    uint64_t gpu = q->job_gpu + index * PVR_COMPUTE_FAST_STRIDE;
    int staged = prepare_job(q, client, index, page, gpu, job, 1, &now, &deadline);
    if (staged > 0) return GPU_QUEUE_REFUSED;
    if (staged < 0) return FAST_FAIL(q, staged == -2 ? GPU_QUEUE_MAINTENANCE : GPU_QUEUE_SERVICE, job->sequence);
    uint32_t serial = q->timeline_serial + 1;
    unsigned char command[96], update[8];
    struct pvr_cccb_command commands[2];
    prepare_commands(q, gpu, job->sequence, serial, serial, command, update, commands);
    struct pvr_compute_fast_entry *e = &q->fast.entry[index];
    *e = (struct pvr_compute_fast_entry){.job = *job, .kicked = now, .deadline = deadline,
        .serial = serial, .client = client};
    atomic_store_explicit(&q->fast.submitted, serial, memory_order_release);
    enum pvr_cccb_result sent = pvr_cccb_try_submit(&q->client, commands, 2, now, deadline);
    if (sent == PVR_CCCB_AGAIN || sent == PVR_CCCB_INVALID) {
        e->serial = 0;
        atomic_store_explicit(&q->fast.submitted, q->timeline_serial, memory_order_release);
        return sent == PVR_CCCB_AGAIN ? GPU_QUEUE_BUSY : GPU_QUEUE_REFUSED;
    }
    if (sent == PVR_CCCB_OK) os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_FENCE_SUBMIT, serial);
    q->fast.head = (index + 1) % PVR_COMPUTE_FAST_DEPTH; ++q->fast.used;
    q->timeline_serial = serial; q->sequence = job->sequence;
    q->active_client = client; q->owed = 1;
    q->phase = PVR_COMPUTE_QUEUE_IN_FLIGHT; q->kicked = now; q->deadline = deadline;
    struct pvr_compute_queue_client_view v;
    (void)pvr_compute_queue_client_view(q, client, &v);
    atomic_store(v.sequence, job->sequence);
    if (!atomic_fetch_add(v.client_owed, 1))
        atomic_store_explicit(&q->fast.pending[client], serial, memory_order_release);
    atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_TAKEN);
    *fence = serial;
#ifdef SUNSTONE_A733_OS
    uint64_t armed = atomic_load_explicit(&q->fast.armed_deadline, memory_order_relaxed);
    if (!armed || deadline < armed) *arm_owner = 1;
#else
    (void)arm_owner;
#endif
    return sent == PVR_CCCB_OK ? GPU_QUEUE_OK : FAST_FAIL(q, GPU_QUEUE_SERVICE, job->sequence);
}
int pvr_compute_fast_submit_batch(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *jobs, unsigned count, uint32_t *fences, uint32_t *accepted)
{
    if (accepted) *accepted = 0;
    if (!count || count > PVR_COMPUTE_FAST_DEPTH || !jobs || !fences) return GPU_QUEUE_REFUSED;
    if (!pvr_compute_fast_lock(q)) return GPU_QUEUE_BUSY;
    int result = GPU_QUEUE_PARKED;
    unsigned arm_owner = 0;
    if (atomic_load(&q->lost) || atomic_load(&q->fast.irq_error)) { result = GPU_QUEUE_FAULT; goto out; }
    if (!atomic_load_explicit(&q->fast.enabled, memory_order_acquire) || q->held ||
        atomic_load(&q->close_pending) || atomic_load(&q->recovering) ||
        atomic_load(&q->final_close) || q->service->phase != PVR_GPU_SERVICE_READY) goto out;
    result = GPU_QUEUE_OK;
    for (unsigned i = 0; i < count; ++i) {
        fences[i] = 0;
        int r = submit_one_locked(q, client, &jobs[i], &fences[i], &arm_owner);
        if (r != GPU_QUEUE_OK) { if (r == GPU_QUEUE_FAULT && fences[i] && accepted) ++*accepted; result = r; break; }
        if (accepted) ++*accepted;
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
int pvr_compute_fast_submit(struct pvr_compute_queue *q, unsigned client,
    const struct gpu_queue_job *job, uint32_t *fence)
{ uint32_t accepted = 0; return pvr_compute_fast_submit_batch(q, client, job, 1, fence, &accepted); }
int pvr_compute_fast_collect(struct pvr_compute_queue *q, unsigned client, uint32_t serial,
    uint32_t sequence, struct gpu_queue_record *out)
{
    if (!pvr_compute_fast_lock(q)) return GPU_QUEUE_BUSY;
    if (atomic_load(&q->lost)) { pvr_compute_fast_unlock(q); return GPU_QUEUE_FAULT; }
    struct pvr_compute_fast_entry *e = NULL;
    for (unsigned i = 0; i < PVR_COMPUTE_FAST_DEPTH; ++i)
        if (q->fast.entry[i].serial && q->fast.entry[i].client == client &&
            (!serial || (q->fast.entry[i].serial == serial && q->fast.entry[i].job.sequence == sequence)) &&
            (!e || q->fast.entry[i].serial < e->serial)) e = &q->fast.entry[i];
    int result = GPU_QUEUE_REFUSED;
#ifdef SUNSTONE_A733_OS
    unsigned wake_owner = 0;
#endif
    if (!e) goto done;
    if (!e->fault && (atomic_load(&q->fast.irq_error) || atomic_load(&q->recovering) ||
            e->serial > atomic_load_explicit(&q->fast.completed, memory_order_acquire))) {
        result = PVR_COMPUTE_FAST_PENDING; goto done;
    }
    uint32_t duration = 0;
    if (!e->fault) {
        uint64_t completed = atomic_load_explicit(&q->fast.done_us[(e->serial - 1) % PVR_COMPUTE_FAST_DEPTH], memory_order_relaxed);
        int ferr = finish_job_output(q, &e->job, e->kicked, completed, e->deadline, &duration);
        if (ferr) { FAST_FAIL(q, (unsigned)ferr, e->serial); result = PVR_COMPUTE_FAST_PENDING; goto done; }
    }
    result = e->fault ? GPU_QUEUE_FAULT : GPU_QUEUE_OK;
    *out = (struct gpu_queue_record){e->job.sequence, (uint16_t)result, (uint16_t)e->fault, duration, 0};
#ifdef SUNSTONE_GPU_FAST_TIMING
    atomic_store_explicit(&q->fast.last_irq[client], e->fault ? 0 :
        atomic_load_explicit(&q->fast.irq_counter[(e->serial - 1) % PVR_COMPUTE_FAST_DEPTH], memory_order_relaxed),
        memory_order_release);
#endif
    e->serial = 0; --q->fast.used;
    if (!q->fast.used && !atomic_load(&q->recovering) &&
        (q->phase == PVR_COMPUTE_QUEUE_IN_FLIGHT || q->phase == PVR_COMPUTE_QUEUE_READY)) {
        q->phase = PVR_COMPUTE_QUEUE_READY; q->owed = 0;
    }
    uint32_t next = 0;
    for (unsigned i = 0; i < PVR_COMPUTE_FAST_DEPTH; ++i)
        if (q->fast.entry[i].serial && q->fast.entry[i].client == client &&
            (!next || q->fast.entry[i].serial < next)) next = q->fast.entry[i].serial;
    atomic_store_explicit(&q->fast.pending[client], next, memory_order_release);
    struct pvr_compute_queue_client_view v;
    (void)pvr_compute_queue_client_view(q, client, &v);
    if (atomic_fetch_sub(v.client_owed, 1) == 1)
        atomic_store(v.slot_state, atomic_load(&q->fast.enabled) ? PVR_COMPUTE_QUEUE_IDLE : PVR_COMPUTE_QUEUE_CLOSED);
done:
#ifdef SUNSTONE_A733_OS
    wake_owner = result == PVR_COMPUTE_FAST_PENDING &&
        atomic_load_explicit(&q->fast.irq_error, memory_order_acquire);
#endif
    pvr_compute_fast_unlock(q);
#ifdef SUNSTONE_A733_OS
    if (wake_owner) xTaskNotifyGive(q->service->worker);
    if (result == GPU_QUEUE_OK || result == GPU_QUEUE_FAULT) pvr_gpu_service_notify_clients(q->service);
#endif
    return result;
}
int pvr_compute_fast_poll(struct pvr_compute_queue *q)
{
    unsigned error = atomic_load_explicit(&q->fast.irq_error, memory_order_acquire);
    if (error) { q->error = error; return -1; }
    uint32_t completed = atomic_load_explicit(&q->fast.completed, memory_order_acquire);
    uint64_t now;
    if (!queue_now(q, 1, &now)) { FAST_FAIL(q, GPU_QUEUE_SERVICE, q->timeline_serial); return -1; }
    struct pvr_compute_fast_entry *first = NULL;
    for (unsigned i = 0; i < PVR_COMPUTE_FAST_DEPTH; ++i) {
        struct pvr_compute_fast_entry *e = &q->fast.entry[i];
        if (!e->serial || e->fault || e->serial <= completed) continue;
        if (!first || e->serial < first->serial) first = e;
    }
    if (!first) { q->phase = PVR_COMPUTE_QUEUE_READY; q->owed = 0; return 0; }
    q->phase = PVR_COMPUTE_QUEUE_IN_FLIGHT; q->deadline = first->deadline; q->kicked = first->kicked; q->owed = 1;
    if (now >= first->deadline) {
        /* The job whose deadline expired is the guilty one, as drm_sched_stop()
         * names the timed-out job (drivers/gpu/drm/scheduler/sched_main.c:438).
         * Recovery handles it, so it is not a board failure record; the
         * recovery breadcrumbs carry the guilty serial. */
        if (latch_fault(q, GPU_QUEUE_HANG, first->serial, __LINE__)) q->fast.guilty = first->serial;
        q->error = GPU_QUEUE_HANG;
        return -1;
    }
    return 0;
}

/* ---- Lifecycle, queued worker submission, and recovery ---- */
int pvr_compute_queue_bind(struct pvr_compute_queue *q, struct pvr_gpu_service *g,
    struct pvr_gpu_service_config *c)
{
    if (!q || !g || !c || !q->owner || q->phase || g->initialized || c->compute_queue || c->compute ||
        c->graphics || c->free_lists.count || xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    q->service = g;
    for (unsigned i = 0; i < PVR_COMPUTE_QUEUE_OBJECTS; ++i)
        q->objects[i] = (struct pvr_mips_object){q->firmware[i].pages, 1, q->firmware_address[i], PVR_MIPS_UNCACHED};
    q->completions = xQueueCreateStatic(1, sizeof(struct gpu_queue_record), q->completion_storage, &q->completion_state);
    if (!q->completions) return 0;
    atomic_store(&q->slot_state, PVR_COMPUTE_QUEUE_CLOSED);
    atomic_store(&q->peer.slot_state, PVR_COMPUTE_QUEUE_CLOSED);
    q->phase = PVR_COMPUTE_QUEUE_BOUND; c->compute_queue = q;
    return 1;
}
int pvr_compute_queue_create(struct pvr_compute_queue *q, const struct gpu_queue_context_config *c)
{
    if (!q || !c || q->phase != PVR_COMPUTE_QUEUE_BOUND || q->service->phase != PVR_GPU_SERVICE_COLD ||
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
        p.code_bytes > GPU_QUEUE_PROGRAM_BYTES || p.temps > 252 ||
        (p.coefficients != 3 && p.coefficients != 7) || !p.local_size[0] || !p.local_size[1] ||
        !p.local_size[2] || local > 32 || local * p.local_size[2] != 32 ||
        !a733_span_excl_nonempty(p.code, p.code_bytes) || begin >= end || code < begin || code >= end ||
        p.code_bytes > end - code ||
        !a733_ranges_disjoint_nonempty(p.code, p.code_bytes, (void *)q->owner->payload_extent.cpu, PREFIX_BYTES)) return 0;
    if (!a733_gpu_queue_create(q->owner, c)) return 0;
    unsigned char *page = (unsigned char *)q->owner->payload_extent.cpu;
    memset(page, 0, PREFIX_BYTES);
    memcpy(page + A733_GPU_QUEUE_JOB_PAGES * PAGE, p.code, p.code_bytes);
    q->task_word = (A733_GPU_QUEUE_PROGRAM_GPU - UINT64_C(0xe000000000)) | ((uint64_t)((p.temps + 3) / 4) << 35);
    q->coefficients = p.coefficients; q->common_words = common_words; q->job_us = c->job_us; q->abi = p.abi;
    uint64_t b0 = q->lease[0].address;
    init_slot_pds(q, page, A733_GPU_QUEUE_JOB_GPU, 0, b0);
    if (q->service->config.job_irq_ack) for (unsigned i = 0; i < PVR_COMPUTE_FAST_DEPTH; ++i) {
        unsigned char *slot = q->job_cpu + i * PVR_COMPUTE_FAST_STRIDE;
        memset(slot, 0, PVR_COMPUTE_FAST_STRIDE);
        init_slot_pds(q, slot, q->job_gpu + i * PVR_COMPUTE_FAST_STRIDE, i, b0);
    }
    memset(q->command, 0, sizeof(q->command));
    pvr_compute_job_command(q->command, 0, A733_GPU_QUEUE_JOB_GPU + PVR_COMPUTE_QUEUE_CDM, q->resume);
    for (unsigned i = 0; i < q->lease_count; ++i)
        if (!cache_range(&q->lease[i], 0, q->lease[i].bytes, 1)) { q->error = GPU_QUEUE_MAINTENANCE; return 0; }
    q->generation = 1; q->phase = PVR_COMPUTE_QUEUE_CREATED;
    return 1;
}
unsigned pvr_compute_queue_objects(struct pvr_compute_queue *q, struct pvr_mips_object *out, unsigned n)
{
    if (!q || !out || n < PVR_COMPUTE_QUEUE_OBJECTS) return 0;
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
    if (!aarch64_device_cache(AARCH64_CACHE_CLEAN, q->owner->payload_extent.cpu, PREFIX_BYTES)) {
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
        if (q->job.not_after_us) {
            uint64_t now;
            if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
            if (now >= q->job.not_after_us) {
                q->client.phase = PVR_CCCB_IDLE; q->client.cursor = q->client.write;
                struct pvr_compute_queue_client_view v;
                if (!pvr_compute_queue_client_view(q, q->active_client, &v)) return fault(q, GPU_QUEUE_SERVICE);
                atomic_store(v.sequence, q->previous_sequence);
                q->timeline_serial = q->timeline_previous; q->phase = PVR_COMPUTE_QUEUE_READY;
                atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
                os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_CANCEL, 0);
                return post(q, q->job.sequence, GPU_QUEUE_REFUSED, GPU_QUEUE_DEADLINE, 0);
            }
        }
        uint32_t phase = q->client.phase, cursor = q->client.cursor, index = q->client.index;
        enum pvr_cccb_result r = pvr_cccb_poll(&q->client);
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
    unsigned selected = 2;
    for (unsigned i = 0; i < 2; ++i) {
        unsigned client = (q->next_client + i) % 2, state = PVR_COMPUTE_QUEUE_SUBMITTED;
        if (!pvr_compute_queue_client_view(q, client, &v)) continue;
        if (q->held) {
            uint64_t end = atomic_load(v.not_after), now;
            if (!end || atomic_load(v.slot_state) != PVR_COMPUTE_QUEUE_SUBMITTED) continue;
            if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
            if (now < end) continue;
        }
        if (atomic_compare_exchange_strong(v.slot_state, &state, PVR_COMPUTE_QUEUE_TAKEN)) { selected = client; break; }
    }
    if (selected == 2) return 0;
    q->active_client = selected; q->next_client = (selected + 1) % 2;
    q->job = *v.slot; q->owed = 1; atomic_store(v.not_after, 0);
    q->crumb_pending = 1;
    sunstone_crumb(q->active_client ? SUNSTONE_CRUMB_GPU_PEER_SUBMIT : SUNSTONE_CRUMB_GPU_SUBMIT, q->job.sequence);
    if (timeline(q) != q->timeline_serial || q->client.phase != PVR_CCCB_IDLE) {
        unsigned detail = pvr_compute_queue_admit_job(q, q->active_client, &q->job, 1);
        uint64_t now;
        if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
        if (q->job.not_after_us && now >= q->job.not_after_us) detail = GPU_QUEUE_DEADLINE;
        if (detail) { atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE); return post(q, q->job.sequence, GPU_QUEUE_REFUSED, detail, 0); }
        return fault(q, GPU_QUEUE_TIMELINE);
    }
    uint64_t now = 0, deadline = 0;
    int staged = prepare_job(q, q->active_client, 0, (unsigned char *)q->owner->payload_extent.cpu,
        A733_GPU_QUEUE_JOB_GPU, &q->job, 0, &now, &deadline);
    if (staged > 0) {
        atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
        return post(q, q->job.sequence, GPU_QUEUE_REFUSED, (unsigned)staged, 0);
    }
    if (staged < 0) return fault(q, staged == -2 ? GPU_QUEUE_MAINTENANCE : GPU_QUEUE_SERVICE);
    os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_SUBMIT, 0);
    q->deadline = deadline; q->timeline_previous = q->timeline_serial;
    struct pvr_cccb_command commands[2];
    prepare_commands(q, A733_GPU_QUEUE_JOB_GPU, 1, 1, ++q->timeline_serial, q->command, q->update, commands);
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
            int ferr = finish_job_output(q, &q->job, q->kicked, now, q->deadline, &duration);
            if (ferr) return fault(q, (unsigned)ferr);
            if (pvr_gpu_service_now(q->service, &now) != 1) return fault(q, GPU_QUEUE_SERVICE);
            if (now >= q->deadline) return fault(q, GPU_QUEUE_HANG);
            q->phase = PVR_COMPUTE_QUEUE_READY;
            struct pvr_compute_queue_client_view v;
            if (!pvr_compute_queue_client_view(q, q->active_client, &v)) return fault(q, GPU_QUEUE_SERVICE);
            atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
            os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_COMPLETE, 0);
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
        if (!pvr_cccb_init(&q->client, &ops, q, &q->service->queue, RING_BYTES,
                q->firmware_address[CONTEXT], q->deadline)) return fault(q, GPU_QUEUE_SERVICE);
        q->phase = PVR_COMPUTE_QUEUE_FORMAT;
    }
    if (q->phase == PVR_COMPUTE_QUEUE_FORMAT) {
        enum pvr_cccb_result r = pvr_cccb_poll(&q->client);
        if (r == PVR_CCCB_FAULT || r == PVR_CCCB_INVALID) return fault(q, GPU_QUEUE_SERVICE);
        if (q->client.phase != PVR_CCCB_IDLE) return 0;
        q->phase = PVR_COMPUTE_QUEUE_READY;
        if (q->service->config.job_irq_ack) pvr_compute_fast_ready(q);
        unsigned closed = PVR_COMPUTE_QUEUE_CLOSED;
        (void)atomic_compare_exchange_strong(&q->slot_state, &closed, PVR_COMPUTE_QUEUE_IDLE);
        closed = PVR_COMPUTE_QUEUE_CLOSED;
        if (q->peer.completions)
            (void)atomic_compare_exchange_strong(&q->peer.slot_state, &closed, PVR_COMPUTE_QUEUE_IDLE);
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
int pvr_compute_queue_event(struct pvr_compute_queue *q, const unsigned char command[88])
{
    struct pvr_gpu_event event;
    if (!q || pvr_gpu_event_decode(command, 88, &event) != PVR_GPU_EVENT_DECODE_OK) {
        if (q) q->error = GPU_QUEUE_RESET;
        return 0;
    }
    if (event.kind == PVR_GPU_EVENT_RESET) { q->error = GPU_QUEUE_RESET; q->reset_pending = 1; return 2; }
    return 1;
}
void pvr_compute_queue_abort(struct pvr_compute_queue *q)
{
    if (!q || q->phase == PVR_COMPUTE_QUEUE_FAILED) return;
    if (q->service->config.job_irq_ack) pvr_compute_fast_seal(q);
    q->phase = PVR_COMPUTE_QUEUE_FAILED;
    os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_ABORT, 0);
    if (q->client.phase != PVR_CCCB_NEW) (void)pvr_cccb_abort(&q->client);
    atomic_store(&q->lost, 1); atomic_store(&q->recovering, 0);
    if (q->service->config.job_irq_ack) for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i)
        if (q->fast.task[i]) xTaskNotifyGiveIndexed(q->fast.task[i], PVR_COMPUTE_FAST_NOTIFY);
}
#define REC_FAIL(code, val) do { pvr_gpu_crumb_fail(PVR_GPU_CRUMB_RECOVERY, (code), __LINE__, (val), PVR_GPU_CRUMB_HERE()); return 0; } while (0)
int pvr_compute_queue_recovered(struct pvr_compute_queue *q)
{
    if (!q) return 0;
    if (!atomic_load(&q->recovering) || atomic_load(&q->lost) || q->service->phase != PVR_GPU_SERVICE_RECOVERING)
        REC_FAIL(1, (uint32_t)q->service->phase << 16 | !!atomic_load(&q->lost) << 1 | !!atomic_load(&q->recovering));
    if (!a733_gpu_backend_stopped(q->service->config.context, q->service))
        REC_FAIL(2, (uint32_t)q->service->stop.phase << 16 | q->service->stop.isolation_observed);
    os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_ABORT, 0);
    if (q->service->config.job_irq_ack) {
        pvr_compute_fast_seal(q);
        /* The guilty job fails with the latched error. Every other job in flight
         * lost its execution to the reset and fails with GPU_QUEUE_RESET; its
         * submitter decides whether to resubmit, and the driver never replays it.
         * Linux marks the context with unfinished jobs faulty after a reset
         * (bsp/drivers/gpu/imagination/pvr_queue.c:790-815), and drm_sched
         * deprecates resubmission (drivers/gpu/drm/scheduler/sched_main.c:559-575).
         * Without a guilty job (a device error) every job carries that error. */
        const uint32_t guilty = q->fast.guilty;
        for (unsigned i = 0; i < PVR_COMPUTE_FAST_DEPTH; ++i) {
            struct pvr_compute_fast_entry *e = &q->fast.entry[i];
            if (!e->serial) continue;
            e->fault = guilty && e->serial != guilty ? GPU_QUEUE_RESET : q->error ? q->error : GPU_QUEUE_RESET;
        }
        q->fast.guilty = 0;
        for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i) {
            atomic_store_explicit(&q->fast.fault_through[i], q->timeline_serial, memory_order_seq_cst);
            if (atomic_exchange_explicit(&q->fast.waiter[i], 0, memory_order_seq_cst) && q->fast.task[i])
                xTaskNotifyGiveIndexed(q->fast.task[i], PVR_COMPUTE_FAST_NOTIFY);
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
    unsigned idle = PVR_COMPUTE_QUEUE_IDLE;
    if (!atomic_compare_exchange_strong(&q->slot_state, &idle, PVR_COMPUTE_QUEUE_CLOSED)) return 0;
    if (q->peer.completions) {
        idle = PVR_COMPUTE_QUEUE_IDLE;
        if (!atomic_compare_exchange_strong(&q->peer.slot_state, &idle, PVR_COMPUTE_QUEUE_CLOSED)) {
            atomic_store(&q->slot_state, PVR_COMPUTE_QUEUE_IDLE); return 0;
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
    for (unsigned i = 0; i < GPU_QUEUE_CLIENTS; ++i) {
        struct pvr_compute_queue_client_view v;
        if (!pvr_compute_queue_client_view(q, i, &v)) continue;
        if (direct) {
            if (atomic_load(v.client_owed)) {
                struct gpu_queue_record record;
                int r = pvr_compute_fast_collect(q, i, 0, 0, &record);
                if (r == GPU_QUEUE_OK) ++*abandoned;
                else if (r == GPU_QUEUE_FAULT) return -1;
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
    for (unsigned i = 0; i < 2; ++i) {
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
         (atomic_load(&q->slot_state) == PVR_COMPUTE_QUEUE_SUBMITTED ||
          (q->peer.completions && atomic_load(&q->peer.slot_state) == PVR_COMPUTE_QUEUE_SUBMITTED))));
}
uint64_t pvr_compute_queue_progress(const struct pvr_compute_queue *q)
{
    return q ? (uint64_t)q->phase | (uint64_t)q->client.phase << 8 |
        (uint64_t)q->client.cursor << 16 | (uint64_t)q->sequence << 32 : 0;
}
int pvr_compute_queue_hold(struct pvr_compute_queue *q)
{
    if (!q || atomic_load(&q->lost)) return 0;
    q->held = 1;
    return q->phase == PVR_COMPUTE_QUEUE_READY &&
        atomic_load(&q->slot_state) != PVR_COMPUTE_QUEUE_RESERVED &&
        (!q->peer.completions || atomic_load(&q->peer.slot_state) != PVR_COMPUTE_QUEUE_RESERVED);
}
int pvr_compute_queue_release(struct pvr_compute_queue *q)
{ if (!q || !q->held || atomic_load(&q->lost)) return 0; q->held = 0; return 1; }
int pvr_compute_queue_reopen(struct pvr_compute_queue *q)
{ return q ? a733_gpu_queue_reopen(q->owner) : 0; }
int pvr_compute_queue_wake(struct pvr_compute_queue *q)
{ if (!q) return 0; atomic_store(&q->wake, 0); return 1; }
