/* Application calls use shared slots and the service's copied ticket path. */
#include "pvr_compute_queue.h"
#include "gpu_queue_dispatch_probe.h"
#include "pvr_gpu_service.h"
#include "os_priority_order.h"
#include "a733_range.h"
#include "sunstone_latency.h"
#include "aarch64_device_memory.h"
#include "pvr_gpu_call.h"
#include <string.h>
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
#include "a733_nsi_counters.h"
int os_nsi_counters_call(struct a733_nsi_counter_call *);
#endif

static struct pvr_compute_queue *instance;
__attribute__((weak)) int pvr_compute_queue_runtime_sync(void) { return 1; }
__attribute__((weak)) int pvr_compute_queue_runtime_admit(void) { return 1; }
__attribute__((weak)) int pvr_compute_queue_runtime_program(const struct gpu_queue_program *p) { (void)p; return 1; }
__attribute__((weak)) void pvr_compute_queue_runtime_opened(uint64_t epoch) { (void)epoch; }
__attribute__((weak)) void pvr_compute_queue_runtime_closed(void) { }

static int setup_client(struct pvr_compute_queue_client *client)
{
    *client = (struct pvr_compute_queue_client){0};
    client->completions = xQueueCreateStatic(1, sizeof(struct gpu_queue_record),
        client->completion_storage, &client->completion_state);
    return client->completions != NULL;
}
int pvr_compute_queue_client_bind(struct pvr_compute_queue *q,
    struct pvr_compute_queue_client *clients, unsigned capacity)
{
    if (!q || instance || !q->service || !q->service->clients || !q->service->client_count || !q->service->clients[0].task ||
        !capacity || capacity > q->service->client_count ||
        (capacity > 1 && capacity == q->service->client_count) ||
        (uintptr_t)clients % _Alignof(struct pvr_compute_queue_client) ||
        !a733_span_excl_nonempty(clients, (size_t)capacity * sizeof(*clients)) ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED || !setup_client(clients)) return 0;
    clients[0].task = q->service->clients[0].task;
    q->clients = clients;
    q->client_capacity = capacity;
    q->client_count = 1;
    instance = q;
    return 1;
}
int pvr_compute_queue_client_register(struct pvr_compute_queue *q, TaskHandle_t task)
{
    if (!q || q != instance || !task || q->client_count >= q->client_capacity ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    unsigned index = q->client_count;
    struct pvr_compute_queue_client *client = &q->clients[index];
    /* Service slot 1 belongs to the thermal owner. */
    if (!setup_client(client) || !pvr_gpu_service_bind(q->service, index + 1, task)) return 0;
    client->task = task;
    ++q->client_count;
    return 1;
}
static int caller(struct pvr_compute_queue *q, unsigned client)
{
    if (!q || client >= q->client_count || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) return 0;
    TaskHandle_t expected = q->clients[client].task;
    return expected && expected==xTaskGetCurrentTaskHandle();
}
static uint64_t svc_epoch(const struct pvr_compute_queue *q)
{ return atomic_load_explicit(&q->service->published_epoch, memory_order_acquire); }
static int send(struct pvr_compute_queue *q, unsigned operation, uint64_t *ticket)
{
    const struct pvr_gpu_service_request r = {(enum pvr_gpu_service_operation)operation,
        operation == PVR_GPU_SERVICE_STATUS ? 0 : UINT64_C(3000000)};
    return pvr_gpu_service_send_epoch(q->service, svc_epoch(q), &r, 0, ticket);
}
static int collect_now(struct pvr_compute_queue *q, uint64_t *ticket, TickType_t wait,
    struct pvr_gpu_service_reply *reply)
{
    if (!*ticket || !pvr_gpu_service_collect(q->service, *ticket, reply, wait)) return 0;
    *ticket = 0; return 1;
}

/* ---- Single injected wait primitive (precise deadline on OS, ticks elsewhere) ---- */
#ifdef SUNSTONE_A733_OS
struct qwait { uint64_t until; };
static struct qwait qwait_absolute(uint64_t us)
{ return (struct qwait){us < OS_NO_DEADLINE_US ? us : OS_NO_DEADLINE_US}; }
static struct qwait qwait_ticks(uint32_t ticks)
{
    if (ticks == GPU_QUEUE_WAIT_FOREVER) return (struct qwait){OS_NO_DEADLINE_US};
    uint64_t now = sunstone_deadline_now_us(), span = (uint64_t)ticks * 1000000 / configTICK_RATE_HZ;
    return (struct qwait){now < OS_NO_DEADLINE_US - span ? now + span : OS_NO_DEADLINE_US};
}
static int qwait_expired(struct qwait w) { return sunstone_deadline_now_us() >= w.until; }
static int qwait_notify(struct qwait w)
{
    if (sunstone_deadline_now_us() >= w.until) return 0;
    return sunstone_deadline_task_wait_until(w.until, PVR_COMPUTE_FAST_NOTIFY) == SUNSTONE_DEADLINE_ERROR ? -1 : 1;
}
static int qwait_step(struct pvr_compute_queue *q, uint64_t seq, struct qwait w)
{
    if (sunstone_deadline_now_us() >= w.until) return GPU_QUEUE_TIMEOUT;
    return pvr_gpu_service_wait_event(q->service, seq, w.until) == SUNSTONE_DEADLINE_ERROR ? GPU_QUEUE_FAULT : GPU_QUEUE_OK;
}
static int qwait_reply(struct pvr_compute_queue *q, uint64_t *ticket, struct qwait w, struct pvr_gpu_service_reply *reply)
{
    for (;;) {
        uint64_t seq = pvr_gpu_service_event_sequence(q->service);
        if (collect_now(q, ticket, 0, reply)) return GPU_QUEUE_OK;
        int r = qwait_step(q, seq, w);
        if (r != GPU_QUEUE_OK) return r;
    }
}
static int qwait_record(struct pvr_compute_queue *q, QueueHandle_t queue, struct qwait w, struct gpu_queue_record *record)
{
    for (;;) {
        uint64_t seq = pvr_gpu_service_event_sequence(q->service);
        if (xQueueReceive(queue, record, 0) == pdTRUE) return GPU_QUEUE_OK;
        if (atomic_load(&q->lost)) return GPU_QUEUE_TIMEOUT;
        int r = qwait_step(q, seq, w);
        if (r != GPU_QUEUE_OK) return r;
    }
}
static inline void qwait_notify_clients(struct pvr_compute_queue *q) { pvr_gpu_service_notify_clients(q->service); }
static inline uint64_t qwait_seq(struct pvr_compute_queue *q) { return pvr_gpu_service_event_sequence(q->service); }
#else
struct qwait { TickType_t began, budget; };
static struct qwait qwait_ticks(uint32_t ticks)
{ return (struct qwait){xTaskGetTickCount(), ticks == GPU_QUEUE_WAIT_FOREVER ? portMAX_DELAY : (TickType_t)ticks}; }
static struct qwait qwait_absolute(uint64_t us)
{
    struct qwait w = qwait_ticks(GPU_QUEUE_WAIT_FOREVER);
    if (us == UINT64_MAX) return w;
    const uint64_t period = 1000000 / configTICK_RATE_HZ;
    uint64_t end = us / period + (us % period != 0);
    uint64_t left = end > w.began ? end - w.began : 0;
    w.budget = left < portMAX_DELAY ? (TickType_t)left : portMAX_DELAY - 1;
    return w;
}
static TickType_t qwait_rem(struct qwait w)
{
    if (w.budget == portMAX_DELAY) return portMAX_DELAY;
    TickType_t e = xTaskGetTickCount() - w.began;
    return e >= w.budget ? 0 : w.budget - e;
}
static int qwait_expired(struct qwait w) { return !w.budget || (w.budget != portMAX_DELAY && !qwait_rem(w)); }
static int qwait_notify(struct qwait w)
{ TickType_t r = qwait_rem(w); return r && ulTaskNotifyTakeIndexed(PVR_COMPUTE_FAST_NOTIFY, pdTRUE, r) ? 1 : 0; }
static int qwait_step(struct pvr_compute_queue *q, uint64_t seq, struct qwait w)
{ (void)q; (void)seq; if (!qwait_rem(w)) return GPU_QUEUE_TIMEOUT; vTaskDelay(1); return GPU_QUEUE_OK; }
static int qwait_reply(struct pvr_compute_queue *q, uint64_t *ticket, struct qwait w, struct pvr_gpu_service_reply *reply)
{ return collect_now(q, ticket, qwait_rem(w), reply) ? GPU_QUEUE_OK : GPU_QUEUE_TIMEOUT; }
static int qwait_record(struct pvr_compute_queue *q, QueueHandle_t queue, struct qwait w, struct gpu_queue_record *record)
{ (void)q; return xQueueReceive(queue, record, qwait_rem(w)) == pdTRUE ? GPU_QUEUE_OK : GPU_QUEUE_TIMEOUT; }
static inline void qwait_notify_clients(struct pvr_compute_queue *q) { (void)q; }
static inline uint64_t qwait_seq(struct pvr_compute_queue *q) { (void)q; return 0; }
#endif

/* ---- Context creation, fast-call dispatch, and direct waits ---- */
static int creation(struct pvr_compute_queue *q, uint32_t ticks)
{
    struct qwait w = qwait_ticks(ticks);
    if (q->create_ticket) {
        struct pvr_gpu_service_reply reply;
        int r = qwait_reply(q, &q->create_ticket, w, &reply);
        if (r != GPU_QUEUE_OK) return r;
        if (reply.result != PVR_GPU_SERVICE_OK) {
            q->create_done = 2;
            return reply.result == PVR_GPU_SERVICE_FAULT ? GPU_QUEUE_FAULT : GPU_QUEUE_REFUSED;
        }
        q->create_pending = 2;
    }
    if (q->create_done) return q->create_done == 1 ? GPU_QUEUE_OK : GPU_QUEUE_REFUSED;
    if (q->create_pending != 2) return GPU_QUEUE_REFUSED;
    struct gpu_queue_record record;
    int r = qwait_record(q, q->clients[0].completions, w, &record);
    if (r != GPU_QUEUE_OK) return r == GPU_QUEUE_FAULT || atomic_load(&q->lost) ? GPU_QUEUE_FAULT : GPU_QUEUE_TIMEOUT;
    if (record.result != GPU_QUEUE_OK || record.sequence) return GPU_QUEUE_FAULT;
    q->create_done = 1;
    pvr_compute_queue_runtime_opened(svc_epoch(q));
    return GPU_QUEUE_OK;
}
static int pvr_compute_queue_copy_lease_info(struct pvr_compute_queue *, unsigned,
    struct gpu_queue_lease_info *, uint32_t);

static int direct_lease_info(struct gpu_queue_context, struct gpu_queue_lease_info *, uint32_t, struct qwait);

static int attach_collect(struct pvr_compute_queue *q, struct qwait w)
{
    struct pvr_compute_attach *a = &q->attach;
    if (a->ticket) {
        struct pvr_gpu_service_reply reply;
        const int r = qwait_reply(q, &a->ticket, w, &reply);
        if (r != GPU_QUEUE_OK) return r;
        if (reply.result != PVR_GPU_SERVICE_OK) {
            atomic_store(&a->phase, PVR_COMPUTE_ATTACH_IDLE);
            return reply.result == PVR_GPU_SERVICE_BUSY ? GPU_QUEUE_BUSY :
                reply.result == PVR_GPU_SERVICE_FAULT ? GPU_QUEUE_FAULT : GPU_QUEUE_REFUSED;
        }
    }
    for (;;) {
        const uint64_t seq = qwait_seq(q);
        if (atomic_load_explicit(&a->phase, memory_order_acquire) == PVR_COMPUTE_ATTACH_DONE) break;
        int r = qwait_step(q, seq, w);
        if (r != GPU_QUEUE_OK) return r;
    }
    return GPU_QUEUE_OK;
}

static int attach_create(struct pvr_compute_queue *q, const struct gpu_queue_context_config *c, uint32_t ticks,
                         struct gpu_queue_context *out, struct gpu_queue_lease_info *info)
{
    struct pvr_compute_attach *a = &q->attach;
    if (!q->service->config.compute_heap || !q->service->config.job_irq_ack) return GPU_QUEUE_REFUSED;
    if (atomic_load(&q->close_pending)) return GPU_QUEUE_BUSY;
    struct qwait w = qwait_ticks(ticks);
    if (atomic_load(&a->phase) != PVR_COMPUTE_ATTACH_IDLE && a->destroy_generation) return GPU_QUEUE_BUSY;
    if (atomic_load(&a->phase) == PVR_COMPUTE_ATTACH_IDLE) {
        a->destroy_generation = 0;
        if (!c->program || !c->lease_count || (!c->lease_requests && c->lease_count > GPU_QUEUE_INLINE_LEASES))
            return GPU_QUEUE_REFUSED;
        q->create_program = *c->program;
        q->create_config = *c;
        q->create_config.program = &q->create_program;
        atomic_store_explicit(&a->phase, PVR_COMPUTE_ATTACH_REQUEST, memory_order_release);
        if (!send(q, PVR_GPU_SERVICE_QUEUE_ATTACH, &a->ticket)) {
            atomic_store(&a->phase, PVR_COMPUTE_ATTACH_IDLE);
            return GPU_QUEUE_BUSY;
        }
    }
    const int waited = attach_collect(q, w);
    if (waited != GPU_QUEUE_OK) return waited;
    const struct gpu_queue_context handle = {a->generation, 0};
    const int r = a->result;
    if (r != GPU_QUEUE_OK) {
        atomic_store(&a->phase, PVR_COMPUTE_ATTACH_IDLE);
        return r;
    }
    const int copied = direct_lease_info(handle, info, c->lease_count, w);
    if (copied == GPU_QUEUE_REFUSED || copied == GPU_QUEUE_BUSY || copied == GPU_QUEUE_TIMEOUT) return copied;
    atomic_store(&a->phase, PVR_COMPUTE_ATTACH_IDLE);
    if (copied == GPU_QUEUE_OK) *out = handle;
    return copied;
}

int gpu_queue_context_create(const struct gpu_queue_context_config *c, uint32_t ticks,
    struct gpu_queue_context *out, struct gpu_queue_lease_info *info)
{
    struct pvr_compute_queue *q = instance;
    if (!caller(q, 0) || !c || !out) return GPU_QUEUE_REFUSED;
    if (atomic_load(&q->lost)) return GPU_QUEUE_FAULT;
    if (q->final_close) return GPU_QUEUE_REFUSED;
    if (q->create_done == 1) return attach_create(q, c, ticks, out, info);
    if (q->create_done) return GPU_QUEUE_REFUSED;
    if (!q->create_pending) {
        if (!c->program || !pvr_compute_queue_runtime_program(c->program) || !c->lease_count ||
            (!c->lease_requests && c->lease_count > GPU_QUEUE_INLINE_LEASES) || c->reserved || !ss_accel_priority_valid(c->priority) ||
            (c->priority == SS_ACCEL_LOW && c->outstanding_jobs > 1) ||
            c->payload_cache > GPU_QUEUE_PAYLOAD_UNCACHED) return GPU_QUEUE_REFUSED;
        q->create_program = *c->program; q->create_config = *c;
        q->create_config.program = &q->create_program; q->create_pending = 1;
        if (!send(q, PVR_GPU_SERVICE_QUEUE_CREATE, &q->create_ticket)) { q->create_pending = 0; return GPU_QUEUE_BUSY; }
    }
    int r = creation(q, ticks);
    if (r != GPU_QUEUE_OK) return r;
    r = pvr_compute_queue_copy_lease_info(q, 0, info, c->lease_count);
    if (r == GPU_QUEUE_OK) *out = (struct gpu_queue_context){q->generation, 0};
    return r;
}
int gpu_queue_context_destroy(struct gpu_queue_context c, uint32_t ticks)
{
    struct pvr_compute_queue *q = instance;
    if (!caller(q, 0) || c.client || c.generation <= q->generation ||
        !q->service->config.compute_heap || !q->service->config.job_irq_ack || q->final_close)
        return GPU_QUEUE_REFUSED;
    if (atomic_load(&q->lost)) return GPU_QUEUE_FAULT;
    struct pvr_compute_attach *a = &q->attach;
    const unsigned phase = atomic_load(&a->phase);
    if (phase == PVR_COMPUTE_ATTACH_IDLE) {
        a->destroy_generation = c.generation;
        atomic_store_explicit(&a->phase, PVR_COMPUTE_ATTACH_REQUEST, memory_order_release);
        if (!send(q, PVR_GPU_SERVICE_QUEUE_DESTROY, &a->ticket)) {
            atomic_store(&a->phase, PVR_COMPUTE_ATTACH_IDLE);
            return GPU_QUEUE_BUSY;
        }
    } else if (a->destroy_generation != c.generation) return GPU_QUEUE_BUSY;
    int r = attach_collect(q, qwait_ticks(ticks));
    if (r != GPU_QUEUE_OK) return r;
    r = a->result;
    atomic_store(&a->phase, PVR_COMPUTE_ATTACH_IDLE);
    return r;
}

static int context(struct pvr_compute_queue *q, struct gpu_queue_context c)
{
    if (!caller(q, c.client) || c.generation != q->generation) return GPU_QUEUE_REFUSED;
    if (atomic_load(&q->lost)) return GPU_QUEUE_FAULT;
    if (!q->create_done && q->create_pending) { int r = creation(q, 0); if (r != GPU_QUEUE_OK) return r; }
    return q->create_done == 1 && c.generation == q->generation ? GPU_QUEUE_OK : GPU_QUEUE_REFUSED;
}

extern int pvr_gpu_call(unsigned, void *) __attribute__((weak));
enum { FAST_SUBMIT = 1, FAST_COLLECT = 2, FAST_BATCH = 3, FAST_COUNTERS = 4, FAST_LEASE_INFO = 5, FAST_ATTACHED_OWED = 6, FAST_SUBMIT_PROBE = 7 };
struct fast_submit_call { struct gpu_queue_context context; struct gpu_queue_job job; uint32_t fence; };
struct fast_call {
    _Alignas(8) struct gpu_queue_context context;
    struct gpu_queue_record record;
    uint32_t fence, sequence, wait;
};
struct fast_batch_call {
    struct gpu_queue_context context;
    const struct gpu_queue_job *jobs;
    struct gpu_queue_fence *fences;
    uint32_t count, accepted;
};
struct fast_lease_info_call {
    struct gpu_queue_context context;
    struct gpu_queue_lease_info *info;
    uint32_t capacity;
};
#ifdef SUNSTONE_GPU_FAST_TIMING
struct fast_probe_call {
    struct gpu_queue_context context;
    struct gpu_queue_job job;
    struct gpu_queue_dispatch_probe probe;
    uint32_t serial;
};
#endif
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
struct __attribute__((aligned(8))) fast_counters_call { struct gpu_queue_context context; struct a733_nsi_counter_call call; };
#endif

enum { WAIT_POLL, WAIT_ARM, WAIT_DISARM };
#define PVR_COMPUTE_RECHECK (PVR_COMPUTE_FAST_LOCKED + 1)

static int collect_attached(struct pvr_compute_queue *q, unsigned client, struct fast_call *call)
{
    struct pvr_compute_queue_client *c = &q->clients[client];
    atomic_store_explicit(&c->waiter, 0, memory_order_release);
    if (call->wait == WAIT_DISARM) return GPU_QUEUE_OK;
    int result = pvr_compute_fast_collect(q, client, call->fence, call->sequence, &call->record);
    if (call->wait != WAIT_ARM) return result;
    if (result == PVR_COMPUTE_FAST_PENDING) {
        const uint32_t target = call->fence ? call->fence : atomic_load_explicit(&c->pending, memory_order_acquire);
        atomic_store_explicit(&c->waiter, target, memory_order_seq_cst);
        if (pvr_compute_fence_ready(q, client, target)) return PVR_COMPUTE_RECHECK;
    }
    return result;
}

static int dispatch_context(struct pvr_compute_queue *q, unsigned operation,
                            struct gpu_queue_context identity, void *argument)
{
    struct fast_call *a = argument;
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
    const int counters = operation == FAST_COUNTERS;
#endif
    int r = context(q, identity);
    if (r != GPU_QUEUE_OK || !q->service->config.job_irq_ack) return r == GPU_QUEUE_OK ? GPU_QUEUE_REFUSED : r;
    if (q->retired && operation != FAST_COLLECT) return GPU_QUEUE_REFUSED;
    if (operation == FAST_ATTACHED_OWED) {
        if (identity.client || q->transport_owner) return GPU_QUEUE_REFUSED;
        a->fence = 0;
        pvr_compute_queue_read_enter(q);
        for (struct pvr_compute_queue *c = pvr_compute_queue_next(q); c; c = pvr_compute_queue_next(c)) {
            if (!atomic_load(&c->clients[0].client_owed)) continue;
            a->fence = c->generation;
            break;
        }
        pvr_compute_queue_read_leave(q, NULL);
        return GPU_QUEUE_OK;
    }
    if (operation == FAST_LEASE_INFO) {
        const struct fast_lease_info_call call = *(const struct fast_lease_info_call *)argument;
        if (q->transport_owner && !pvr_compute_fast_lock(q))
            return PVR_COMPUTE_FAST_LOCKED;
        const size_t bytes = q->lease_count * sizeof(*q->lease);
        r = GPU_QUEUE_REFUSED;
        if (!q->retired && call.capacity >= q->lease_count &&
            !((uintptr_t)call.info % _Alignof(struct gpu_queue_lease_info)) &&
            pvr_compute_queue_el0_span(call.info, bytes, 1)) {
            memcpy(call.info, q->lease, bytes);
            r = GPU_QUEUE_OK;
        }
        if (q->transport_owner) pvr_compute_fast_unlock(q);
        return r;
    }
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
    if (counters) {
        if (identity.client) return GPU_QUEUE_REFUSED;
        (void)os_nsi_counters_call(&((struct fast_counters_call *)argument)->call);
        return GPU_QUEUE_OK;
    }
#endif
    if (operation == FAST_COLLECT)
        return q->transport_owner ? collect_attached(q, identity.client, a) :
            pvr_compute_fast_collect(q, identity.client, a->fence, a->sequence, &a->record);
    struct fast_batch_call request;
    if (operation == FAST_BATCH) {
        request = *(struct fast_batch_call *)argument;
        const unsigned capacity = q->transport_owner ? q->admitted_jobs : q->fast.capacity;
        /* A batch that cannot fit must not prompt a retry after cooling. */
        if (!request.count || request.count > capacity) return GPU_QUEUE_REFUSED;
    }
    int live = pvr_compute_queue_runtime_admit();
    if (live != 1) return live < 0 ? GPU_QUEUE_FAULT : GPU_QUEUE_PARKED;
    if (operation == FAST_BATCH) {
        struct fast_batch_call *batch = argument;
        batch->accepted = 0;
        if ((uintptr_t)request.jobs % _Alignof(struct gpu_queue_job) ||
            (uintptr_t)request.fences % _Alignof(struct gpu_queue_fence)) return GPU_QUEUE_REFUSED;
        const size_t job_bytes = request.count * sizeof(*request.jobs);
        const size_t fence_bytes = request.count * sizeof(*request.fences);
        if (!a733_ranges_disjoint_nonempty(request.jobs, job_bytes, request.fences, fence_bytes) ||
            !a733_ranges_disjoint_nonempty(batch, sizeof(*batch), request.jobs, job_bytes) ||
            !a733_ranges_disjoint_nonempty(batch, sizeof(*batch), request.fences, fence_bytes) ||
            !pvr_compute_queue_el0_span(request.jobs, job_bytes, 0) || !pvr_compute_queue_el0_span(request.fences, fence_bytes, 1))
            return GPU_QUEUE_REFUSED;
        return pvr_compute_fast_submit_batch(q, identity.client,
            request.jobs, request.count, request.fences, &batch->accepted);
    }
#ifdef SUNSTONE_GPU_FAST_TIMING
    if (operation == FAST_SUBMIT_PROBE) {
        struct fast_probe_call *call = argument;
        call->probe = (struct gpu_queue_dispatch_probe){0};
        call->serial = 0;
        return pvr_compute_fast_submit_probe(q, identity.client, &call->job, &call->serial, &call->probe);
    }
#endif
    struct fast_submit_call *submit = argument;
    return pvr_compute_fast_submit(q, identity.client, &submit->job, &submit->fence);
}
int pvr_gpu_call_dispatch(unsigned operation, void *argument)
{
    struct pvr_compute_queue *q = instance;
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
    const int counters = operation == FAST_COUNTERS;
#else
    const int counters = 0;
#endif
#ifdef SUNSTONE_GPU_FAST_TIMING
    const int probing = operation == FAST_SUBMIT_PROBE;
#else
    const int probing = 0;
#endif
    if (operation != FAST_SUBMIT && operation != FAST_COLLECT && operation != FAST_BATCH &&
        operation != FAST_LEASE_INFO && operation != FAST_ATTACHED_OWED && !counters && !probing)
        return GPU_QUEUE_REFUSED;
    size_t bytes = operation == FAST_BATCH ? sizeof(struct fast_batch_call) : sizeof(struct fast_call);
    if (operation == FAST_SUBMIT) bytes = sizeof(struct fast_submit_call);
    if (operation == FAST_LEASE_INFO) bytes = sizeof(struct fast_lease_info_call);
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
    if (counters) bytes = sizeof(struct fast_counters_call);
#endif
#ifdef SUNSTONE_GPU_FAST_TIMING
    if (probing) bytes = sizeof(struct fast_probe_call);
#endif
    if (!argument || ((uintptr_t)argument & 7) || !a733_span_excl_nonempty(argument, bytes)) return GPU_QUEUE_REFUSED;
    struct aarch64_translation t;
    uintptr_t first = (uintptr_t)argument, last = first + bytes - 1;
    if (!aarch64_device_translate_el0(first, 1, &t) ||
        ((first >> 12) != (last >> 12) && !aarch64_device_translate_el0(last, 1, &t))) return GPU_QUEUE_REFUSED;
    struct gpu_queue_context identity;
    memcpy(&identity, argument, sizeof(identity));
    if (!q || q->generation == identity.generation)
        return dispatch_context(q, operation, identity, argument);
    struct pvr_compute_queue *primary = instance;
    pvr_compute_queue_read_enter(primary);
    while (q && q->generation != identity.generation) q = pvr_compute_queue_next(q);
    int r = dispatch_context(q, operation, identity, argument);
    pvr_compute_queue_read_leave(primary, NULL);
    return r;
}
static void direct_wait_clear(atomic_uint *waiter)
{
#ifdef SUNSTONE_A733_OS
    taskENTER_CRITICAL();
    atomic_store_explicit(waiter, 0, memory_order_release);
    (void)ulTaskNotifyTakeIndexed(PVR_COMPUTE_FAST_NOTIFY, pdTRUE, 0);
    taskEXIT_CRITICAL();
#else
    atomic_store(waiter, 0);
#endif
}
/* Attached contexts belong to primary client zero. Register on the primary
 * so no pointer into an attached context survives the gateway. The SC pair
 * with unlock prevents both sides from missing the other. */
static int wait_transport(unsigned client, struct qwait w)
{
    struct pvr_compute_queue *q = instance;
    if (qwait_expired(w)) return GPU_QUEUE_TIMEOUT;
    atomic_uint *waiter = &q->clients[client].lock_waiter;
    atomic_store_explicit(waiter, 1, memory_order_seq_cst);
    uintptr_t holder = atomic_load_explicit(&q->fast.locked, memory_order_seq_cst);
    int woke = 1;
    if (holder && !atomic_load(&q->lost)) {
#ifdef SUNSTONE_A733_OS
        ss_kernel_lend((TaskHandle_t)holder);
        if (holder == atomic_load(&q->fast.locked))
            woke = qwait_notify(w);
        ss_kernel_lend_end();
#else
        woke = qwait_notify(w);
#endif
    }
    direct_wait_clear(waiter);
    if (atomic_load(&q->lost) || woke < 0) return GPU_QUEUE_FAULT;
    return woke ? GPU_QUEUE_OK : GPU_QUEUE_TIMEOUT;
}

static int direct_call_locked(unsigned operation, void *argument, unsigned client,
                              const struct gpu_queue_job *jobs, uint32_t count)
{
    int r = pvr_gpu_call(operation, argument);
    if (r != PVR_COMPUTE_FAST_LOCKED) return r;
    /* The gateway validated the batch span before trying the lock. */
    uint64_t until = UINT64_MAX;
    for (unsigned i = 0; i < count; ++i)
        if (jobs[i].not_after_us && jobs[i].not_after_us < until) until = jobs[i].not_after_us;
    struct qwait w = qwait_absolute(until);
    do {
        r = wait_transport(client, w);
        if (r == GPU_QUEUE_TIMEOUT) return GPU_QUEUE_EXPIRED;
        if (r != GPU_QUEUE_OK) return r;
        if (qwait_expired(w)) return GPU_QUEUE_EXPIRED;
        r = pvr_gpu_call(operation, argument);
    } while (r == PVR_COMPUTE_FAST_LOCKED);
    return r;
}
static int direct_lease_info(struct gpu_queue_context context, struct gpu_queue_lease_info *info, uint32_t capacity, struct qwait w)
{
    if (!info) return GPU_QUEUE_OK;
    struct fast_lease_info_call call = {context, info, capacity};
    if (!pvr_gpu_call) return GPU_QUEUE_REFUSED;
    int r;
    while ((r = pvr_gpu_call(FAST_LEASE_INFO, &call)) == PVR_COMPUTE_FAST_LOCKED) {
        r = wait_transport(context.client, w);
        if (r != GPU_QUEUE_OK) break;
    }
    return r;
}

static int pvr_compute_queue_copy_lease_info(struct pvr_compute_queue *q, unsigned client,
    struct gpu_queue_lease_info *info, uint32_t capacity)
{
    if (!info) return GPU_QUEUE_OK;
    if (capacity < q->lease_count) return GPU_QUEUE_REFUSED;
    if (q->service->config.job_irq_ack)
        return direct_lease_info((struct gpu_queue_context){q->generation, client}, info, capacity, qwait_ticks(0));
    memcpy(info, q->lease, q->lease_count * sizeof(*info));
    return GPU_QUEUE_OK;
}

static int direct_submit(struct gpu_queue_context c, const struct gpu_queue_job *job, uint32_t *fence)
{
    if (!job || !pvr_gpu_call) return GPU_QUEUE_REFUSED;
    struct fast_submit_call call = {.context = c, .job = *job};
    int r = direct_call_locked(FAST_SUBMIT, &call, c.client, &call.job, 1);
    if (fence && (r == GPU_QUEUE_OK || (r == GPU_QUEUE_FAULT && call.fence))) *fence = call.fence;
    return r;
}
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
int gpu_queue_nsi_counters(struct gpu_queue_context c, struct a733_nsi_counter_call *call)
{
    if (!call || !pvr_gpu_call) return GPU_QUEUE_REFUSED;
    struct fast_counters_call a = {.context = c, .call = *call};
    int r = pvr_gpu_call(FAST_COUNTERS, &a);
    *call = a.call; return r;
}
#endif
static __attribute__((noinline)) int direct_wait_until(struct pvr_compute_queue *q, struct gpu_queue_context c,
    struct gpu_queue_record *out, struct qwait w, uint32_t requested, uint32_t sequence)
{
    int queried = 0;
#ifdef SUNSTONE_GPU_FAST_TIMING
    atomic_store_explicit(&q->clients[c.client].last_wake, 0, memory_order_relaxed);
#endif
    for (;;) {
        if (atomic_load(&q->lost)) return GPU_QUEUE_FAULT;
        uint32_t target = requested ? requested :
            atomic_load_explicit(&q->clients[c.client].pending, memory_order_acquire);
        if (!target) return atomic_load(&q->lost) ? GPU_QUEUE_FAULT : GPU_QUEUE_REFUSED;
        if (target <= atomic_load_explicit(&q->fast.completed, memory_order_acquire) ||
            !atomic_load_explicit(&q->fast.enabled, memory_order_acquire) || (requested && !queried)) {
            struct fast_call call = {.context = c, .fence = requested, .sequence = sequence};
            int r = pvr_gpu_call(FAST_COLLECT, &call);
            if (r == PVR_COMPUTE_FAST_PENDING) queried = 1;
            else if (r != GPU_QUEUE_BUSY) {
                if (r == GPU_QUEUE_OK || (r == GPU_QUEUE_FAULT && call.record.sequence)) *out = call.record;
                return r;
            }
            if (r == GPU_QUEUE_BUSY) {
                r = wait_transport(c.client, w);
                if (r != GPU_QUEUE_OK) return r;
                continue;
            }
        }
        if (qwait_expired(w)) return GPU_QUEUE_TIMEOUT;
        atomic_store_explicit(&q->clients[c.client].waiter, target, memory_order_seq_cst);
        if (atomic_load(&q->lost)) { direct_wait_clear(&q->clients[c.client].waiter); return GPU_QUEUE_FAULT; }
        if (pvr_compute_fence_ready(q, c.client, target)) {
            direct_wait_clear(&q->clients[c.client].waiter); continue;
        }
        int woke = qwait_notify(w);
        if (woke <= 0) {
            direct_wait_clear(&q->clients[c.client].waiter);
            return woke < 0 ? GPU_QUEUE_FAULT : GPU_QUEUE_TIMEOUT;
        }
        const int completed_now = target <= atomic_load_explicit(&q->fast.completed, memory_order_acquire);
#ifdef SUNSTONE_GPU_FAST_TIMING
        uint64_t resumed;
        __asm__ volatile("isb\n mrs %0,cntvct_el0" : "=r"(resumed) :: "memory");
        if (completed_now)
            atomic_store_explicit(&q->clients[c.client].last_wake, resumed, memory_order_release);
#endif
        if (!completed_now || atomic_load_explicit(&q->clients[c.client].waiter, memory_order_acquire))
            direct_wait_clear(&q->clients[c.client].waiter);
    }
}
static int attached_handle(const struct pvr_compute_queue *primary, struct gpu_queue_context handle)
{
    return primary && primary->service->config.compute_heap && primary->service->config.job_irq_ack &&
        handle.generation > primary->generation;
}

static int wait_attached(struct gpu_queue_context c, struct gpu_queue_record *out, struct qwait w,
                         uint32_t serial, uint32_t sequence)
{
    if (!pvr_gpu_call) return GPU_QUEUE_REFUSED;
    struct fast_call call = {.context=c, .fence=serial, .sequence=sequence};
    for (;;) {
        call.wait = qwait_expired(w) ? WAIT_POLL : WAIT_ARM;
        const int r = pvr_gpu_call(FAST_COLLECT, &call);
        if (r != GPU_QUEUE_BUSY && r != PVR_COMPUTE_FAST_PENDING && r != PVR_COMPUTE_RECHECK) {
            if (r == GPU_QUEUE_OK || (r == GPU_QUEUE_FAULT && call.record.sequence)) *out = call.record;
            return r;
        }
        if (call.wait == WAIT_POLL) return GPU_QUEUE_TIMEOUT;
        if (r == PVR_COMPUTE_RECHECK) continue;
        if (r == GPU_QUEUE_BUSY) {
            int lock = wait_transport(c.client, w);
            if (lock != GPU_QUEUE_OK) return lock;
            continue;
        }
        const int woke = qwait_notify(w);
        if (woke > 0) continue;
        call.wait = WAIT_DISARM;
        (void)pvr_gpu_call(FAST_COLLECT, &call);
        return woke < 0 ? GPU_QUEUE_FAULT : GPU_QUEUE_TIMEOUT;
    }
}

int pvr_compute_queue_finish_attached(uint32_t ticks)
{
    struct pvr_compute_queue *q = instance;
    if (!caller(q, 0)) return GPU_QUEUE_REFUSED;
    if (atomic_load(&q->attach.phase) != PVR_COMPUTE_ATTACH_IDLE) {
        const int r = attach_collect(q, qwait_ticks(ticks));
        if (r == GPU_QUEUE_OK) atomic_store(&q->attach.phase, PVR_COMPUTE_ATTACH_IDLE);
        return r;
    }
    if (!pvr_gpu_call) return GPU_QUEUE_REFUSED;
    struct fast_call call = {.context={q->generation, 0}};
    const int r = pvr_gpu_call(FAST_ATTACHED_OWED, &call);
    if (r != GPU_QUEUE_OK || !call.fence) return r;
    struct gpu_queue_record record = {0};
    const int waited = wait_attached((struct gpu_queue_context){call.fence, 0}, &record, qwait_ticks(ticks), 0, 0);
    return waited == GPU_QUEUE_FAULT && record.sequence ? GPU_QUEUE_OK : waited;
}

/* ---- Public submit, wait, join, close, open, and recover API ---- */
int gpu_queue_submit(struct gpu_queue_context c, const struct gpu_queue_job *job)
{
    struct pvr_compute_queue *q = instance;
    /* The dispatcher checks the caller and generation for every direct submission. */
    if (q && q->service->config.job_irq_ack) return direct_submit(c, job, NULL);
    int r = context(q, c);
    if (r != GPU_QUEUE_OK) return r;
    struct pvr_compute_queue_client_view v;
    if (!pvr_compute_queue_client_view(q, c.client, &v)) return GPU_QUEUE_REFUSED;
    if (atomic_load(v.client_owed)) return GPU_QUEUE_BUSY;
    if (atomic_load(&q->close_pending) || atomic_load(&q->recovering) || q->final_close) return GPU_QUEUE_PARKED;
    int live = pvr_compute_queue_runtime_sync();
    if (live != 1) return live < 0 ? GPU_QUEUE_FAULT : GPU_QUEUE_PARKED;
    if (pvr_compute_queue_admit_job(q, c.client, job, 0, 0)) return GPU_QUEUE_REFUSED;
    unsigned idle = PVR_COMPUTE_QUEUE_IDLE;
    if (!atomic_compare_exchange_strong(v.slot_state, &idle, PVR_COMPUTE_QUEUE_RESERVED))
        return idle == PVR_COMPUTE_QUEUE_CLOSED ? GPU_QUEUE_PARKED : GPU_QUEUE_BUSY;
    if (atomic_load(&q->close_pending) || atomic_load(&q->recovering) ||
        atomic_load(&q->final_close) || atomic_load(&q->lost)) {
        unsigned reserved = PVR_COMPUTE_QUEUE_RESERVED;
        (void)atomic_compare_exchange_strong(v.slot_state, &reserved, PVR_COMPUTE_QUEUE_IDLE);
        return atomic_load(&q->lost) ? GPU_QUEUE_FAULT : GPU_QUEUE_PARKED;
    }
    if (q->priority == SS_ACCEL_LOW && atomic_exchange(&q->low_reserved, 1)) {
        atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_IDLE);
        return GPU_QUEUE_BUSY;
    }
    /* The reserved slot owns its storage until the worker posts a record. */
    void *bindings = (void *)v.slot->binding_data;
    void *args = (void *)v.slot->argument_data;
    memcpy(bindings, gpu_queue_job_bindings(job), job->bindings * sizeof(struct gpu_queue_binding));
    if (job->argument_bytes) memcpy(args, gpu_queue_job_arguments(job), job->argument_bytes);
    *v.slot = *job;
    v.slot->binding_data = bindings;
    v.slot->argument_data = args;
    atomic_store(v.not_after, job->not_after_us);
    atomic_store(v.client_owed, 1); atomic_store(v.slot_state, PVR_COMPUTE_QUEUE_SUBMITTED);
    if (!atomic_exchange(&q->wake, 1)) {
        os_owner_priority_check(q->service->worker_priority);
        const struct pvr_gpu_service_message wake = {.client = PVR_GPU_SERVICE_NO_CLIENT, .ticket = PVR_GPU_SERVICE_QUEUE_WAKE};
        configASSERT(xQueueSend(q->service->requests, &wake, 0) == pdTRUE);
#ifdef SUNSTONE_A733_OS
        xTaskNotifyGive(q->service->worker);
#endif
    }
    return GPU_QUEUE_OK;
}
int gpu_queue_submit_fence(struct gpu_queue_context c, const struct gpu_queue_job *job, struct gpu_queue_fence *out)
{
    if (!out) return GPU_QUEUE_REFUSED;
    *out = (struct gpu_queue_fence){0};
    uint32_t serial = 0;
    int r = direct_submit(c, job, &serial);
    if (serial) *out = (struct gpu_queue_fence){c, serial, job->sequence};
    return r;
}
int gpu_queue_submit_probe(struct gpu_queue_context c, const struct gpu_queue_job *job,
    struct gpu_queue_fence *out, struct gpu_queue_dispatch_probe *probe)
{
#ifdef SUNSTONE_GPU_FAST_TIMING
    if (job && out && probe && pvr_gpu_call) {
        struct fast_probe_call call = {.context = c, .job = *job};
        int r = direct_call_locked(FAST_SUBMIT_PROBE, &call, c.client, &call.job, 1);
        *out = call.serial ? (struct gpu_queue_fence){c, call.serial, job->sequence} : (struct gpu_queue_fence){0};
        *probe = call.probe;
        return r;
    }
#else
    (void)c; (void)job; (void)out; (void)probe;
#endif
    return GPU_QUEUE_REFUSED;
}
int gpu_queue_submit_batch(struct gpu_queue_context c, const struct gpu_queue_job *jobs, uint32_t count,
    struct gpu_queue_fence *out, uint32_t *accepted)
{
    if (!accepted) return GPU_QUEUE_REFUSED;
    *accepted = 0;
    if (!pvr_gpu_call || !jobs || !out || !count) return GPU_QUEUE_REFUSED;
    struct fast_batch_call call = {.context = c, .jobs = jobs, .fences = out, .count = count};
    int r = direct_call_locked(FAST_BATCH, &call, c.client, jobs, count);
    *accepted = call.accepted;
    return r;
}
static int gpu_queue_wait_fence_run(struct gpu_queue_fence fence, struct gpu_queue_record *out, struct qwait w)
{
    struct pvr_compute_queue *q = instance;
    if (!out || !fence.serial || !fence.sequence) return GPU_QUEUE_REFUSED;
    if (attached_handle(q, fence.context))
        return wait_attached(fence.context, out, w, fence.serial, fence.sequence);
    if (!caller(q, fence.context.client) ||
        fence.context.generation != q->generation || !q->service->config.job_irq_ack) return GPU_QUEUE_REFUSED;
    return direct_wait_until(q, fence.context, out, w, fence.serial, fence.sequence);
}
int gpu_queue_wait_fence(struct gpu_queue_fence fence, struct gpu_queue_record *out, uint32_t ticks)
{ return gpu_queue_wait_fence_run(fence, out, qwait_ticks(ticks)); }
int gpu_queue_wait_fence_until(struct gpu_queue_fence fence, struct gpu_queue_record *out, uint64_t until_us)
{ return gpu_queue_wait_fence_run(fence, out, qwait_absolute(until_us)); }
uint64_t gpu_queue_last_irq_counter(struct gpu_queue_context c)
{
#ifdef SUNSTONE_GPU_FAST_TIMING
    struct pvr_compute_queue *q = instance;
    return caller(q, c.client) && c.generation == q->generation ?
        atomic_load_explicit(&q->clients[c.client].last_irq, memory_order_acquire) : 0;
#else
    (void)c; return 0;
#endif
}
uint64_t gpu_queue_last_wake_counter(struct gpu_queue_context c)
{
#ifdef SUNSTONE_GPU_FAST_TIMING
    struct pvr_compute_queue *q = instance;
    return caller(q, c.client) && c.generation == q->generation ?
        atomic_load_explicit(&q->clients[c.client].last_wake, memory_order_acquire) : 0;
#else
    (void)c; return 0;
#endif
}
static int gpu_queue_wait_run(struct gpu_queue_context c, struct gpu_queue_record *out, struct qwait w)
{
    struct pvr_compute_queue *q = instance;
    if (out && attached_handle(q, c)) return wait_attached(c, out, w, 0, 0);
    if (!caller(q, c.client) || !out || c.generation != q->generation) return GPU_QUEUE_REFUSED;
    if (q->service->config.job_irq_ack) return direct_wait_until(q, c, out, w, 0, 0);
    struct pvr_compute_queue_client_view v;
    if (!pvr_compute_queue_client_view(q, c.client, &v)) return GPU_QUEUE_REFUSED;
    if (!atomic_load(v.client_owed)) return atomic_load(&q->lost) ? GPU_QUEUE_FAULT : GPU_QUEUE_REFUSED;
    struct gpu_queue_record record;
    int r = qwait_record(q, v.completions, w, &record);
    if (r != GPU_QUEUE_OK) return r;
    SS_LATENCY_GPU_RECEIVED(c.client);
    atomic_store(v.client_owed, 0);
    if (q->priority == SS_ACCEL_LOW) atomic_store(&q->low_reserved, 0);
    *out = record;
    qwait_notify_clients(q);
    return record.result;
}
int gpu_queue_wait(struct gpu_queue_context c, struct gpu_queue_record *out, uint32_t ticks)
{ return gpu_queue_wait_run(c, out, qwait_ticks(ticks)); }
int gpu_queue_wait_until(struct gpu_queue_context c, struct gpu_queue_record *out, uint64_t until_us)
{ return gpu_queue_wait_run(c, out, qwait_absolute(until_us)); }
int gpu_queue_context_join_sized(struct gpu_queue_context *out, struct gpu_queue_lease_info *info,
    uint32_t capacity)
{
    struct pvr_compute_queue *q = instance;
    if (!q || !out || !info || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) return GPU_QUEUE_REFUSED;
    const TaskHandle_t task = xTaskGetCurrentTaskHandle();
    unsigned client = 1;
    while (client < q->client_count && q->clients[client].task != task) ++client;
    if (client >= q->client_count) return GPU_QUEUE_REFUSED;
    if (atomic_load(&q->lost)) return GPU_QUEUE_FAULT;
    if (atomic_load(&q->create_done) != 1) return GPU_QUEUE_BUSY;
    if (capacity < q->lease_count) return GPU_QUEUE_REFUSED;
    int r = pvr_compute_queue_copy_lease_info(q, client, info, capacity);
    if (r == GPU_QUEUE_OK) *out = (struct gpu_queue_context){q->generation, client};
    return r;
}
int gpu_queue_context_join(struct gpu_queue_context *out, struct gpu_queue_lease_info *info)
{
    return gpu_queue_context_join_sized(out, info, GPU_QUEUE_INLINE_LEASES);
}
static int lifetime_run(struct gpu_queue_context c, struct qwait w, unsigned operation)
{
    struct pvr_compute_queue *q = instance;
    if (!caller(q, 0) || c.client || c.generation != q->generation || atomic_load(&q->create_done) != 1)
        return GPU_QUEUE_REFUSED;
    if (atomic_load(&q->lost)) return GPU_QUEUE_FAULT;
    if (atomic_load(&q->final_close)) return GPU_QUEUE_PARKED;
    /* Only the primary map survives a firmware stop. Give the owner a
     * chance to finish and destroy its other contexts before sealing it. */
    if (operation == PVR_GPU_SERVICE_CLOSE &&
        (atomic_load(&q->attach.phase) != PVR_COMPUTE_ATTACH_IDLE || pvr_compute_queue_next(q)))
        return GPU_QUEUE_BUSY;
    unsigned transition = atomic_load(&q->close_pending);
    if (transition && (transition & 255u) != operation + 1) return GPU_QUEUE_BUSY;
    atomic_store(&q->close_pending, transition ? transition : operation + 1);
    if (operation == PVR_GPU_SERVICE_CLOSE) {
        while (atomic_load(&q->clients[0].client_owed)) {
            struct gpu_queue_record record;
            int r = gpu_queue_wait_run(c, &record, w);
            if (r == GPU_QUEUE_EXPIRED) continue;
            if (r == GPU_QUEUE_FAULT) atomic_store(&q->close_pending, 0);
            if (r != GPU_QUEUE_OK) return r;
        }
        if (!pvr_compute_queue_clients_idle(q)) return GPU_QUEUE_BUSY;
    }
    for (;;) {
        struct pvr_gpu_service_reply reply;
        if (!q->close_ticket) {
            unsigned request = (transition & 256u) ? PVR_GPU_SERVICE_STATUS :
                (transition & 512u) ? operation : PVR_GPU_SERVICE_STATUS;
            if (!send(q, request, &q->close_ticket)) return GPU_QUEUE_BUSY;
            transition = operation + 1 + (request == operation ? 256u : (transition & 256u) ? 256u : 512u);
            atomic_store(&q->close_pending, transition);
        }
        int r = qwait_reply(q, &q->close_ticket, w, &reply);
        if (r != GPU_QUEUE_OK) return r;
        if (reply.result != PVR_GPU_SERVICE_OK) {
            atomic_store(&q->close_pending, 0);
            return reply.result == PVR_GPU_SERVICE_FAULT ? GPU_QUEUE_FAULT :
                reply.result == PVR_GPU_SERVICE_BUSY ? GPU_QUEUE_BUSY : GPU_QUEUE_REFUSED;
        }
        unsigned desired = operation == PVR_GPU_SERVICE_CLOSE ? PVR_GPU_SERVICE_STOPPED : PVR_GPU_SERVICE_READY;
        if (reply.phase == desired) {
            atomic_store(&q->close_pending, 0);
            if (operation == PVR_GPU_SERVICE_CLOSE) pvr_compute_queue_runtime_closed();
            else pvr_compute_queue_runtime_opened(svc_epoch(q));
            return GPU_QUEUE_OK;
        }
        transition = atomic_load(&q->close_pending);
#ifdef SUNSTONE_A733_OS
        if (!(transition & 256u)) continue;
        for (;;) {
            uint64_t seq = qwait_seq(q);
            unsigned phase = pvr_gpu_service_event_phase(q->service);
            if (phase == desired || phase == PVR_GPU_SERVICE_FAILED) break;
            r = qwait_step(q, seq, w);
            if (r != GPU_QUEUE_OK) return r;
        }
#else
        r = qwait_step(q, 0, w);
        if (r != GPU_QUEUE_OK) return r;
#endif
    }
}
int pvr_compute_queue_finish_lifetime(uint64_t until_us)
{
    struct pvr_compute_queue *q = instance;
    if (!caller(q, 0)) return GPU_QUEUE_REFUSED;
    unsigned pending = atomic_load(&q->close_pending) & 255u;
    if (!pending) return GPU_QUEUE_OK;
    return lifetime_run((struct gpu_queue_context){q->generation, 0}, qwait_absolute(until_us), pending - 1);
}
#ifdef SUNSTONE_A733_OS
static __attribute__((noinline)) int lifetime_until(struct gpu_queue_context c, uint64_t until, unsigned operation)
{ return lifetime_run(c, (struct qwait){until}, operation); }
int gpu_queue_close(struct gpu_queue_context c, uint32_t ticks)
{ return lifetime_until(c, qwait_ticks(ticks).until, PVR_GPU_SERVICE_CLOSE); }
int gpu_queue_open(struct gpu_queue_context c, uint32_t ticks)
{ return lifetime_until(c, qwait_ticks(ticks).until, PVR_GPU_SERVICE_OPEN); }
#else
int gpu_queue_close(struct gpu_queue_context c, uint32_t ticks)
{ return lifetime_run(c, qwait_ticks(ticks), PVR_GPU_SERVICE_CLOSE); }
int gpu_queue_open(struct gpu_queue_context c, uint32_t ticks)
{ return lifetime_run(c, qwait_ticks(ticks), PVR_GPU_SERVICE_OPEN); }
#endif
int gpu_queue_recover(struct gpu_queue_context c, uint32_t ticks)
{
    struct pvr_compute_queue *q = instance;
    if (!caller(q, 0) || c.client || c.generation != q->generation || atomic_load(&q->create_done) != 1)
        return GPU_QUEUE_REFUSED;
    struct qwait w = qwait_ticks(ticks);
    if (q->close_ticket) {
        struct pvr_gpu_service_reply reply;
        int r = qwait_reply(q, &q->close_ticket, w, &reply);
        if (r != GPU_QUEUE_OK) return r;
    }
    atomic_store(&q->close_pending, 0);
    for (;;) {
        uint64_t seq = qwait_seq(q);
        if (!atomic_load(&q->recovering))
            return atomic_load(&q->lost) ? GPU_QUEUE_FAULT : lifetime_run(c, w, PVR_GPU_SERVICE_OPEN);
        int r = qwait_step(q, seq, w);
        if (r != GPU_QUEUE_OK) return r;
    }
}
