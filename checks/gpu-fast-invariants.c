/* Host ASan/UBSan invariant tests for the PowerVR compute fast path,
 * CCCB cursor caching, worker wake coalescing, and Mesa winsys header. */
#include "pvr_compute_queue.h"
#include "pvr_gpu_call.h"
#include "pvr_compute_fast.h"
#include "pvr_compute_job.h"
#include "pvr_fw_state.h"
#include "pvr_gpu_service.h"
#include "pvr_internal.h"
#include "pvr_winsys.h"
#include "a733_gpu_queue.h"
#include "aarch64_device_memory.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Minimal host RTOS & platform stubs for real pvr_compute_fast.c + pvr_compute_queue.c. */
static unsigned worker_wakes;
static unsigned client_wakes;
static unsigned cccb_control_reads;
static unsigned cache_cleans;
static uintptr_t last_clean;
static size_t last_clean_bytes;
static unsigned doorbells;
static int fail_doorbell, fail_output;
static uint64_t mock_now = 1000, advance_on_write;
/* The calling task's count of OS locks (include/os_space.h): a stop leaves a task with a count to run. */
static int locks_held;
void os_space_lock_count(int change) { locks_held += change; assert(locks_held >= 0); }

static BaseType_t scheduler = taskSCHEDULER_RUNNING;
BaseType_t xTaskGetSchedulerState(void) { return scheduler; }
void vTaskEnterCritical(void) {}
void vTaskExitCritical(void) {}
UBaseType_t xPortSetInterruptMask(void) { return 0; }
void vPortClearInterruptMask(UBaseType_t m) { (void)m; }
static unsigned critical_entries;
void vPortEnterCritical(void) { ++critical_entries; }
void vPortExitCritical(void) {}
void vPortDisableInterrupts(void) {}
void vPortEnableInterrupts(void) {}
void vPortYield(void) {}
void host_isr_request_switch(void) {}
void host_task_dying(void *t) { (void)t; }
unsigned host_core_id;

BaseType_t xTaskGenericNotify(TaskHandle_t task, UBaseType_t index, uint32_t value,
    eNotifyAction action, uint32_t *prev)
{
    (void)value; (void)action; (void)prev;
    if (task == (TaskHandle_t)(uintptr_t)0x1000 && index == 0) ++worker_wakes;
    else ++client_wakes;
    return pdTRUE;
}
void vTaskGenericNotifyGiveFromISR(TaskHandle_t task, UBaseType_t index,
    BaseType_t *woken)
{
    (void)task; (void)index;
    ++client_wakes;
    if (woken) *woken = pdTRUE;
}
QueueHandle_t xQueueGenericCreateStatic(const UBaseType_t len, const UBaseType_t sz,
    uint8_t *buf, StaticQueue_t *state, const uint8_t type)
{ (void)len; (void)sz; (void)buf; (void)type; return (QueueHandle_t)state; }
BaseType_t xQueueGenericSend(QueueHandle_t q, const void *item, TickType_t wait, const BaseType_t pos)
{ (void)q; (void)item; (void)wait; (void)pos; return pdTRUE; }
BaseType_t xQueueReceive(QueueHandle_t q, void *const buf, TickType_t wait)
{ (void)q; (void)buf; (void)wait; return pdFALSE; }
UBaseType_t uxQueueMessagesWaiting(const QueueHandle_t q) { (void)q; return 0; }
static TaskHandle_t current_task;
static unsigned task_reads;
void ss_kernel_lend(TaskHandle_t server) { assert(server && server != current_task); }
void ss_kernel_lend_end(void) {}
TaskHandle_t xTaskGetCurrentTaskHandle(void) { ++task_reads; return current_task; }
static int mock_irq_ack(void *ctx) { (void)ctx; return 1; }

void pvr_gpu_service_irq_lock(struct pvr_gpu_service *s) { (void)s; }
void pvr_gpu_service_irq_unlock(struct pvr_gpu_service *s) { (void)s; }
void pvr_gpu_service_notify_clients(struct pvr_gpu_service *s)
{ atomic_fetch_add(&s->event_sequence, 1); }
int pvr_gpu_service_now(struct pvr_gpu_service *s, uint64_t *now)
{ (void)s; *now = mock_now; return 1; }
void pvr_gpu_crumb_fail(unsigned unit, unsigned detail, unsigned line, uint64_t input, const void *here)
{ (void)unit; (void)detail; (void)line; (void)input; (void)here; }
void sunstone_crumb(uint32_t step, uint32_t detail) { (void)step; (void)detail; }
int aarch64_device_cache(enum aarch64_cache_op op, uintptr_t addr, size_t bytes)
{
    last_clean = addr;
    last_clean_bytes = bytes;
    ++cache_cleans;
    return !(fail_output && op == AARCH64_CACHE_CLEAN_INVALIDATE);
}
int aarch64_device_translate_el0(uintptr_t address, int write, struct aarch64_translation *out)
{
    (void)write;
    (void)out;
    return address >= 4096;
}
int pvr_compute_queue_runtime_program(const struct gpu_queue_program *p) { (void)p; return 1; }
int a733_gpu_queue_create(struct a733_gpu_queue *o, const struct gpu_queue_context_config *c, uint32_t bytes)
{ (void)o; (void)c; (void)bytes; return 0; }
int a733_gpu_backend_stopped(const void *ctx, const struct pvr_gpu_service *s)
{ (void)ctx; return s->stop.isolation_observed; }
int a733_gpu_queue_reopen(struct a733_gpu_queue *o) { (void)o; return 0; }

/* Ring and KCCB backing buffers. */
static _Alignas(64) unsigned char kccb_ctrl[PVR_CCB_CONTROL_BYTES];
static _Alignas(64) unsigned char kccb_cmds[PVR_CCB_HOST_SLOTS * PVR_CCB_COMMAND_BYTES];
static _Alignas(64) unsigned char kccb_rets[PVR_CCB_HOST_SLOTS * 4];
static _Alignas(64) unsigned char cccb_ctrl[PVR_CCCB_CONTROL_BYTES];
static _Alignas(64) unsigned char cccb_ring[4096];
static _Alignas(64) uint32_t timeline_word;
enum { JOBS = 64, BINDINGS = 5, ARGUMENTS = 96, STRIDE = 448 };
static struct pvr_compute_fast_entry entries[JOBS];
static struct gpu_queue_binding retained_bindings[JOBS][BINDINGS];
static _Alignas(64) unsigned char job_slots[JOBS * STRIDE];
static _Alignas(64) unsigned char lease_buf[4096];

static int mock_now_cb(void *ctx, uint64_t *out) { (void)ctx; *out = mock_now; return 1; }
uint64_t ss_counter_ticks(void) { return mock_now; }
static int mock_doorbell(void *ctx) { (void)ctx; ++doorbells; return !fail_doorbell; }
static int mock_cccb_read(void *ctx, enum pvr_cccb_region r, uint32_t off, void *out, size_t n)
{
    (void)ctx;
    if (r != PVR_CCCB_CONTROL || off + n > sizeof(cccb_ctrl)) return 0;
    ++cccb_control_reads;
    memcpy(out, cccb_ctrl + off, n);
    return 1;
}
static int mock_cccb_write(void *ctx, enum pvr_cccb_region r, uint32_t off, const void *in, size_t n)
{
    unsigned char *dst = r == PVR_CCCB_CONTROL ? cccb_ctrl : ctx;
    size_t lim = r == PVR_CCCB_CONTROL ? sizeof(cccb_ctrl) : sizeof(cccb_ring);
    if (off + n > lim) return 0;
    memcpy(dst + off, in, n);
    mock_now += advance_on_write;
    advance_on_write = 0;
    return 1;
}
static int mock_cccb_barrier(void *ctx, enum pvr_ccb_barrier k) { (void)ctx; (void)k; return 1; }

static struct pvr_gpu_service svc;
static struct pvr_compute_queue q;

static void setup_queue(uint32_t abi, uint32_t common_words)
{
    memset(&svc, 0, sizeof(svc));
    memset(&q, 0, sizeof(q));
    memset(kccb_ctrl, 0, sizeof(kccb_ctrl));
    memset(kccb_cmds, 0, sizeof(kccb_cmds));
    memset(kccb_rets, 0, sizeof(kccb_rets));
    memset(cccb_ctrl, 0, sizeof(cccb_ctrl));
    memset(cccb_ring, 0, sizeof(cccb_ring));
    memset(job_slots, 0, sizeof(job_slots));
    memset(entries, 0, sizeof(entries));
    timeline_word = 0;
    worker_wakes = client_wakes = cccb_control_reads = cache_cleans = doorbells = 0;
    mock_now = 1000;
    fail_doorbell = fail_output = 0;

    static struct pvr_gpu_service_client client;
    memset(&client, 0, sizeof(client));
    svc.clients = &client; svc.client_count = 1;
    svc.initialized = 1;
    svc.phase = PVR_GPU_SERVICE_READY;
    svc.worker = (TaskHandle_t)(uintptr_t)0x1000;
    svc.worker_priority = 4;
    svc.clients[0].task = (TaskHandle_t)(uintptr_t)0x2000;
    svc.config.job_now = mock_now_cb;
    svc.config.job_kick = mock_doorbell;
    svc.config.resources[PVR_FW_HOST_CONTROL].storage.cpu = kccb_ctrl;
    svc.config.resources[PVR_FW_HOST_COMMANDS].storage.cpu = kccb_cmds;
    svc.config.resources[PVR_FW_RETURNS].storage.cpu = kccb_rets;
    svc.queue.phase = PVR_CCB_ACTIVE;
    svc.queue.epoch = 1;
    svc.queue.last_now = 0;

    static struct pvr_compute_queue_client submitter;
    memset(&submitter, 0, sizeof(submitter));
    q.service = &svc;
    q.clients = &submitter;
    q.client_count = 1;
    submitter.completions = (QueueHandle_t)(uintptr_t)0x3000;
    current_task = submitter.task = client.task;
    q.phase = PVR_COMPUTE_QUEUE_READY;
    q.abi = abi;
    q.coefficients = 7;
    q.common_words = common_words;
    q.job_us = 100000;
    q.lease_count = 1;
    static struct gpu_queue_lease_info lease;
    q.lease = &lease;
    q.max_bindings = BINDINGS;
    q.max_argument_bytes = ARGUMENTS;
    q.job_stride = STRIDE;
    for (unsigned i = 0; i < JOBS; ++i) entries[i].binding = retained_bindings[i];
    lease = (struct gpu_queue_lease_info){(uintptr_t)lease_buf, sizeof(lease_buf),
        SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_WRITE, 0};
    q.fast.entry = entries;
    q.fast.capacity = JOBS;
    q.job_cpu = job_slots;
    q.job_gpu = UINT64_C(0xda00010000);
    q.firmware[5].storage.cpu = &timeline_word;
    q.firmware_address[5] = 0xc0109000u;

    pvr_put32(cccb_ctrl + 12, sizeof(cccb_ring) - 1);
    const struct pvr_cccb_ops ops = {mock_now_cb, mock_cccb_read, mock_cccb_write, mock_cccb_barrier};
    assert(pvr_cccb_init(&q.client, &ops, cccb_ring, &svc.queue, sizeof(cccb_ring), 0xc0108000u, 1000000) == 1);
    q.client.phase = PVR_CCCB_IDLE;

    pvr_compute_fast_ready(&q);
}

static struct gpu_queue_job make_job(uint32_t seq, uint32_t off)
{
    struct gpu_queue_job j = {0};
    j.sequence = seq;
    j.groups[0] = 1; j.groups[1] = 1; j.groups[2] = 1;
    j.bindings = 1;
    j.binding[0] = (struct gpu_queue_binding){0, 0, off, off, 64};
    return j;
}

/* The caller crosses the real dispatch and wait paths. Only the scheduler
 * and the worker's stop proof are modeled here. */
static unsigned dispatches, sleeps;
static int parked;
int pvr_compute_queue_runtime_admit(void) { return !parked; }
int pvr_gpu_call(unsigned op, void *arg)
{
    assert(++dispatches <= 2);
    return pvr_gpu_call_dispatch(op, arg);
}
uint64_t sunstone_deadline_now_us(void) { return mock_now; }
uint32_t ulTaskGenericNotifyTake(UBaseType_t index, BaseType_t clear, TickType_t wait)
{ (void)index; (void)clear; assert(!wait); return 0; }
uint64_t pvr_gpu_service_event_sequence(struct pvr_gpu_service *s) { return s->event_sequence; }
int pvr_gpu_service_wait_event(struct pvr_gpu_service *s, uint64_t seq, uint64_t until)
{ (void)s; (void)seq; (void)until; assert(0); return 0; }
int pvr_gpu_service_collect(struct pvr_gpu_service *s, uint64_t ticket, struct pvr_gpu_service_reply *reply, TickType_t wait)
{ (void)s; (void)ticket; (void)reply; (void)wait; assert(0); return 0; }
int sunstone_deadline_task_wait_until(uint64_t until, unsigned index)
{
    assert(index == PVR_COMPUTE_FAST_NOTIFY);
    if (until != OS_NO_DEADLINE_US) {
        assert(q.clients[0].lock_waiter && q.fast.locked == (uintptr_t)svc.worker);
        assert(until > mock_now);
        mock_now = until;
        return SUNSTONE_DEADLINE_EXPIRED;
    }
    if (fail_output) {
        assert(q.fast.irq_error == GPU_QUEUE_MAINTENANCE && q.clients[0].waiter == 2);
        pvr_compute_queue_abort(&q);
        return SUNSTONE_DEADLINE_NOTIFIED;
    }
    assert(++sleeps == 1 && q.clients[0].waiter == 1 && !q.clients[0].fault_through);
    unsigned wakes = client_wakes;
    assert(pvr_compute_fast_lock(&q));
    pvr_compute_fast_unlock(&q);
    assert(client_wakes == wakes && q.clients[0].waiter == 1);
    svc.stop.isolation_observed = 1;
    assert(pvr_compute_queue_recovered(&q));
    assert(client_wakes == wakes + 1 && !q.clients[0].waiter);
    return SUNSTONE_DEADLINE_NOTIFIED;
}

static void wait_during_restart(void)
{
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    svc.config.job_irq_ack = mock_irq_ack;
    scheduler = taskSCHEDULER_NOT_STARTED;
    assert(pvr_compute_queue_client_bind(&q, q.clients, 1));
    scheduler = taskSCHEDULER_RUNNING;
    current_task = q.clients[0].task;
    q.create_done = 1;
    q.generation = 7;
    struct gpu_queue_context ctx = {q.generation, 0};
    struct gpu_queue_record rec = {0};
    struct gpu_queue_job jobs[JOBS + 1] = {0};
    struct gpu_queue_fence fences[JOBS + 1];
    uint32_t accepted;
    parked = 1;
    assert(gpu_queue_submit_batch(ctx, jobs, JOBS + 1, fences, &accepted) == GPU_QUEUE_REFUSED && !accepted);
    parked = 0;
    for (unsigned i = 1; i <= 2; ++i) {
        struct gpu_queue_job job = make_job(i, 0);
        struct gpu_queue_fence fence;
        current_task = svc.worker;
        dispatches = 0;
        assert(gpu_queue_submit_fence(ctx, &job, &fence) == GPU_QUEUE_REFUSED && !fence.serial);
        current_task = q.clients[0].task;
        dispatches = task_reads = 0;
        assert(gpu_queue_submit_fence(ctx, &job, &fence) == GPU_QUEUE_OK);
        assert(fence.serial == i && fence.sequence == job.sequence);
        assert(task_reads >= 1 && task_reads <= 2 && dispatches == 1);
        timeline_word = fence.serial;
        ++mock_now;
        pvr_compute_fast_snapshot(&q, NULL);
        svc.phase = PVR_GPU_SERVICE_RECOVERING;
        svc.stop.isolation_observed = 0;
        q.recovering = 1;
        pvr_compute_fast_seal(&q);
        dispatches = 0;
        assert(gpu_queue_wait(ctx, &rec, 0) == GPU_QUEUE_TIMEOUT && rec.sequence == i - 1);
        assert(q.clients[0].fault_through == i - 1 && q.fast.used == 1);
        if (i == 2) break;
        dispatches = 0;
        assert(gpu_queue_wait(ctx, &rec, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_OK && rec.sequence == i);
        assert(sleeps == 1 && dispatches == 2 && q.recovering && !q.fast.used);
        pvr_compute_fast_ready(&q);
        q.recovering = 0;
        svc.phase = PVR_GPU_SERVICE_READY;
    }
    /* A new cache failure still blocks the old fence after isolation. */
    svc.stop.isolation_observed = 1;
    assert(pvr_compute_queue_recovered(&q));
    fail_output = 1;
    dispatches = 0;
    unsigned wakes = worker_wakes;
    assert(gpu_queue_wait(ctx, &rec, GPU_QUEUE_WAIT_FOREVER) == GPU_QUEUE_FAULT);
    assert(dispatches == 1 && worker_wakes == wakes + 1 && rec.sequence == 1 && q.fast.used == 1);
}

/* One timely result, a late batch and one job still executing at reset. */
static void late_batch(int isolated, int shutdown)
{
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    svc.config.job_irq_ack = mock_irq_ack;
    struct gpu_queue_job first = make_job(10, 0), last = make_job(40, 192);
    struct gpu_queue_job batch[] = {make_job(20, 64), make_job(30, 128)};
    struct gpu_queue_fence fences[2];
    uint32_t serial, accepted;
    assert(pvr_compute_fast_submit(&q, 0, &first, &serial) == GPU_QUEUE_OK);
    assert(pvr_compute_fast_submit_batch(&q, 0, batch, 2, fences, &accepted) == GPU_QUEUE_OK && accepted == 2);
    ++mock_now; /* The last job's deadline is later than the batch's. */
    assert(pvr_compute_fast_submit(&q, 0, &last, &serial) == GPU_QUEUE_OK && serial == 4);
    mock_now = entries[0].deadline - 1;
    timeline_word = 1;
    pvr_compute_fast_snapshot(&q, NULL);
    ++mock_now;
    timeline_word = 3;
    pvr_compute_fast_snapshot(&q, NULL);

    /* No caller has collected a result. The worker must still see the
     * missed batch deadline before it waits for the last job. */
    assert(mock_now < entries[3].deadline && pvr_compute_fast_poll(&q) < 0);
    assert(q.error == GPU_QUEUE_HANG && q.fast.guilty == fences[0].serial);
    struct gpu_queue_record rec = {.sequence = 99};
    assert(pvr_compute_fast_collect(&q, 0, fences[1].serial, 30, &rec) == PVR_COMPUTE_FAST_PENDING);
    assert(q.fast.irq_error == GPU_QUEUE_HANG && rec.sequence == 99 && q.fast.used == 4);
    svc.phase = PVR_GPU_SERVICE_RECOVERING;
    q.recovering = 1;
    pvr_compute_fast_seal(&q);
    /* The final timeline write and interrupt arrive after admission closes.
     * They cannot release output or turn a reset into a successful result. */
    timeline_word = serial;
    pvr_compute_fast_snapshot(&q, NULL);
    assert(q.fast.completed == 3 && q.fast.used == 4 && !entries[3].done_us);
    svc.stop.isolation_observed = isolated;
    assert(pvr_compute_queue_recovered(&q) == isolated);
    uint32_t abandoned = 0;
    if (!isolated) {
        pvr_compute_queue_abort(&q);
        current_task = svc.worker;
        q.final_close = 1;
        assert(pvr_compute_queue_quiesce(&q, &abandoned) < 0 && !abandoned);
        assert(pvr_compute_fast_collect(&q, 0, 3, 30, &rec) == GPU_QUEUE_FAULT);
        assert(rec.sequence == 99 && q.fast.used == 4 && q.clients[0].client_owed == 4);
        assert(!q.clients[0].fault_through && !entries[2].fault);
        return;
    }

    /* The worker can publish fault records as soon as isolation succeeds. */
    assert(pvr_compute_fast_collect(&q, 0, 3, 30, &rec) == GPU_QUEUE_FAULT);
    assert(rec.sequence == 30 && rec.detail == GPU_QUEUE_HANG);
    assert(pvr_compute_fast_collect(&q, 0, 3, 30, &rec) == GPU_QUEUE_REFUSED);
    assert(pvr_compute_fast_collect(&q, 0, 2, 30, &rec) == GPU_QUEUE_REFUSED);
    timeline_word = q.timeline_serial;
    pvr_compute_fast_ready(&q);
    q.error = 0;
    q.recovering = 0;
    svc.phase = PVR_GPU_SERVICE_READY;
    struct gpu_queue_job next = make_job(50, 64);
    assert(pvr_compute_fast_submit(&q, 0, &next, &serial) == GPU_QUEUE_BUSY);
    const unsigned before = cache_cleans;
    if (shutdown) {
        current_task = svc.worker;
        q.final_close = 1;
        assert(pvr_compute_queue_quiesce(&q, &abandoned) == 1);
        /* Only the timely job produced output. The other records are HANG and RESET. */
        assert(abandoned == 1 && cache_cleans == before + 1 && !q.fast.used && !q.clients[0].client_owed);
        return;
    }
    assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);
    assert(rec.sequence == 10 && rec.kick_to_done_us == q.job_us - 1 && cache_cleans == before + 1);
    assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_FAULT);
    assert(rec.sequence == 20 && rec.detail == GPU_QUEUE_HANG);
    assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_FAULT);
    assert(rec.sequence == 40 && rec.detail == GPU_QUEUE_RESET && cache_cleans == before + 1);
    assert(!q.fast.irq_error && !q.fast.used && !q.clients[0].client_owed);
    assert(pvr_compute_fast_submit(&q, 0, &next, &serial) == GPU_QUEUE_OK && serial == 5);
    pvr_compute_fast_snapshot(&q, NULL); /* stale interrupt, timeline still at 4 */
    assert(pvr_compute_fast_collect(&q, 0, serial, 50, &rec) == PVR_COMPUTE_FAST_PENDING);
    timeline_word = serial;
    ++mock_now;
    pvr_compute_fast_snapshot(&q, NULL);
    assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK && rec.sequence == 50);
}

/* The IRQ samples the timeline one microsecond before the poll reads the deadline. */
static int interrupt_during_poll(void *ctx, uint64_t *out)
{
    svc.config.job_now = mock_now_cb;
    pvr_compute_fast_snapshot(&q, NULL);
    ++mock_now;
    return mock_now_cb(ctx, out);
}

static void deadline_interrupt(int invalid)
{
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    struct gpu_queue_job job = make_job(1, 0);
    uint32_t serial;
    assert(pvr_compute_fast_submit(&q, 0, &job, &serial) == GPU_QUEUE_OK);
    timeline_word = serial + invalid;
    mock_now = entries[0].deadline - 1;
    svc.config.job_now = interrupt_during_poll;
    if (invalid) {
        /* A timeline fault must not turn into a recoverable timeout. */
        assert(pvr_compute_fast_poll(&q) < 0 && q.fast.irq_error == GPU_QUEUE_TIMELINE);
        assert(q.error == GPU_QUEUE_TIMELINE && !q.fast.guilty && q.fast.used == 1);
        return;
    }
    assert(pvr_compute_fast_poll(&q) == 0 && !q.owed && !q.fast.irq_error);
    struct gpu_queue_record rec;
    assert(pvr_compute_fast_collect(&q, 0, serial, 1, &rec) == GPU_QUEUE_OK);
    assert(rec.kick_to_done_us == q.job_us - 1);
}

static void last_fence(void)
{
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    q.fast.capacity = 1;
    q.timeline_serial = timeline_word = UINT32_MAX - 1;
    pvr_compute_fast_ready(&q);
    struct gpu_queue_job job = make_job(1, 0);
    uint32_t serial;
    assert(pvr_compute_fast_submit(&q, 0, &job, &serial) == GPU_QUEUE_OK && serial == UINT32_MAX);
    assert(pvr_compute_fast_poll(&q) == 0 && q.owed && q.deadline == mock_now + q.job_us);
    timeline_word = serial;
    ++mock_now;
    pvr_compute_fast_snapshot(&q, NULL);
    struct gpu_queue_record rec;
    assert(pvr_compute_fast_collect(&q, 0, serial, 1, &rec) == GPU_QUEUE_OK);
    job.sequence++;
    assert(pvr_compute_fast_submit(&q, 0, &job, &serial) == GPU_QUEUE_REFUSED);
    /* The empty slot still contains the last job's deadline. */
    mock_now += q.job_us;
    assert(pvr_compute_fast_poll(&q) == 0 && q.phase == PVR_COMPUTE_QUEUE_READY && !q.owed);
}

static void expire_during_append(void)
{
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    struct gpu_queue_job first = make_job(1, 0);
    struct gpu_queue_job jobs[] = {make_job(2, 64), make_job(3, 128)};
    struct gpu_queue_fence fences[2] = {0};
    uint32_t serial, accepted;
    assert(pvr_compute_fast_submit(&q, 0, &first, &serial) == GPU_QUEUE_OK);
    const uint64_t deadline = entries[0].deadline;
    const uint32_t tail = q.client.write;
    jobs[1].not_after_us = mock_now;
    assert(pvr_compute_fast_submit_batch(&q, 0, jobs, 2, fences, &accepted) == GPU_QUEUE_EXPIRED);
    assert(!accepted && doorbells == 1 && !entries[1].serial && q.fast.used == 1);
    jobs[1].not_after_us = mock_now + 1;
    advance_on_write = 1;
    assert(pvr_compute_fast_submit_batch(&q, 0, jobs, 2, fences, &accepted) == GPU_QUEUE_EXPIRED);
    assert(mock_now == jobs[1].not_after_us && !accepted && !fences[0].serial && !fences[1].serial);
    assert(q.client.write == tail && q.client.cursor == tail && doorbells == 1);
    assert(q.fast.used == 1 && q.fast.submitted == 1 && entries[0].deadline == deadline);
    jobs[1].not_after_us = mock_now + 1;
    assert(pvr_compute_fast_submit_batch(&q, 0, jobs, 2, fences, &accepted) == GPU_QUEUE_OK);
    assert(accepted == 2 && fences[0].serial == 2 && fences[1].serial == 3 && doorbells == 2);
    assert(pvr_compute_fast_poll(&q) == 0 && q.deadline == deadline);
    /* The second KICK can only publish serial 3. */
    timeline_word = 2;
    pvr_compute_fast_snapshot(&q, NULL);
    assert(q.fast.irq_error == GPU_QUEUE_TIMELINE && !q.fast.completed && q.fast.used == 3);
}

static void reuse_grid(void)
{
    setup_queue(GPU_QUEUE_ABI_GRID_INLINE, 3);
    q.coefficients = 3;
    q.fast.capacity = 1;
    struct gpu_queue_job job = make_job(1, 0);
    job.argument_bytes = 1;
    for (unsigned i = 1; i <= 3; ++i) {
        job.sequence = job.arguments[0] = i;
        job.groups[0] = i == 3 ? 4 : 3;
        uint32_t serial;
        const unsigned before = cache_cleans;
        assert(pvr_compute_fast_submit(&q, 0, &job, &serial) == GPU_QUEUE_OK && serial == i);
        /* Every submission publishes its input and inline argument. Only
         * the first grid and a change in group count need a CDM clean. */
        assert(cache_cleans - before == (i == 2 ? 2u : 3u));
        assert(last_clean == (uintptr_t)job_slots + (i == 2 ? 64 : PVR_COMPUTE_QUEUE_CDM) && last_clean_bytes == 64);
        assert(job_slots[80] == i && pvr_get32(job_slots + PVR_COMPUTE_QUEUE_CDM + 12) == job.groups[0] - 1);
        timeline_word = serial;
        pvr_compute_fast_snapshot(&q, NULL);
        struct gpu_queue_record rec;
        assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);
    }
}

int main(void)
{
    reuse_grid();
    expire_during_append();
    deadline_interrupt(0);
    deadline_interrupt(1);
    last_fence();
    wait_during_restart();
    late_batch(0, 1);
    late_batch(1, 0);
    late_batch(1, 1);
    /* Compile-time check that include/pvr_winsys.h defines its complete surface. */
    struct pvr_winsys_ops winsys = {0};
    struct pvr_winsys_device_info dev = {.bvnc = PVR_FW_A733_BVNC};
    assert(winsys.submit == NULL && dev.bvnc == PVR_FW_A733_BVNC);

    /* Once the queue returns a fence, a failed doorbell leaves the job owned
     * by this context until recovery or abort accounts its terminal state. */
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    struct gpu_queue_job fault_job = make_job(1, 0);
    struct gpu_queue_fence fault_fence = {0};
    uint32_t fault_accepted = 0;
    q.client.phase = PVR_CCCB_NEW;
    assert(pvr_compute_fast_submit_batch(&q, 0, &fault_job, 1, &fault_fence, &fault_accepted) == GPU_QUEUE_REFUSED);
    assert(!fault_accepted && !fault_fence.serial && !q.observations.pending && !q.observations.accepted_fence);
    q.client.phase = PVR_CCCB_IDLE;
    svc.queue.host_write = PVR_CCB_HOST_SLOTS - 1;
    assert(pvr_compute_fast_submit_batch(&q, 0, &fault_job, 1, &fault_fence, &fault_accepted) == GPU_QUEUE_BUSY);
    assert(!fault_accepted && !fault_fence.serial && !q.observations.pending && !q.observations.accepted_fence);
    assert(!doorbells);
    svc.queue.host_write = 0;
    fail_doorbell = 1;
    assert(pvr_compute_fast_submit_batch(&q, 0, &fault_job, 1, &fault_fence, &fault_accepted) == GPU_QUEUE_FAULT);
    assert(doorbells == 1 && fault_accepted == 1 && fault_fence.serial == 1);
    assert(q.observations.accepted_fence == fault_fence.serial && q.observations.pending == 1);
    pvr_compute_queue_abort(&q);
    assert(!q.observations.pending && !q.observations.accounted_fence);

    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    svc.config.job_irq_ack = mock_irq_ack;
    q.generation = 7;
    q.create_done = 1;
    /* Separate firmware queues and timelines share one transport and lease. */
    q.fast.capacity = 1;
    struct pvr_compute_queue attached = q;
    struct pvr_compute_queue_client attached_client = {.task=current_task, .completions=(QueueHandle_t)(uintptr_t)0x4000};
    _Alignas(64) unsigned char ring[sizeof(cccb_ring)];
    uint32_t timeline = 0;
    attached.generation++;
    attached.transport_owner = &q;
    attached.clients = &attached_client;
    attached.fast.entry = &entries[1];
    attached.job_cpu += STRIDE;
    attached.job_gpu += STRIDE;
    attached.client.context = ring;
    attached.client.firmware_context += 8192;
    attached.firmware[5].storage.cpu = &timeline;
    attached.firmware_address[5] += 8192;
    pvr_compute_fast_ready(&attached);
    atomic_store(&q.next, &attached);

    struct gpu_queue_binding binding[BINDINGS];
    unsigned char arguments[ARGUMENTS];
    memset(arguments, 0x5a, sizeof(arguments));
    for (unsigned i = 0; i < BINDINGS; ++i)
        binding[i] = (struct gpu_queue_binding){.address = i * 64, .sync_offset = i * 64, .sync_bytes = 64};
    struct gpu_queue_job wide = {.sequence=1, .bindings=BINDINGS, .argument_bytes=ARGUMENTS,
        .groups={1, 1, 1}, .binding_data=binding, .argument_data=arguments};
    uint32_t wide_serial = 0;
    wide.bindings = BINDINGS + 1;
    assert(pvr_compute_fast_submit(&q, 0, &wide, &wide_serial) == GPU_QUEUE_REFUSED && !doorbells);
    wide.bindings = BINDINGS;
    wide.argument_data = (void *)1;
    assert(pvr_compute_fast_submit(&q, 0, &wide, &wide_serial) == GPU_QUEUE_REFUSED && !doorbells);
    wide.argument_data = arguments;
    assert(pvr_compute_fast_submit(&q, 0, &wide, &wide_serial) == GPU_QUEUE_OK && wide_serial == 1);
    assert(entries[0].bindings == BINDINGS);
    assert(!memcmp(entries[0].binding, binding, sizeof(binding)));
    assert(!memcmp(job_slots + PVR_COMPUTE_QUEUE_ARGUMENTS + 8 * (BINDINGS - 1), arguments, sizeof(arguments)));

    assert(!locks_held && pvr_compute_fast_lock(&q) && locks_held == 1);
    assert(!pvr_compute_fast_lock(&attached) && locks_held == 1);
    pvr_compute_fast_unlock(&q);
    assert(!locks_held);
    assert(pvr_compute_fast_lock(&attached));
    assert(!pvr_compute_fast_lock(&q));
    pvr_compute_fast_unlock(&attached);
    struct gpu_queue_job conflict = make_job(1, 0);
    uint32_t attached_serial = 0;
    assert(pvr_compute_fast_submit(&attached, 0, &conflict, &attached_serial) == GPU_QUEUE_BUSY);
    assert(!attached_serial && doorbells == 1);
    /* While the primary is running, the worker holds the transport past
     * the attached job's cutoff. No command or sequence may be consumed. */
    struct gpu_queue_job queued = make_job(41, BINDINGS * 64);
    struct gpu_queue_context ctx = {attached.generation, 0};
    struct gpu_queue_fence fence;
    queued.not_after_us = mock_now + 1;
    current_task = svc.worker;
    assert(pvr_compute_fast_lock(&q));
    current_task = attached_client.task;
    dispatches = 0;
    assert(gpu_queue_submit_fence(ctx, &queued, &fence) == GPU_QUEUE_EXPIRED);
    assert(dispatches == 1 && mock_now == queued.not_after_us && !q.clients[0].lock_waiter && !fence.serial);
    assert(doorbells == 1 && !attached.client.write && !attached.fast.used && !q.attached_owed);
    current_task = svc.worker;
    pvr_compute_fast_unlock(&q);
    current_task = attached_client.task;
    queued.not_after_us = mock_now + 1;
    assert(gpu_queue_submit_fence(ctx, &queued, &fence) == GPU_QUEUE_OK && fence.serial == 1);
    assert(doorbells == 2 && q.attached_owed == 1);
    struct gpu_queue_record result;
    ++mock_now;
    timeline = fence.serial;
    pvr_compute_fast_snapshot(&attached, NULL);
    assert(pvr_compute_fast_collect(&attached, 0, fence.serial, 41, &result) == GPU_QUEUE_OK);
    assert(pvr_compute_fast_collect(&q, 0, wide_serial, 1, &result) == PVR_COMPUTE_FAST_PENDING);
    timeline_word = wide_serial;
    pvr_compute_fast_snapshot(&q, NULL);
    assert(pvr_compute_fast_collect(&q, 0, wide_serial, 1, &result) == GPU_QUEUE_OK);

    queued.sequence = 42;
    queued.not_after_us = 0;
    assert(pvr_compute_fast_submit(&attached, 0, &queued, &attached_serial) == GPU_QUEUE_OK);
    mock_now = entries[1].deadline;
    timeline = attached_serial;
    pvr_compute_fast_snapshot(&attached, NULL);
    pvr_compute_fast_seal(&attached);
    assert(atomic_load(&q.fast.enabled));
    assert(pvr_compute_fast_collect(&attached, 0, attached_serial, 42, &result) == PVR_COMPUTE_FAST_PENDING);
    svc.phase = PVR_GPU_SERVICE_RECOVERING;
    svc.stop.isolation_observed = 1;
    attached.recovering = 1;
    assert(pvr_compute_queue_recovered(&attached) == 1);
    atomic_store(&attached.retired, 1);
    attached.recovering = 0;
    assert(pvr_compute_fast_collect(&attached, 0, attached_serial, 42, &result) == GPU_QUEUE_FAULT);
    assert(result.sequence == 42 && result.detail == GPU_QUEUE_HANG && !attached.fast.used && !q.attached_owed);


    /* 1. Fast path preserves GPU_QUEUE_ABI_LOCAL common_words in CDM word 0. */
    setup_queue(GPU_QUEUE_ABI_LOCAL, 7 + 64); /* 71 words -> ceil(71/16) = 5 blocks */
    struct gpu_queue_job j1 = make_job(1, 0);
    uint32_t f1 = 0;
    assert(pvr_compute_fast_submit(&q, 0, &j1, &f1) == GPU_QUEUE_OK && f1 == 1);
    uint32_t cdm0 = pvr_get32(job_slots + PVR_COMPUTE_QUEUE_CDM);
    unsigned blocks = (cdm0 >> 18) & 0x3ffu;
    assert(blocks == 5 && "fast path must use q->common_words, not hardcoded 7");
    assert(worker_wakes == 1 && "first submit with armed_deadline==0 must wake worker");
    assert(cccb_control_reads == 0 && "cached CCCB read avoids uncached control reads");

    /* Default 7 common words -> 1 block. */
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    assert(pvr_compute_fast_submit(&q, 0, &j1, &f1) == GPU_QUEUE_OK && f1 == 1);
    cdm0 = pvr_get32(job_slots + PVR_COMPUTE_QUEUE_CDM);
    assert(((cdm0 >> 18) & 0x3ffu) == 1);
    assert(worker_wakes == 1);

    /* 2. Worker wake coalescing + CDM-chained batching (1 KICK, 184B CCCB, STREAM_LINK). */
    atomic_store(&q.fast.armed_deadline, 101000); /* worker armed for job 1's deadline */
    mock_now = 1050;
    unsigned cleans_before_batch = cache_cleans;
    struct gpu_queue_job batch[3] = {make_job(2, 64), make_job(3, 128), make_job(4, 192)};
    struct gpu_queue_fence fences[3] = {0};
    uint32_t accepted = 0;
    assert(pvr_compute_fast_submit_batch(&q, 0, batch, 3, fences, &accepted) == GPU_QUEUE_OK);
    assert(accepted == 3 && fences[0].serial == 2 && fences[1].serial == 3 && fences[2].serial == 4);
    assert(q.observations.pending == 4 && q.observations.accepted_fence == fences[2].serial);
    assert(worker_wakes == 1 && "later deadlines must not wake already-armed worker");
    assert(doorbells == 2);
    /* 3 chained dispatches occupy ONE 184-byte CCCB (CDM+UPDATE) pair, not 3,
     * with STREAM_LINK from slot 1->2->3 and STREAM_TERMINATE in slot 3. */
    const unsigned char *batch_kick = kccb_cmds + PVR_CCB_COMMAND_BYTES;
    assert(pvr_get32(batch_kick + 12) == 2 * 184);
    assert(pvr_get32(cccb_ring + 184 + 180) == 4);
    assert(pvr_get64(cccb_ring + 184 + 40 + 40) == q.job_gpu + 1 * STRIDE + PVR_COMPUTE_QUEUE_CDM);
    assert(pvr_get32(cccb_ring + 184 + 40 + 80) == 0 && "no PREVENT_ALL_OVERLAP without barriers");
    for (unsigned s = 1; s <= 2; ++s) {
        const unsigned char *cdm = job_slots + s * STRIDE + PVR_COMPUTE_QUEUE_CDM;
        const uint64_t next_cdm = q.job_gpu + (s + 1) * STRIDE + PVR_COMPUTE_QUEUE_CDM;
        assert(pvr_get32(cdm + 28) == ((1u << 30) | (uint32_t)((next_cdm >> 32) & 0xffu)));
        assert(pvr_get32(cdm + 32) == (uint32_t)(next_cdm & ~UINT64_C(3)));
    }
    assert((pvr_get32(job_slots + 3 * STRIDE + PVR_COMPUTE_QUEUE_CDM + 56) >> 30) == 2u);
    /* Coalesced WB payload clean: 1 call for contiguous 3-slot span (+ 3 input cleans). */
    assert(cache_cleans - cleans_before_batch == 4);

    /* Complete and collect all 4 jobs, then verify earlier deadline DOES wake worker. */
    timeline_word = 4;
    mock_now = 1200;
    pvr_compute_fast_snapshot(&q, NULL);
    assert(!q.observations.pending && q.observations.accounted_fence == fences[2].serial);
    for (unsigned i = 0; i < 4; ++i) {
        struct gpu_queue_record rec = {0};
        assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);
    }

    /* 2b. Full 64-dispatch CDM-chained batch behind ONE KICK and ONE 184B CCCB pair,
     * plus zero per-job buffer cache maintenance on an SS_ACCESS_UNCACHED lease. */
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    q.lease[0].access |= SS_ACCESS_UNCACHED;
    static struct gpu_queue_job batch64[64];
    static struct gpu_queue_fence fences64[64];
    for (unsigned i = 0; i < 64; ++i) batch64[i] = make_job(i + 1, i * 64);
    uint32_t accepted64 = 0;
    unsigned cleans64 = cache_cleans;
    assert(pvr_compute_fast_submit_batch(&q, 0, batch64, 64, fences64, &accepted64) == GPU_QUEUE_OK);
    assert(accepted64 == 64 && doorbells == 1);
    assert(pvr_get32(kccb_cmds + 12) == 184 && pvr_get32(cccb_ring + 180) == 64);
    /* Only 1 coalesced WB payload clean call; 0 input buffer cleans on uncached lease! */
    assert(cache_cleans - cleans64 == 1);
    for (unsigned s = 0; s < 63; ++s) {
        const unsigned char *cdm = job_slots + s * STRIDE + PVR_COMPUTE_QUEUE_CDM;
        const uint64_t next_cdm = q.job_gpu + (s + 1) * STRIDE + PVR_COMPUTE_QUEUE_CDM;
        assert(pvr_get32(cdm + 28) == ((1u << 30) | (uint32_t)((next_cdm >> 32) & 0xffu)));
        assert(pvr_get32(cdm + 32) == (uint32_t)(next_cdm & ~UINT64_C(3)));
    }
    assert((pvr_get32(job_slots + 63 * STRIDE + PVR_COMPUTE_QUEUE_CDM + 56) >> 30) == 2u);
    timeline_word = 64;
    mock_now = 1200;
    pvr_compute_fast_snapshot(&q, NULL);
    cleans64 = cache_cleans;
    const uint64_t before_drain = svc.event_sequence;
    for (unsigned i = 64; i-- > 0;) {
        struct gpu_queue_record rec = {0};
        assert(pvr_compute_fast_collect(&q, 0, fences64[i].serial, fences64[i].sequence, &rec) == GPU_QUEUE_OK &&
               rec.sequence == i + 1);
        assert(svc.event_sequence == before_drain + (i == 0));
    }
    assert(pvr_compute_queue_clients_idle(&q));
    assert(cache_cleans == cleans64 && "uncached lease must do zero output invalidates");
    assert(!q.fast.used);

    /* Re-establish baseline queue state for worker-wake and CCCB-wrap tests. */
    setup_queue(GPU_QUEUE_ABI_GRID, 7);
    assert(pvr_compute_fast_submit(&q, 0, &j1, &f1) == GPU_QUEUE_OK && f1 == 1);
    timeline_word = 1;
    mock_now = 1200;
    pvr_compute_fast_snapshot(&q, NULL);
    {
        struct gpu_queue_record rec = {0};
        assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);
    }
    atomic_store(&q.fast.armed_deadline, 500000); /* armed far in future */
    struct gpu_queue_job j5 = make_job(5, 0);
    uint32_t f5 = 0;
    assert(pvr_compute_fast_submit(&q, 0, &j5, &f5) == GPU_QUEUE_OK && f5 == 2);
    assert(worker_wakes == 2 && "earlier deadline than armed_deadline must wake worker");

    /* Seal and re-ready must reset armed_deadline to 0 so next submit wakes worker. */
    timeline_word = 2;
    mock_now = 1300;
    pvr_compute_fast_snapshot(&q, NULL);
    struct gpu_queue_record rec5 = {0};
    assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec5) == GPU_QUEUE_OK);
    pvr_compute_fast_seal(&q);
    assert(atomic_load(&q.fast.armed_deadline) == 0);
    pvr_compute_fast_ready(&q);
    struct gpu_queue_job j6 = make_job(6, 0);
    uint32_t f6 = 0;
    assert(pvr_compute_fast_submit(&q, 0, &j6, &f6) == GPU_QUEUE_OK && f6 == 3);
    assert(worker_wakes == 3 && "first submit after ready must wake worker");

    /* 3. CCCB cached read refreshes from control block once cached ring fills. */
    timeline_word = 3;
    mock_now = 1400;
    pvr_compute_fast_snapshot(&q, NULL);
    assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec5) == GPU_QUEUE_OK);
    unsigned reads_before = cccb_control_reads;
    assert(reads_before == 0);
    uint32_t seq = 7;
    for (unsigned round = 0; round < 32; ++round) {
        /* Advance firmware read cursor behind our write cursor in control block. */
        pvr_put32(cccb_ctrl + 4, q.client.write);
        pvr_put32(kccb_ctrl + 128, svc.queue.host_write);
        struct gpu_queue_job j = make_job(seq++, 0);
        uint32_t f = 0;
        mock_now += 100;
        assert(pvr_compute_fast_submit(&q, 0, &j, &f) == GPU_QUEUE_OK);
        timeline_word = f;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec5) == GPU_QUEUE_OK);
    }
    /* 32 jobs on a 4096-byte ring (~136 bytes/job) wraps ~1 time -> 2 reads (mask+read), not 64. */
    assert(cccb_control_reads >= 2 && cccb_control_reads <= 6);

    /* A waiter beyond the old mask width still receives the direct wake.
     * Arming a later fence leaves it waiting until its own completion. */
    struct pvr_compute_queue_client many[34] = {0};
    q.clients = many;
    q.client_count = sizeof(many) / sizeof(many[0]);
    many[33].task = (TaskHandle_t)(uintptr_t)0x3300;
    unsigned wakes_before = client_wakes;
    BaseType_t woken = pdFALSE;
    atomic_store(&many[33].waiter, 20);
    pvr_compute_fast_notify_completed(&q, 19, &woken);
    assert(!woken && client_wakes == wakes_before && atomic_load(&many[33].waiter) == 20);
    pvr_compute_fast_notify_completed(&q, 20, &woken);
    assert(woken && client_wakes == wakes_before + 1 && !atomic_load(&many[33].waiter));

    /* Unlock only enters the scheduler for clients it can wake. */
    unsigned before = critical_entries;
    many[33].waiter = q.fast.completed + 1;
    assert(pvr_compute_fast_lock(&q));
    pvr_compute_fast_unlock(&q);
    assert(critical_entries == before && client_wakes == wakes_before + 1 && many[33].waiter);
    many[0].task = (TaskHandle_t)(uintptr_t)0x2000;
    many[0].lock_waiter = 1;
    assert(pvr_compute_fast_lock(&q));
    pvr_compute_fast_unlock(&q);
    assert(!many[0].lock_waiter && many[33].waiter && client_wakes == wakes_before + 2);
    ++q.fast.completed;
    assert(pvr_compute_fast_lock(&q));
    pvr_compute_fast_unlock(&q);
    assert(!many[33].waiter && client_wakes == wakes_before + 3);

    /* 4. Exhaustive interleaving model check of the Dekker notification protocol
     * (pvr_gpu_service_notify_clients vs pvr_gpu_service_wait_event) with 1 and 2
     * concurrent producers, both blocking and racing with timeout. */
    struct dekker_state {
        unsigned p1, p2, c;       /* program counters: p=0..3, c=0..5 */
        unsigned seq, waiting, gave, notify, crit_owner; /* crit_owner: 0=none, 1=c */
        unsigned p1_seen, p2_seen, c_changed, c_woke;
    };
    unsigned long dekker_states = 0, dekker_terminals = 0;
    /* Iterative explicit DFS stack to explore every atomic interleaving. */
    struct dekker_state stack[256];
    for (unsigned mode = 0; mode < 4; ++mode) {
        int two_prod = (mode & 1) != 0, allow_timeout = (mode & 2) != 0;
        unsigned sp = 0;
        stack[sp++] = (struct dekker_state){.p1 = 0, .p2 = two_prod ? 0 : 3, .c = 0};
        while (sp) {
            struct dekker_state s = stack[--sp];
            ++dekker_states;
            int progressed = 0;
            /* Producer 1 steps (0: fetch_add seq, 1: load waiting, 2: crit deliver) */
            if (s.p1 == 0) {
                struct dekker_state n = s; n.seq++; n.p1 = 1; stack[sp++] = n; progressed = 1;
            } else if (s.p1 == 1) {
                struct dekker_state n = s; n.p1_seen = n.waiting; n.p1 = n.p1_seen ? 2 : 3;
                stack[sp++] = n; progressed = 1;
            } else if (s.p1 == 2 && !s.crit_owner) {
                struct dekker_state n = s;
                if (n.waiting) { n.gave = 1; n.notify = 1; }
                n.p1 = 3; stack[sp++] = n; progressed = 1;
            }
            /* Producer 2 steps */
            if (s.p2 == 0) {
                struct dekker_state n = s; n.seq++; n.p2 = 1; stack[sp++] = n; progressed = 1;
            } else if (s.p2 == 1) {
                struct dekker_state n = s; n.p2_seen = n.waiting; n.p2 = n.p2_seen ? 2 : 3;
                stack[sp++] = n; progressed = 1;
            } else if (s.p2 == 2 && !s.crit_owner) {
                struct dekker_state n = s;
                if (n.waiting) { n.gave = 1; n.notify = 1; }
                n.p2 = 3; stack[sp++] = n; progressed = 1;
            }
            /* Consumer steps matching pvr_gpu_service_wait_event line-for-line:
             * c=0: enter crit, waiting=1, gave=0
             * c=1: load seq -> c_changed
             * c=2: if changed: waiting=0, exit crit -> done (c=5); else exit crit -> sleep (c=3)
             * c=3: wait_until (consume notify -> c=4, or timeout if allowed -> c=4)
             * c=4: crit cleanup: waiting=0; if gave { notify=0; gave=0; } -> done (c=5) */
            if (s.c == 0 && !s.crit_owner) {
                struct dekker_state n = s; n.crit_owner = 1; n.waiting = 1; n.gave = 0; n.c = 1;
                stack[sp++] = n; progressed = 1;
            } else if (s.c == 1) {
                struct dekker_state n = s; n.c_changed = (n.seq != 0); n.c = 2;
                stack[sp++] = n; progressed = 1;
            } else if (s.c == 2) {
                struct dekker_state n = s; n.crit_owner = 0;
                if (n.c_changed) { n.waiting = 0; n.c_woke = 1; n.c = 5; }
                else { n.c = 3; }
                stack[sp++] = n; progressed = 1;
            } else if (s.c == 3) {
                if (s.notify) {
                    struct dekker_state n = s; n.notify = 0; n.c_woke = 1; n.c = 4;
                    stack[sp++] = n; progressed = 1;
                } else if (allow_timeout) {
                    struct dekker_state n = s; n.c = 4;
                    stack[sp++] = n; progressed = 1;
                }
            } else if (s.c == 4 && !s.crit_owner) {
                struct dekker_state n = s; n.waiting = 0;
                if (n.gave) { n.notify = 0; n.gave = 0; }
                n.c = 5; stack[sp++] = n; progressed = 1;
            }
            if (!progressed) {
                /* Terminal state: must NEVER deadlock in sleep, must NEVER leak notify/waiting/gave. */
                assert(s.p1 == 3 && s.p2 == 3 && s.c == 5 && "lost wakeup or deadlock in Dekker wait_event");
                if (!allow_timeout) assert(s.c_woke == 1);
                assert(s.waiting == 0 && s.gave == 0 && s.notify == 0 && "leaked notification after wait_event");
                ++dekker_terminals;
            }
            assert(sp < 250);
        }
    }
    assert(dekker_terminals > 500);

    /* 5. Firmware scheduling state (active_pm_latency_ms and config_flags). */
    {
        static unsigned char fw_pool[262144];
        static uint64_t fw_pages[64];
        struct pvr_mips_buffer fw_bufs[PVR_FW_RESOURCE_COUNT];
        struct pvr_mips_object fw_maps[PVR_FW_RESOURCE_COUNT];
        size_t off = 0, pidx = 0;
        for (unsigned i = 0; i < PVR_FW_RESOURCE_COUNT; ++i) {
            const struct pvr_fw_resource_layout *l = pvr_fw_state_layout((enum pvr_fw_resource)i);
            unsigned np = l->allocation_bytes / 4096;
            for (unsigned p = 0; p < np; ++p)
                fw_pages[pidx + p] = UINT64_C(0x50000000) + (off + p * 4096u);
            fw_bufs[i] = (struct pvr_mips_buffer){{fw_pool + off, l->allocation_bytes}, fw_pages + pidx, np};
            off += l->allocation_bytes;
            pidx += np;
        }
        struct pvr_fw_state_config bad = {.bvnc = PVR_FW_A733_BVNC, .gpu_clock_hz = 600000000,
            .clusters = 1, .slc_kilobytes = 16, .active_pm_latency_ms = PVR_FW_MAX_APM_LATENCY_MS + 1};
        assert(!pvr_fw_state_prepare(fw_bufs, &bad, fw_maps));
        bad.active_pm_latency_ms = PVR_FW_DEFAULT_APM_LATENCY_MS;
        bad.config_flags = 1u; /* unknown bit */
        assert(!pvr_fw_state_prepare(fw_bufs, &bad, fw_maps));
        struct pvr_fw_state_config good = {.bvnc = PVR_FW_A733_BVNC, .gpu_clock_hz = 600000000,
            .clusters = 1, .slc_kilobytes = 16, .active_pm_latency_ms = PVR_FW_DEFAULT_APM_LATENCY_MS,
            .config_flags = PVR_FW_CONFIG_DISABLE_CLKGATING};
        assert(pvr_fw_state_prepare(fw_bufs, &good, fw_maps) == 1);
        assert(pvr_get32((const unsigned char *)fw_bufs[PVR_FW_SYSTEM_INIT].storage.cpu + 348) == PVR_FW_DEFAULT_APM_LATENCY_MS);
        assert(pvr_get32((const unsigned char *)fw_bufs[PVR_FW_RUNTIME_CONFIG].storage.cpu + 0) == PVR_FW_DEFAULT_APM_LATENCY_MS);
        assert(pvr_get32((const unsigned char *)fw_bufs[PVR_FW_RUNTIME_CONFIG].storage.cpu + 24) == UINT32_MAX);
        assert(pvr_get32(fw_bufs[PVR_FW_OS_DATA].storage.cpu) == 8);
        assert(pvr_get32(fw_bufs[PVR_FW_SYSTEM_DATA].storage.cpu) == (PVR_FW_CONFIG_DISABLE_CLKGATING | (2u << 16)));
        assert(!pvr_get32(fw_bufs[PVR_FW_TRACE_CONTROL].storage.cpu));
    }

    /* 6. 64-slot ring wrap starting from slot 48 + 30 consecutive 64-dispatch batches
     * wrapping BOTH payload ring and 4 KiB CCCB ring + slot reuse + partial-batch conflict at slot 48. */
    {
        setup_queue(GPU_QUEUE_ABI_GRID, 7);
        q.lease[0].access = SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_WRITE;
        static struct gpu_queue_job b64[64];
        static struct gpu_queue_fence f64[64];
        uint32_t seq6 = 0;
        /* Advance q.fast.head to slot 48 via a 48-dispatch batch. */
        for (unsigned i = 0; i < 48; ++i) b64[i] = make_job(++seq6, i * 64);
        uint32_t acc = 0;
        assert(pvr_compute_fast_submit_batch(&q, 0, b64, 48, f64, &acc) == GPU_QUEUE_OK && acc == 48);
        assert(q.fast.head == 48);
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        for (unsigned i = 0; i < 48; ++i) {
            struct gpu_queue_record rec = {0};
            assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK && rec.sequence == i + 1);
        }
        assert(!q.fast.used && q.fast.head == 48);

        /* Submit a full 64-dispatch CDM-chained batch wrapping slot 48..63 -> 0..47. */
        for (unsigned i = 0; i < 64; ++i) b64[i] = make_job(++seq6, i * 64);
        unsigned cleans_wrap = cache_cleans;
        assert(pvr_compute_fast_submit_batch(&q, 0, b64, 64, f64, &acc) == GPU_QUEUE_OK && acc == 64);
        assert(q.fast.head == 48 && q.fast.used == 64);
        /* 64 input cleans + 2 wrapped payload segment cleans (48..63 and 0..47). */
        assert(cache_cleans - cleans_wrap == 64 + 2);
        /* Verify CDM STREAM_LINK across the wrap boundary (63 -> 0) and terminate at slot 47. */
        for (unsigned i = 0; i < 63; ++i) {
            unsigned cur = (48 + i) & 63u, nxt = (cur + 1) & 63u;
            const unsigned char *cdm = job_slots + cur * STRIDE + PVR_COMPUTE_QUEUE_CDM;
            const uint64_t next_cdm = q.job_gpu + nxt * STRIDE + PVR_COMPUTE_QUEUE_CDM;
            assert(pvr_get32(cdm + 28) == ((1u << 30) | (uint32_t)((next_cdm >> 32) & 0xffu)));
            assert(pvr_get32(cdm + 32) == (uint32_t)(next_cdm & ~UINT64_C(3)));
        }
        assert((pvr_get32(job_slots + 47 * STRIDE + PVR_COMPUTE_QUEUE_CDM + 56) >> 30) == 2u);
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        /* Collect slots 63 and 0 first. FIFO collection must skip both holes. */
        for (unsigned i = 15; i <= 16; ++i) {
            struct gpu_queue_record rec = {0};
            assert(pvr_compute_fast_collect(&q, 0, f64[i].serial, f64[i].sequence, &rec) == GPU_QUEUE_OK &&
                   rec.sequence == 48 + i + 1);
        }
        for (unsigned i = 0; i < 64; ++i) {
            if (i == 15 || i == 16) continue;
            struct gpu_queue_record rec = {0};
            assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK && rec.sequence == 48 + i + 1);
        }
        assert(!q.fast.used && atomic_load(&q.clients[0].pending) == 0);

        /* Reusing previously-linked slot 48 for a single dispatch must overwrite STREAM_LINK with TERMINATE. */
        struct gpu_queue_job single = make_job(++seq6, 0);
        uint32_t single_f = 0;
        assert(pvr_compute_fast_submit(&q, 0, &single, &single_f) == GPU_QUEUE_OK);
        const unsigned char *restored = job_slots + 48 * STRIDE + PVR_COMPUTE_QUEUE_CDM;
        assert(pvr_get32(restored + 28) == 7 && (pvr_get32(restored + 56) >> 30) == 2u);
        assert(last_clean == (uintptr_t)restored && last_clean_bytes == 64);
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        {
            struct gpu_queue_record rec = {0};
            assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK && rec.sequence == seq6);
        }

        /* 30 consecutive 64-dispatch batches wrapping both payload ring (64) and CCCB (4096 B). */
        for (unsigned round = 0; round < 30; ++round) {
            pvr_put32(cccb_ctrl + 4, q.client.write);
            pvr_put32(kccb_ctrl + 128, svc.queue.host_write);
            for (unsigned i = 0; i < 64; ++i) b64[i] = make_job(++seq6, i * 64);
            mock_now += 100;
            assert(pvr_compute_fast_submit_batch(&q, 0, b64, 64, f64, &acc) == GPU_QUEUE_OK && acc == 64);
            timeline_word = q.timeline_serial;
            mock_now += 50;
            pvr_compute_fast_snapshot(&q, NULL);
            for (unsigned i = 0; i < 64; ++i) {
                struct gpu_queue_record rec = {0};
                assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK &&
                       rec.sequence == b64[i].sequence);
            }
            assert(!q.fast.used);
        }

        /* Partial-batch conflict prefix starting at wrapped slot 48: 17th job conflicts with 1st. */
        setup_queue(GPU_QUEUE_ABI_GRID, 7);
        q.lease[0].access = SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_WRITE;
        seq6 = 0;
        for (unsigned i = 0; i < 48; ++i) b64[i] = make_job(++seq6, i * 64);
        assert(pvr_compute_fast_submit_batch(&q, 0, b64, 48, f64, &acc) == GPU_QUEUE_OK && acc == 48);
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        for (unsigned i = 0; i < 48; ++i) {
            struct gpu_queue_record rec = {0};
            assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);
        }
        assert(q.fast.head == 48 && !q.fast.used);
        struct gpu_queue_job partial[20];
        struct gpu_queue_fence pfences[20] = {0};
        for (unsigned i = 0; i < 20; ++i) partial[i] = make_job(++seq6, (i == 16 ? 0u : i) * 64u);
        acc = 0;
        pvr_put32(cccb_ctrl + 4, q.client.write);
        pvr_put32(kccb_ctrl + 128, svc.queue.host_write);
        mock_now += 100;
        assert(pvr_compute_fast_submit_batch(&q, 0, partial, 20, pfences, &acc) == GPU_QUEUE_BUSY && acc == 16);
        assert(q.fast.head == 0 && q.fast.used == 16);
        assert((pvr_get32(job_slots + 63 * STRIDE + PVR_COMPUTE_QUEUE_CDM + 56) >> 30) == 2u);
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        for (unsigned i = 0; i < 16; ++i) {
            struct gpu_queue_record rec = {0};
            assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);
        }
        assert(!q.fast.used);
    }

    /* 7. Run 2 quiesce-stall reproduction: pvr_compute_queue_quiesce must drain ALL
     * completed owed jobs (4 and 64) in a single call so failure return never stalls
     * waiting for an already-complete job. */
    {
        setup_queue(GPU_QUEUE_ABI_GRID, 7);
        svc.config.job_irq_ack = mock_irq_ack;
        current_task = svc.worker;
        /* Case A: 4 pipelined single jobs completed before failure quiesce (Run 2 shape). */
        for (unsigned i = 1; i <= 4; ++i) {
            struct gpu_queue_job j = make_job(i, i * 64);
            uint32_t f = 0;
            assert(pvr_compute_fast_submit(&q, 0, &j, &f) == GPU_QUEUE_OK);
        }
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        atomic_store(&q.final_close, 1);
        uint32_t abandoned = 0;
        assert(pvr_compute_queue_quiesce(&q, &abandoned) == 1);
        assert(abandoned == 4 && !q.fast.used && !atomic_load(&q.clients[0].client_owed) &&
               !atomic_load(&q.clients[0].pending) && q.phase == PVR_COMPUTE_QUEUE_READY && !q.owed);

        /* Case B: 64 batched jobs completed before failure quiesce. */
        setup_queue(GPU_QUEUE_ABI_GRID, 7);
        svc.config.job_irq_ack = mock_irq_ack;
        current_task = svc.worker;
        static struct gpu_queue_job b64q[64];
        static struct gpu_queue_fence f64q[64];
        for (unsigned i = 0; i < 64; ++i) b64q[i] = make_job(i + 1, i * 64);
        uint32_t acc = 0;
        assert(pvr_compute_fast_submit_batch(&q, 0, b64q, 64, f64q, &acc) == GPU_QUEUE_OK && acc == 64);
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        atomic_store(&q.final_close, 1);
        abandoned = 0;
        assert(pvr_compute_queue_quiesce(&q, &abandoned) == 1);
        assert(abandoned == 64 && !q.fast.used && !atomic_load(&q.clients[0].client_owed));
    }

    /* 8. Internal lock contention returns PVR_COMPUTE_FAST_LOCKED (distinct from
     * real queue/conflict GPU_QUEUE_BUSY), and O(1) pvr_compute_fast_poll locates
     * the earliest uncompleted job independent of ring capacity. */
    {
        setup_queue(GPU_QUEUE_ABI_GRID, 7);
        assert(pvr_compute_fast_lock(&q) == 1);
        struct gpu_queue_job j = make_job(1, 0);
        struct gpu_queue_fence f = {0};
        uint32_t s = 0, acc = 0;
        assert(pvr_compute_fast_submit(&q, 0, &j, &s) == PVR_COMPUTE_FAST_LOCKED && !s);
        assert(pvr_compute_fast_submit_batch(&q, 0, &j, 1, &f, &acc) == PVR_COMPUTE_FAST_LOCKED && !acc);
        /* A contended unlock consumes the worker wake exactly once. */
        atomic_store(&q.owner_waiting, 1);
        pvr_compute_fast_unlock(&q);
        assert(worker_wakes == 1 && !atomic_load(&q.owner_waiting));
        assert(pvr_compute_fast_lock(&q));
        pvr_compute_fast_unlock(&q);
        assert(worker_wakes == 1);
        assert(pvr_compute_fast_submit(&q, 0, &j, &s) == GPU_QUEUE_OK && s == 1);
        assert(!atomic_load(&q.clients[0].lock_waiter));
        timeline_word = 1;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        struct gpu_queue_record rec = {0};
        assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);

        /* O(1) pvr_compute_fast_poll across 64 jobs wrapped from slot 48 + faulted-entry fallback. */
        static struct gpu_queue_job b64p[64];
        static struct gpu_queue_fence f64p[64];
        uint32_t seq8 = 1;
        for (unsigned i = 0; i < 47; ++i) b64p[i] = make_job(++seq8, i * 64);
        assert(pvr_compute_fast_submit_batch(&q, 0, b64p, 47, f64p, &acc) == GPU_QUEUE_OK && acc == 47);
        timeline_word = q.timeline_serial;
        mock_now += 50;
        pvr_compute_fast_snapshot(&q, NULL);
        for (unsigned i = 0; i < 47; ++i) assert(pvr_compute_fast_collect(&q, 0, 0, 0, &rec) == GPU_QUEUE_OK);
        assert(q.fast.head == 48 && q.timeline_serial == 48);
        /* Submit 2 batches of 32 with distinct timestamps (deadlines) wrapping 48..63 -> 0..47. */
        for (unsigned i = 0; i < 32; ++i) b64p[i] = make_job(++seq8, i * 64);
        mock_now = 5000;
        assert(pvr_compute_fast_submit_batch(&q, 0, b64p, 32, f64p, &acc) == GPU_QUEUE_OK && acc == 32);
        for (unsigned i = 0; i < 32; ++i) b64p[i] = make_job(++seq8, (32 + i) * 64);
        mock_now = 6000;
        assert(pvr_compute_fast_submit_batch(&q, 0, b64p, 32, f64p + 32, &acc) == GPU_QUEUE_OK && acc == 32);
        assert(pvr_compute_fast_poll(&q) == 0 && q.phase == PVR_COMPUTE_QUEUE_IN_FLIGHT &&
               q.deadline == 5000 + q.job_us);
        /* Advance completed to 48 + 32 = 80: next earliest is serial 81 at deadline 6000 + job_us. */
        atomic_store(&q.fast.completed, 80);
        assert(pvr_compute_fast_poll(&q) == 0 && q.deadline == 6000 + q.job_us);
        /* Fault entry for serial 81: bounded fallback must still find serial 82. */
        q.fast.entry[80 % q.fast.capacity].fault = GPU_QUEUE_HANG;
        assert(pvr_compute_fast_poll(&q) == 0 && q.deadline == 6000 + q.job_us);
        /* Once completed reaches submitted (112), O(1) idle poll sees READY. */
        atomic_store(&q.fast.completed, 112);
        assert(pvr_compute_fast_poll(&q) == 0 && q.phase == PVR_COMPUTE_QUEUE_READY && !q.owed);
    }

    printf("PASS fast-path host invariants: local_words, wake_coalesce, cdm_chain_64, ring_wrap_48, "
           "late_batch_recovery, restart_wait, quiesce_multi, submit_lock_wait, attached_expiry, o1_poll, fw_apm, cccb_cache (reads=%u/38 jobs), "
           "dekker_model (%lu states, %lu terminal interleavings)\n",
        cccb_control_reads, dekker_states, dekker_terminals);
    assert(!locks_held); /* Every submit and collect above released what it counted. */
    return 0;
}
