/* OS GPU device ownership, thermal transitions and returning-image proof.
 * Application programs and data leases enter through gpu_queue.h. */
#include "sunstone_stack_callbacks.h"
#include "sunstone_accel_obs.h"
#include "os.h"
#include "sunstone_task_capacity.h"
#include "sunstone_crumb.h"


#include "../board/application.h"
#include "a733_fault.h"
#include "a733_gpu_backend.h"
#include "a733_gpu_queue.h"
#include "device-memory.h"
struct umem *os_large_umem(void);
#ifdef SUNSTONE_GPU_RENDER
#include "a733_gpu_render.h"
#include "sunstone_gpu_vulkan.h"
#ifdef SUNSTONE_GPU_VULKAN
#include "a733_gpu_vulkan.h"
#endif
#endif
#include "owner-memory.h"
#include "application.h"
#include "irq_table.h"
#include "a733_smp_placement.h"
#include "gpu-runtime.h"
#include "a733_gpu_platform_native.h"
#include "pvr_gpu_service.h"
#include "boot.h"
#include "cpu-return.h"
#include "quiesce.h"
#include <string.h>
#ifdef SUNSTONE_A733_OS_GPU_RECOVERY_TEST
__attribute__((used,retain)) const uint32_t os_gpu_recovery_test_configuration[5]={
    UINT32_C(0x31545247),1,20,1,200000};
#endif
#include "perf.h"
__attribute__((used,retain)) const uint32_t os_gpu_performance_configuration[5]={
    1,A733_GPU_CORE_HZ,A733_GPU_SUPPLY_UV,A733_GPU_LOW_HZ,A733_GPU_LOW_UV};

extern const unsigned char gpu_firmware[], gpu_firmware_end[];
struct gpu_wait {
    uint64_t end, last;
};

static struct {
    struct a733_gpu_platform_native native;
    struct a733_gpu_platform power;
    struct device_memory_pool firmware_wb, firmware_nc;
    struct a733_gpu_reserved firmware;
    struct a733_gpu_queue session;
#ifdef SUNSTONE_GPU_RENDER
    struct a733_gpu_render render;
#else
    struct pvr_fw_heap compute_heap;
#endif
    struct a733_gpu_backend backend;
    struct pvr_gpu_service service;
    struct pvr_compute_queue *component;
    /* Set once in start; read by the application after the scheduler starts. */
    unsigned started;
    /* Written only by a refused pre-scheduler constructor, never by runtime. The returning lifetime reads them. */
    unsigned constructor_refusal, constructor_worker_suspended;
    /* Application task lifecycle; job admission belongs to the queue. */
    atomic_uint opened, parked, failed, retired, manual_closed;
    atomic_uint waiting;
    uint64_t epoch;
    /* Caller ownership survives timeout, including a late reply already
     * consumed by the service API. Only the application task mutates these. */
    uint64_t accepted_ticket;

    /* Thermal-task private action state, independent of application fields. */
    struct {uint64_t ticket,end,outer,last;unsigned action;} performance;
} gpu;
SS_LINKED_TASKS(gpu_service, gpu.service.worker_state);
static enum os_quiesce_result gpu_quiesce_step(struct os_quiesce *);
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
void os_nsi_counters_quiesce(void);   /* drivers/dram/a733_nsi_counters_guard.c */
#endif
static struct os_quiesce gpu_quiesce={.owner=OS_QUIESCE_GPU,
    .order=OS_QUIESCE_QUEUES,.step=gpu_quiesce_step};

/* A GPU loss recorded by the previous boot's supervisor exit
 * (board_resident_stop_detail): OPEN stays refused for this boot, which
 * clears the slots, so the boot after it opens the GPU again. */
static int previous_gpu_loss(void)
{
    const struct a733_fault_report *r = &a733_fault_previous;
    if ((uint32_t)r->header != A733_FAULT_REPORT_MAGIC) return 0;
    for (unsigned core = 0; core < A733_FAULT_CORES; ++core) {
        const struct a733_fault_record *slot = &r->slot[core];
        if (((r->header >> (32 + core)) & 1) && (slot->info & 0xff) == A733_FAULT_KIND_EXIT &&
            slot->status == 5 && slot->detail == OS_STOP_DETAIL_GPU_LOSS) return 1;
    }
    return 0;
}
static int session_owners_distinct(void)
{
    const struct os_session *os = os_session_admitted();
    if (!os) return 0;
    const struct a733_board_session *s = &board.session;
    const uint64_t owners[] = {s->pmic_owner, s->usb0_owner, s->typec_owner, s->usb2_owner, s->latch_owner,
                               s->latch_m_owner, os->thermal_owner,
                               os->npu.owner,
                               os->cpu_clock.owner,
    };
    for (unsigned i = 0; i < sizeof(owners) / sizeof(*owners); ++i)
        if (owners[i] == OS_GPU_FIRMWARE_OWNER || owners[i] == OS_GPU_SESSION_OWNER) return 0;
    if (os->npu.pck_client == OS_GPU_CLIENT) return 0;
    return s->pck_client != OS_GPU_CLIENT;
}

static int return_park(void *context,uint64_t deadline);
static void power_changed(void *unused)
{(void)unused;if(gpu.service.worker)xTaskNotifyGive(gpu.service.worker);}
/* Admission can allocate these before the GPU constructor runs. The device
 * state above stays zero until construction for the untouched-return proof. */
static void *client_table;
static size_t client_table_bytes;
static struct pvr_compute_queue_client *submitter_table;
/* Called while the application space is being built. Its EL0 callers write
 * their tickets and FreeRTOS queue storage directly. Keep the table in the
 * kernel's ownership and grant the application's space read/write access. */
void os_gpu_client_memory(void)
{
    if (!(os_session_devices() & SS_DEVICE_GPU)) return;
    os_application_gpu_peer_memory();
    const unsigned submitters = 1 + os_application_gpu_peer_count();
    /* The thermal owner holds service tickets but submits no compute jobs. */
    client_table_bytes = PVR_GPU_SERVICE_TABLE_BYTES(submitters + 1);
    const size_t align = _Alignof(struct pvr_compute_queue_client);
    const size_t offset = (client_table_bytes + align - 1) & ~(align - 1);
    client_table = os_owner_memory(offset + submitters * sizeof(*submitter_table), 0, OS_MEMORY_EL0_WRITE);
    if (client_table) submitter_table = (void *)((unsigned char *)client_table + offset);
}
static int service_init(unsigned core)
{
    /* The OS publishes jobs through compute_queue. The legacy compute and
     * graphics owners are the only installers of a reserved job's admission. */
    if (gpu.firmware.config.compute || gpu.firmware.config.graphics) return 0;
    SS_STACK_TARGET(pvr_compute_job_config.admit, 0);
    /* Every lifetime: the application's finish retires the GPU before any stop's QUEUES class completes. */
    gpu.firmware.config.park=SS_STACK_BIND(pvr_gpu_service_config.park, return_park);
    if (!pvr_gpu_service_init(&gpu.service, &gpu.firmware.config, OS_GPU_PRIORITY, (UBaseType_t)1 << core,
                              client_table, client_table_bytes)) return 0;
    /* Admission precedes the scheduler, so no provider callback can race
     * this one-time consumer binding. Row replies publish before notifying. */
    gpu.power.power.row.wake=SS_STACK_BIND(a733_power_domain_row.wake, power_changed);
    gpu.power.power.row.wake_context=NULL;
    return 1;
}
static int start_refused(unsigned reason)
{
    if (gpu.service.worker) {
        vTaskSuspend(gpu.service.worker);
        gpu.constructor_worker_suspended=1;
    }
    gpu.component=NULL;
    gpu.constructor_refusal=reason;
    return 1;
}
static TaskHandle_t os_gpu_client_task;
static uint64_t recovery_limit(void *unused)
{
    (void)unused;
    if (!board_live(NULL)) return 0;
    uint64_t end=atomic_load_explicit(&board.live_until,memory_order_acquire);
    if (board.session.deadline_us<end) end=board.session.deadline_us;
    if (os_returning()) {
        const uint64_t cutoff=os_cpu_return_cutoff()/24;
        if (cutoff<end) end=cutoff;
    }
    return end>10000 ? end-10000 : 0;
}
static int gpu_start_body(unsigned core);
int os_gpu_queue_start(unsigned core)
{
    SS_STACK_TARGET(os_quiesce.step, gpu_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&gpu_quiesce))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_GPU_CONSTRUCT, (uint32_t)(core));
    int r = gpu_start_body(core);
    sunstone_crumb(SUNSTONE_CRUMB_GPU_CONSTRUCTED, (uint32_t)(gpu.started));
    return r;
}
static int gpu_start_body(unsigned core)
{
    if (core >= configNUMBER_OF_CORES || gpu.started || !os_gpu_client_task ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    if(os_returning()&&gpu.constructor_refusal)return 0;
    /* Each refusal below leaves OPEN refused and the boot on the CPU; pages
     * acquired before it stay retained. */
    struct a733_pmic_lifetime lifetime;
    static const struct a733_gpu_backend_external external = {
        .revoked=&board.fatal,.live=board_live,.recovery_limit=recovery_limit};
    SS_STACK_TABLE(a733_gpu_backend_external.live, external, live);
    SS_STACK_TABLE(a733_gpu_backend_external.recovery_limit, external, recovery_limit);
    SS_STACK_TABLE(a733_gpu_backend_external.isolate, external, isolate);
    SS_STACK_TABLE(a733_gpu_backend_external.event, external, event);
    if(previous_gpu_loss())return start_refused(1);
    if(!session_owners_distinct())return start_refused(2);
    if(!a733_gpu_platform_native_init(&gpu.native,&providers.shared.locks.callbacks))return start_refused(4);
    if(!a733_gpu_platform_init(&gpu.power,&providers.shared.gpu,OS_GPU_CLIENT,&gpu.native.operations,&gpu.native))return start_refused(5);
    if(a733_pmic_identity(&providers.shared.pmic,&lifetime)!=A733_PMIC_READY)return start_refused(6);
    if(!a733_gpu_platform_bind_pmic(&gpu.power,&providers.shared.gpu_native,&providers.shared.pmic,&lifetime,
                                  OS_GPU_FIRMWARE_OWNER))return start_refused(7);
    /* The performance-mode service is the grant's: its boot mode picks the start rate; without it the GPU keeps its
     * performance hooks unbound (config.performance_begin stays null). */
    if(os_perf_enabled()&&!a733_gpu_platform_performance_enable(&gpu.power,
        os_perf_boot_mode()==A733_PERF_LOW ? A733_GPU_LOW_HZ : A733_GPU_CORE_HZ))return start_refused(8);
    /* The firmware takes one lease per memory type. The primary context
     * takes one NC lease. WB payloads and tables, and additional raw
     * contexts, allocate from the ledger as declared. */
    const uint64_t physical_limit = UINT64_C(1) << 32; /* Qualified firmware backing width. */
    if (!os_device_pool_init(&gpu.firmware_wb, A733_GPU_RESERVED_WB_BYTES, 1,
                             DEVICE_MEMORY_WRITE_BACK, physical_limit) ||
        !os_device_pool_init(&gpu.firmware_nc,
                             A733_GPU_RESERVED_NC_BYTES + a733_gpu_queue_uncached_bytes(), 2,
                             DEVICE_MEMORY_NON_CACHEABLE, physical_limit) ||
        !a733_gpu_reserved_prepare_pools(&gpu.firmware, OS_GPU_FIRMWARE_OWNER, gpu_firmware,
            (size_t)(gpu_firmware_end - gpu_firmware), 400000000, &gpu.firmware_wb, &gpu.firmware_nc))
        return start_refused(9);
    gpu.session.ledger = os_large_umem();
    if (!gpu.session.ledger) return start_refused(10);
    if(!(gpu.component=a733_gpu_queue_prepare(&gpu.session,&gpu.firmware,&gpu.service,OS_GPU_SESSION_OWNER,
                                            SS_STACK_BIND(a733_gpu_queue.lease_of, os_large_gpu_lease),
                                            SS_STACK_BIND(a733_gpu_queue.lease_drop, os_large_gpu_lease_drop))))return start_refused(10);
#ifdef SUNSTONE_GPU_RENDER
    if(!a733_gpu_render_prepare(&gpu.render,&gpu.firmware,&gpu.service,gpu.component,OS_GPU_SESSION_OWNER,gpu.session.ledger))
        return start_refused(15);
    gpu.firmware.config.compute_heap = &gpu.render.heap;
#else
    if (!pvr_fw_heap_init(&gpu.compute_heap, gpu.session.ledger, &gpu.firmware.memory.firmware[2]))
        return start_refused(10);
    gpu.firmware.config.compute_heap = &gpu.compute_heap;
#endif
    /* OS contexts manage free lists through their own ledger objects. The
     * standalone graphics allocator supplies the backend's legacy callbacks. */
    SS_STACK_TARGET(a733_gpu_backend.free_list_ops.allocate, 0);
    SS_STACK_TARGET(a733_gpu_backend.free_list_ops.publish_page, 0);
    SS_STACK_TARGET(a733_gpu_backend.free_list_ops.read, 0);
    SS_STACK_TARGET(a733_gpu_backend.free_list_ops.write, 0);
    SS_STACK_TARGET(a733_gpu_backend.free_list_ops.publish, 0);
    SS_STACK_TARGET(a733_gpu_backend.free_list_ops.recover_targets, 0);
    if(!a733_gpu_backend_bind(&gpu.backend,&gpu.service,&gpu.firmware.config,&gpu.firmware.memory,&gpu.power,
                             &external))return start_refused(11);
    if(!service_init(core))return start_refused(12);
#ifdef SUNSTONE_GPU_TIMING
    gpu_queue_timing_bind(gpu.component);
#endif
    if(!pvr_gpu_service_bind(&gpu.service,0,os_gpu_client_task))return start_refused(13);
    if(!pvr_gpu_service_bind(&gpu.service,1,os_thermal_task_handle()))return start_refused(14);
    if(!pvr_compute_queue_client_bind(gpu.component,submitter_table,1+os_application_gpu_peer_count()))return start_refused(3);
    if(!os_application_gpu_share_bind(gpu.component))return start_refused(3);
    gpu.started = 1;
    return 1;
}

static int runtime_fault(int result)
{
    /* Admission closes while another caller may still await a reply. The
     * worker reports actual device faults; a refused late call is cancellation. */
    if(os_quiesce_requested(&gpu_quiesce))return result;
    gpu.failed = (unsigned)-result;
    (void)os_quiesce_fault(&gpu_quiesce,SUNSTONE_CRUMB_FAIL_SITE(GPU),(uint32_t)result,SUNSTONE_CRUMB_HERE());
    return result;
}
static int runtime_window(struct gpu_wait *wait, uint64_t budget)
{
    if (!board_live(NULL)) return runtime_fault(OS_GPU_CALL_LOST);
    uint64_t limit = atomic_load_explicit(&board.live_until, memory_order_acquire);
    if (board.session.deadline_us < limit) limit = board.session.deadline_us;
    const uint64_t now = a733_smp_counter() / 24;
    if (limit <= 10000 || now >= limit - 10000) return runtime_fault(OS_GPU_CALL_TIMEOUT);
    limit -= 10000;
    /* Subtract before adding so an invalid lifetime cannot wrap the deadline. */
    uint64_t span = limit - now < budget ? limit - now : budget;
    *wait = (struct gpu_wait){.end = now + span, .last = now};
    return 1;
}
static int runtime_live(struct gpu_wait *wait)
{
    if (!board_live(NULL)) return runtime_fault(OS_GPU_CALL_LOST);
    const uint64_t now = a733_smp_counter() / 24;
    if (now < wait->last) return runtime_fault(OS_GPU_CALL_LOST);
    if (now >= wait->end)
        return runtime_fault(OS_GPU_CALL_TIMEOUT);
    wait->last = now;
    return 1;
}
static int runtime_observe(struct gpu_wait *wait)
{return runtime_live(wait);}
static int runtime_event(struct gpu_wait *wait,uint64_t sequence)
{
    if(runtime_live(wait)!=1)return 0;
    if(pvr_gpu_service_wait_event(&gpu.service,sequence,wait->end)==SUNSTONE_DEADLINE_ERROR){
        (void)runtime_fault(OS_GPU_CALL_LOST);return 0;
    }
    return 1;
}
static int runtime_phase(struct gpu_wait *wait,unsigned phase)
{
    for(;;){
        uint64_t sequence=pvr_gpu_service_event_sequence(&gpu.service);
        unsigned observed=pvr_gpu_service_event_phase(&gpu.service);
        if(observed==phase)return runtime_live(wait);
        if(observed==PVR_GPU_SERVICE_FAILED || !runtime_event(wait,sequence))return 0;
    }
}
static int runtime_request(enum pvr_gpu_service_operation operation, struct gpu_wait *wait,
                           struct pvr_gpu_service_reply *reply)
{
    for(;;){
        int status=runtime_live(wait);
        if(status!=1)return status;
        const struct pvr_gpu_service_request request={operation,
            operation==PVR_GPU_SERVICE_STATUS?0:wait->end-wait->last};
        uint64_t ticket;
        if(!pvr_gpu_service_send_epoch(&gpu.service,gpu.epoch,&request,0,&ticket))return 0;
        gpu.accepted_ticket=ticket;
        for(;;){
            uint64_t sequence=pvr_gpu_service_event_sequence(&gpu.service);
            int received=pvr_gpu_service_collect(&gpu.service,ticket,reply,0);
            status=runtime_live(wait);if(status!=1)return status;
            if(received)break;
            if(!runtime_event(wait,sequence))return 0;
        }
        if(operation!=PVR_GPU_SERVICE_CLOSE || reply->result!=PVR_GPU_SERVICE_BUSY)
            return reply->result==PVR_GPU_SERVICE_OK?1:runtime_fault(OS_GPU_CALL_LOST);
        struct pvr_compute_queue *q=gpu.component;
        atomic_store_explicit(&q->lifecycle_waiting,1,memory_order_release);
        uint64_t sequence=pvr_gpu_service_event_sequence(&gpu.service);
        /* An unlock or drain may precede this snapshot. Recheck its
         * authoritative predicates before arming a new wait. */
        int ready=pvr_gpu_service_close_ready(&gpu.service);
        int woke=ready || runtime_event(wait,sequence);
        atomic_store_explicit(&q->lifecycle_waiting,0,memory_order_release);
        if(!woke)return 0;
    }
}
/* Context creation owns the first OPEN; the runtime owns healthy reopens. */
void pvr_compute_queue_runtime_opened(uint64_t epoch)
{ gpu.epoch=epoch;gpu.opened=1;gpu.parked=0;gpu.manual_closed=0; }
void pvr_compute_queue_runtime_closed(void)
{ gpu.opened=0;gpu.parked=1;gpu.manual_closed=1; }
static int runtime_open(enum pvr_gpu_service_operation operation, uint64_t limit)
{
    struct gpu_wait wait;struct pvr_gpu_service_reply reply;
    if(gpu.failed||gpu.retired||runtime_window(&wait,OS_GPU_OPEN_US)!=1)return 0;
    if (limit < wait.end) wait.end = limit;
    if(runtime_request(operation,&wait,&reply)!=1)return 0;
    uint64_t epoch=reply.epoch;
    if(reply.phase!=PVR_GPU_SERVICE_READY &&
       (runtime_phase(&wait,PVR_GPU_SERVICE_READY)!=1 ||
        runtime_request(PVR_GPU_SERVICE_STATUS,&wait,&reply)!=1))return 0;
    if(epoch!=gpu.epoch+1||reply.epoch!=epoch)return 0;
    pvr_compute_queue_runtime_opened(epoch);return 1;
}
static int runtime_reopen(void)
{
    return gpu.parked && runtime_open(PVR_GPU_SERVICE_OPEN, UINT64_MAX);
}
#ifdef SUNSTONE_GPU_RENDER
/* The same session and return bounds used by recovery apply to live requests. */
uint64_t os_gpu_vulkan_deadline(void)
{
    if (!gpu.started || gpu.failed || gpu.retired || os_quiesce_requested(&gpu_quiesce) ||
        xTaskGetCurrentTaskHandle() != os_gpu_client_task) return 0;
    const uint64_t end = recovery_limit(NULL);
    return a733_smp_counter() / 24 < end ? end : 0;
}
int os_gpu_vulkan_open(void)
{
    if (!gpu.started || !gpu.component || gpu.manual_closed ||
        xTaskGetCurrentTaskHandle() != os_gpu_client_task) return SS_GPU_VK_REFUSED;
    const uint64_t end = os_gpu_vulkan_deadline();
    if (!end) return SS_GPU_VK_LOST;
    if (os_thermal_throttled()) return SS_GPU_VK_PENDING;
    if (!gpu.opened) {
        if (atomic_load(&gpu.component->create_pending) && !atomic_load(&gpu.component->create_done))
            return SS_GPU_VK_PENDING;
        if (!runtime_open(gpu.parked ? PVR_GPU_SERVICE_OPEN : PVR_GPU_SERVICE_RENDER_OPEN, end))
            return SS_GPU_VK_LOST;
    }
    if (pvr_gpu_service_event_phase(&gpu.service) != PVR_GPU_SERVICE_READY ||
        atomic_load(&gpu.component->recovering)) return SS_GPU_VK_LOST;
    uint64_t epoch = pvr_gpu_service_epoch(&gpu.service);
    if (epoch != gpu.epoch) pvr_compute_queue_runtime_opened(epoch);
    return os_thermal_throttled() ? SS_GPU_VK_PENDING : SS_GPU_VK_OK;
}
#ifdef SUNSTONE_GPU_VULKAN
static int graphics_temperature_ready(void)
{
    return !os_thermal_throttled() || !os_gpu_vulkan_deadline();
}
int os_gpu_vulkan_admit(void)
{
    for (;;) {
        uint64_t seq = pvr_gpu_service_event_sequence(&gpu.service);
        int rc = os_gpu_vulkan_open();
        if (rc != SS_GPU_VK_PENDING) return rc;
        uint64_t end = os_gpu_vulkan_deadline();
        if (!end) return SS_GPU_VK_LOST;
        if (os_thermal_throttled()) {
            /* A thermal transition wakes the main application task. */
            if (os_application_wait_unless(end, graphics_temperature_ready) == SUNSTONE_DEADLINE_ERROR)
                return SS_GPU_VK_LOST;
        } else if (atomic_load(&gpu.component->create_pending) && !atomic_load(&gpu.component->create_done)) {
            if (pvr_gpu_service_wait_event(&gpu.service, seq, end) == SUNSTONE_DEADLINE_ERROR) return SS_GPU_VK_LOST;
        }
    }
}
#endif
#endif
static int runtime_close(void)
{
    struct gpu_wait wait;
    struct pvr_gpu_service_reply reply;
    if (!gpu.opened || runtime_window(&wait,OS_GPU_OPEN_US)!=1) return 0;
    for(;;){
        uint64_t sequence=pvr_gpu_service_event_sequence(&gpu.service);
        if(pvr_compute_queue_clients_idle(gpu.component))break;
        if(atomic_load(&gpu.component->lost) || !runtime_event(&wait,sequence))return 0;
    }
    if (runtime_request(PVR_GPU_SERVICE_CLOSE,&wait,&reply)!=1) return 0;
    if(reply.phase!=PVR_GPU_SERVICE_STOPPED &&
       (runtime_phase(&wait,PVR_GPU_SERVICE_STOPPED)!=1 ||
        runtime_request(PVR_GPU_SERVICE_STATUS,&wait,&reply)!=1))return 0;
    if (reply.epoch != gpu.epoch) return 0;
    gpu.opened = 0; gpu.parked = 1;
    return 1;
}
static int gpu_thermal_body(void);
int os_gpu_queue_thermal(void)
{
    sunstone_crumb(SUNSTONE_CRUMB_GPU_THERMAL, (uint32_t)(0xffff));
    int r = gpu_thermal_body();
    sunstone_crumb(SUNSTONE_CRUMB_GPU_THERMAL, (uint32_t)(r));
    return r;
}
static int gpu_thermal_body(void)
{
    if (!gpu.started || gpu.failed || xTaskGetCurrentTaskHandle() != os_gpu_client_task) return -1;
    if (gpu.retired) return 0;
    if (!board_live(NULL)) return runtime_fault(-1);
    int throttled = os_thermal_throttled();
    if ((!throttled && gpu.opened) || (throttled && gpu.parked)) return !throttled;
    atomic_store(&gpu.waiting,1);
    int ok = throttled ? runtime_close() : gpu.parked && runtime_reopen() == 1;
    /* At most OPEN then CLOSE: a changed thermal level never admits a job
     * during the reopen. CRITICAL is permanent board revocation. */
    if (ok && !throttled && os_thermal_throttled()) {
        throttled = 1;
        ok = runtime_close();
    }
    if (!ok || !board_live(NULL)) return runtime_fault(-1);
    atomic_store(&gpu.waiting,0);
    return !throttled;
}
static int gpu_retire_body(void);
int os_gpu_queue_retire(void)
{
    sunstone_crumb(SUNSTONE_CRUMB_GPU_RETIRE, (uint32_t)(0));
    int r = gpu_retire_body();
    sunstone_crumb(SUNSTONE_CRUMB_GPU_RETIRED, (uint32_t)(r));
    return r;
}
int os_gpu_queue_quiesce(void)
{
    if (!board_live(NULL)) return 0;
    if (!os_gpu_client_task) {
        const unsigned char *bytes=(const unsigned char *)&gpu;
        if (xTaskGetCurrentTaskHandle()!=os_application_main_task()) return 0;
        for (size_t i=0;i<sizeof(gpu);++i) if (bytes[i]) return 0;
        return 1;
    }
    if (xTaskGetCurrentTaskHandle()!=os_gpu_client_task) return 0;
    if (!gpu.started || !gpu.component) return !gpu.failed;
    struct pvr_compute_queue *q=gpu.component;
    struct gpu_wait wait;
    if (runtime_window(&wait,OS_GPU_OPEN_US+PVR_GPU_SERVICE_RECOVERY_READY_US)!=1) return 0;
#ifdef SUNSTONE_GPU_VULKAN
    if (!a733_vk_reap_abandoned(wait.end)) return 0;
#endif
    while (atomic_load(&q->create_pending) && !atomic_load(&q->create_done)) {
        if (runtime_observe(&wait)!=1) return 0;
        struct gpu_queue_context context;
        int result=gpu_queue_context_create(&q->create_config,OS_GPU_WAIT_TICKS,&context,NULL);
        if (result==GPU_QUEUE_FAULT) return 0;
        if (result!=GPU_QUEUE_TIMEOUT && result!=GPU_QUEUE_BUSY) break;
    }
    if (!gpu.epoch && gpu.service.phase==PVR_GPU_SERVICE_COLD &&
        gpu.backend.phase==A733_GPU_BACKEND_BOUND && gpu.power.phase==A733_GPU_PLATFORM_NEW &&
        !gpu.power.token && !gpu.power.delegated && !gpu.service.epoch && !atomic_load(&q->lost) &&
        !q->create_ticket && !uxQueueMessagesWaiting(gpu.service.requests)) {
        for (unsigned i=0;i<gpu.service.client_count;++i)
            if (gpu.service.clients[i].pending || uxQueueMessagesWaiting(gpu.service.clients[i].replies)) return 0;
        return 1;
    }
    if (gpu.failed || atomic_load(&q->lost) || (!gpu.service.render_only && atomic_load(&q->create_done)!=1)) return 0;
    atomic_store(&gpu.waiting,1);
    for(;;){
        uint64_t sequence=pvr_gpu_service_event_sequence(&gpu.service);
        const int attached = atomic_load(&q->attached_owed) || atomic_load(&q->attach.phase) != PVR_COMPUTE_ATTACH_IDLE;
        if(!atomic_load(&q->recovering) && !attached && !pvr_compute_queue_clients_owed(q))break;
        if (atomic_load(&q->lost) || runtime_observe(&wait)!=1) return 0;
        if (atomic_load(&q->clients[0].client_owed)) {
            struct gpu_queue_record record;
            (void)gpu_queue_wait((struct gpu_queue_context){q->generation,0},&record,OS_GPU_WAIT_TICKS);
        } else if (attached) {
            if (pvr_compute_queue_finish_attached(OS_GPU_WAIT_TICKS) == GPU_QUEUE_FAULT) return 0;
        } else if(!runtime_event(&wait,sequence))return 0;
    }
    atomic_store(&q->final_close,1);
    if (!pvr_compute_queue_clients_idle(q)) return 0;
    uint64_t epoch=atomic_load_explicit(&gpu.service.published_epoch,memory_order_acquire);
    if (epoch!=gpu.epoch && gpu.service.phase==PVR_GPU_SERVICE_READY) pvr_compute_queue_runtime_opened(epoch);
    if (gpu.opened && !runtime_close()) return 0;
    if (!gpu.parked || !a733_gpu_backend_stopped(&gpu.backend,&gpu.service)) return 0;
    if (q->create_ticket || q->close_ticket || atomic_load(&q->close_pending) ||
        gpu.service.irq_wake_pending || gpu.service.irq_deferred ||
        uxQueueMessagesWaiting(gpu.service.requests)) return 0;
    for (unsigned i=0;i<gpu.service.client_count;++i)
        if (gpu.service.clients[i].pending || uxQueueMessagesWaiting(gpu.service.clients[i].replies)) return 0;
    if (gpu.service.performance.ticket) return 0;
    gpu.accepted_ticket=0;
    gpu.retired=1;
    atomic_store(&gpu.waiting,0);
    return 1;
}
static int gpu_retire_body(void)
{
    if (!gpu.started || gpu.failed || xTaskGetCurrentTaskHandle() != os_gpu_client_task) return 0;
    if (gpu.retired) return gpu.parked && !gpu.opened;
    /* The application has consumed the record but rejected the output. Close
     * admission before shutdown; no result from this job was lent to the
     * engine. Only acknowledged STOPPED permits continued CPU inference. */
    gpu.retired = 1;
    atomic_store(&gpu.waiting,1);
    if (!runtime_close() || !board_live(NULL)) { (void)runtime_fault(-1); return 0; }
    atomic_store(&gpu.waiting,0);
    return 1;
}
/* The returning lifetime's GPU retirement (apps/os/cpu-return.c). */
__attribute__((used,retain)) const uint32_t os_gpu_untouched_return_version=2;
__attribute__((used,retain)) const uint32_t os_gpu_failure_return_version=4;
__attribute__((used,retain)) uint64_t os_gpu_return_report[12];
static atomic_uint return_state;
static uint64_t completed_jobs(uint64_t compute)
{
#ifdef SUNSTONE_GPU_RENDER
    return compute + a733_gpu_render_completed(&gpu.render);
#else
    return compute;
#endif
}
/* The caller has suspended the worker, or proved it was never constructed.
 * Keep the eight-word retirement proof unchanged for legacy readers. */
static void return_report(const uint64_t proof[8])
{
    memcpy(os_gpu_return_report,proof,8*sizeof(*proof));
    os_gpu_return_report[8]=gpu.service.event_wakes;
    os_gpu_return_report[9]=gpu.service.deadline_wakes;
    os_gpu_return_report[10]=gpu.service.idle_wakes;
    os_gpu_return_report[11]=gpu.service.idle_wait_us;
}
int os_gpu_return_ready(void)
{unsigned state=atomic_load_explicit(&return_state,memory_order_acquire);return state==2||state==3;}
int os_gpu_return_started(void)
{return atomic_load_explicit(&return_state,memory_order_acquire)!=0;}
static int zero_bytes(const void *address,size_t bytes)
{
    const unsigned char *p=address;
    for(size_t i=0;i<bytes;++i)if(p[i])return 0;
    return 1;
}
/* An unconstructed or cold service has accepted no OPEN. Allocated RAM stays
 * owned until the host restores its backup. */
static int gpu_return_untouched_body(int supervisor);
int os_gpu_queue_return_untouched(void)
{
    sunstone_crumb(SUNSTONE_CRUMB_GPU_PARKED, (uint32_t)(0xfffe));
    int r = gpu_return_untouched_body(0);
    sunstone_crumb(SUNSTONE_CRUMB_GPU_PARKED, (uint32_t)(r));
    return r;
}
static int gpu_return_untouched_body(int supervisor)
{
    const struct a733_gpu_platform *p=&gpu.power;
    const struct a733_gpu_backend *b=&gpu.backend;
    const struct pvr_gpu_service *s=&gpu.service;
    const struct pvr_compute_queue *m=&gpu.session.component;
    const int unconstructed=zero_bytes(&gpu,sizeof(gpu));
    const int cold=!unconstructed&&!gpu.constructor_refusal;
    const TaskHandle_t client=unconstructed?os_application_main_task():os_gpu_client_task;
    if(!client || (!supervisor&&xTaskGetCurrentTaskHandle()!=client) ||
       (unconstructed&&(os_gpu_client_task||!ss_grant())) || gpu.constructor_refusal>15 ||
       (cold ? (!gpu.started || gpu.component!=m || !p->initialized || !b->initialized ||
                !s->initialized || !s->worker) : (gpu.started || gpu.component)) ||
       gpu.opened || gpu.parked || gpu.failed || gpu.retired || gpu.manual_closed || gpu.epoch || gpu.accepted_ticket ||
       os_gpu_return_started() || (!supervisor&&a733_smp_counter()>=os_cpu_return_cutoff()))return 0;
    if((!p->initialized&&!zero_bytes(p,sizeof(*p))) ||
       p->phase!=A733_GPU_PLATFORM_NEW || p->token || p->delegated || p->deadline || p->last_now ||
       p->power.phase!=A733_GPU_POWER_NEW || p->power.error || p->power.deadline || p->power.last_now ||
       p->power.lease_attempted || p->power.lease_held || p->power.requested ||
       p->power.row.counted || atomic_load(&p->power.row.request) || atomic_load(&p->power.row.state) ||
       p->pmic_observed || p->supply_token.id || p->supply_request.id || p->supply_stage ||
       p->supply_written || p->supply_settled || p->pmic.rail.id || p->pmic.request.id ||
       p->pmic.stage || p->pmic.failed || p->pmic.armed || p->pmic.deadline || p->pmic.last_now ||
       p->pmic.armed_deadline || (!cold&&p->perf.enabled) ||
       p->perf.parent.id || p->perf.deadline || p->perf.settled || p->perf.last_now ||
       p->perf.current_hz || p->perf.current_uv || p->perf.value || p->perf.action ||
       p->perf.stage || p->perf.startup || p->perf.off_normalized)return 0;
    if((!b->initialized&&!zero_bytes(b,sizeof(*b))) ||
       (b->initialized&&(b->phase!=A733_GPU_BACKEND_BOUND || b->service!=s || b->power!=p ||
                         b->memory!=&gpu.firmware.memory)) ||
       atomic_load(&b->error) || b->deadline || (!cold&&b->last_now) || b->identity || b->identity_step ||
       b->recovering || b->recovery_write || b->recovery_reset ||
       !zero_bytes(&b->mode,sizeof(b->mode)))return 0;
    const unsigned creating=atomic_load(&m->create_pending), created=atomic_load(&m->create_done);
    const int refused_create=cold && created==2 && (creating==1 || creating==2);
    if(s->phase!=PVR_GPU_SERVICE_COLD || s->error || s->epoch || s->deadline ||
       s->recovery_detected || s->recovery_stop_deadline || s->recovery_ready_deadline ||
       s->recovery_stage || s->recovery_count ||
       (cold ? (b->last_now!=s->last_now || s->owner!=PVR_GPU_SERVICE_NO_CLIENT || !s->irq_masked ||
                s->clients[0].task!=os_gpu_client_task || !m->client_count || m->epoch || m->error) : s->last_now) ||
       atomic_load(&s->published_epoch) || s->irq_fault || s->irq_wake_pending || s->irq_deferred ||
       m->sequence || m->owed || m->crumb_pending || m->generation || m->create_ticket ||
       (!refused_create&&(creating||created)) || m->close_ticket || atomic_load(&m->lost))return 0;
    if (m->timeline_serial || m->timeline_previous || m->completed_jobs ||
        m->reset_pending || atomic_load(&m->recovering) || atomic_load(&m->close_pending) ||
        (!supervisor&&atomic_load(&m->final_close)) || m->active_client || m->next_client ||
        m->client_count > m->client_capacity || (m->client_count && m->clients != submitter_table) ||
        (cold && m->client_count != m->client_capacity)) return 0;
    for (unsigned i = 0; i < m->client_count; ++i) {
        const struct pvr_compute_queue_client *c = &m->clients[i];
        unsigned service_slot = i ? i + 1 : 0;
        if (service_slot >= s->client_count || !c->task || c->task != s->clients[service_slot].task ||
            atomic_load(&c->slot_state) != PVR_COMPUTE_QUEUE_CLOSED || atomic_load(&c->client_owed) ||
            atomic_load(&c->sequence) || atomic_load(&c->not_after) || !zero_bytes(&c->slot, sizeof(c->slot)) ||
            !c->completions || uxQueueMessagesWaiting(c->completions)) return 0;
    }
    if(m->owner) {
        if(m->owner!=&gpu.session || m->service!=s ||
           (m->phase!=PVR_COMPUTE_QUEUE_BOUND &&
            (m->phase!=PVR_COMPUTE_QUEUE_FAILED || (cold&&!refused_create))))return 0;
    } else if(!zero_bytes(m,sizeof(*m)))return 0;
    if(s->worker) {
        if(!s->initialized)return 0;
        const eTaskState worker=eTaskGetState(s->worker);
        if((cold ? (gpu.constructor_worker_suspended ||
            (supervisor ? (worker!=eSuspended || atomic_load(&s->quiesce.state)!=2) :
             (worker!=eBlocked&&worker!=eReady))) : (!gpu.constructor_worker_suspended ||
            worker!=eSuspended)) ||
           !s->requests || uxQueueMessagesWaiting(s->requests))return 0;
        for(unsigned i=0;i<s->client_count;++i)
            if(s->clients[i].pending || (!cold&&s->clients[i].next_ticket) || !s->clients[i].replies ||
               uxQueueMessagesWaiting(s->clients[i].replies))return 0;
    } else if(s->initialized || gpu.constructor_worker_suspended || !zero_bytes(s,sizeof(*s)))return 0;
    /* The worker shares the application's core. With no accepted request it
     * is blocked or ready, and cannot advance while this caller seals it. */
    if(cold&&!supervisor)vTaskSuspend(s->worker);
    uint64_t version=2,value=gpu.constructor_refusal;
#if defined(SUNSTONE_A733_OS_GPU_BISECT) && OS_GPU_BISECT_STAGE == 1
    if(cold){version=OS_GPU_RETURN_VERSION;value=OS_GPU_RETURN_VALUE;}
#endif
    const uint64_t report[8]={UINT64_C(0x3152475033333741),version,sizeof(report),
        board.session.epoch,board.session.generation,0,0,value};
    return_report(report);gpu.retired=1;
    atomic_store_explicit(&return_state,3,memory_order_release);
    return 1;
}
static enum os_quiesce_result gpu_quiesce_step(struct os_quiesce *entry)
{
    if(os_gpu_return_ready()){os_quiesce_complete(entry);return OS_QUIESCE_DONE;}
    if(os_quiesce_result(entry)==OS_QUIESCE_DONE)goto fault;
    /* An application that ended without retiring the GPU (a failure, or a main that returned) leaves it to this step. */
    if(!os_application_finished())return OS_QUIESCE_PENDING;
#ifdef SUNSTONE_ACCEL_NSI_COUNTERS
    os_nsi_counters_quiesce();   /* the counter diagnostic's banks, restored before the GPU parks */
#endif
    if(gpu.failed)goto fault;
    if(gpu.constructor_refusal){
        if(!gpu_return_untouched_body(1))goto fault;
        os_quiesce_complete(entry);return OS_QUIESCE_DONE;
    }
    uint64_t now=a733_smp_counter()/24,end=board.session.deadline_us;
    if(end<=10000||now>=end-10000)goto fault;
    end-=10000;
    if(end-now>OS_FAILURE_RETURN_US)end=now+OS_FAILURE_RETURN_US;
    unsigned state=pvr_gpu_service_quiesce(&gpu.service,end);
    if(state==3)goto fault;
    if(state!=2)return OS_QUIESCE_PENDING;
    if(eTaskGetState(gpu.service.worker)!=eSuspended)return OS_QUIESCE_PENDING;
    if(gpu.service.phase==PVR_GPU_SERVICE_COLD){
        if(!gpu_return_untouched_body(1))goto fault;
    }else{
        if(gpu.service.phase!=PVR_GPU_SERVICE_PARKED ||
           !a733_gpu_backend_stopped(&gpu.backend,&gpu.service) ||
           !gpu.component || !pvr_compute_queue_clients_idle(gpu.component) ||
           gpu.component->owed || atomic_load(&gpu.component->recovering) ||
           uxQueueMessagesWaiting(gpu.service.requests) || gpu.service.irq_wake_pending || gpu.service.irq_deferred ||
           gpu.power.pmic_observed || gpu.power.pmic.request.id || gpu.service.performance.ticket)goto fault;
        /* Completed output acknowledgments belong to the failed application.
         * The record reports their abandonment separately from GPU work. */
        const uint64_t report[8]={UINT64_C(0x3152475033333741),4,sizeof(report),
            board.session.epoch,board.session.generation,completed_jobs(gpu.component->completed_jobs),63,
            UINT64_C(960000)<<32|gpu.service.quiesce.abandoned};
        return_report(report);
        gpu.opened=0;gpu.parked=1;gpu.retired=1;
        atomic_store_explicit(&return_state,2,memory_order_release);
    }
    os_quiesce_complete(entry);return OS_QUIESCE_DONE;
fault:
    (void)os_quiesce_fault(entry,SUNSTONE_CRUMB_FAIL_SITE(GPU),
        (uint32_t)gpu.service.phase<<16|(uint32_t)gpu.service.error,SUNSTONE_CRUMB_HERE());
    return OS_QUIESCE_FAULT;
}
static int return_park(void *context,uint64_t deadline)
{
    if(context!=&gpu.backend || xTaskGetCurrentTaskHandle()!=gpu.service.worker ||
       gpu.service.phase!=PVR_GPU_SERVICE_PARKING ||
       !a733_gpu_backend_stopped(&gpu.backend,&gpu.service))return -1;
    return a733_gpu_platform_park(&gpu.power,deadline);
}
static int gpu_return_body(uint64_t completed);
int os_gpu_queue_return(uint64_t completed)
{
    sunstone_crumb(SUNSTONE_CRUMB_GPU_PARKED, (uint32_t)(0xffff));
    int r = gpu_return_body(completed);
    sunstone_crumb(SUNSTONE_CRUMB_GPU_PARKED, (uint32_t)(r));
    return r;
}
static int gpu_return_body(uint64_t completed)
{
    if(xTaskGetCurrentTaskHandle()!=os_gpu_client_task || !gpu.started || !gpu.component ||
       gpu.failed || !pvr_compute_queue_clients_idle(gpu.component) || gpu.component->owed ||
       atomic_load(&gpu.component->recovering) || !gpu.epoch || os_gpu_return_started() ||
       a733_smp_counter()>=os_cpu_return_cutoff())return 0;
    atomic_store_explicit(&return_state,1,memory_order_release);
    if(gpu.opened) { if(!os_gpu_queue_retire())return 0; }
    if(!gpu.parked || gpu.opened || !a733_gpu_backend_stopped(&gpu.backend,&gpu.service))return 0;
    struct gpu_wait wait;
    struct pvr_gpu_service_reply reply;
    if(runtime_window(&wait,OS_GPU_OPEN_US)!=1 ||
       runtime_request(PVR_GPU_SERVICE_PARK,&wait,&reply)!=1)return 0;
    if(reply.phase!=PVR_GPU_SERVICE_PARKED &&
       (runtime_phase(&wait,PVR_GPU_SERVICE_PARKED)!=1 ||
        runtime_request(PVR_GPU_SERVICE_STATUS,&wait,&reply)!=1))return 0;
    if(reply.epoch!=gpu.epoch || gpu.component->completed_jobs!=completed || gpu.component->owed ||
       !pvr_compute_queue_clients_closed(gpu.component) ||
       !pvr_compute_queue_clients_idle(gpu.component) || atomic_load(&gpu.component->recovering) ||
       gpu.service.clients[0].pending || uxQueueMessagesWaiting(gpu.service.requests) ||
       gpu.service.irq_wake_pending || gpu.service.irq_deferred ||
       gpu.power.pmic_observed || gpu.power.pmic.request.id ||
       !a733_gpu_backend_stopped(&gpu.backend,&gpu.service) || runtime_live(&wait)!=1)return 0;
    for (unsigned i=0;i<gpu.service.client_count;++i)
        if (gpu.service.clients[i].pending || uxQueueMessagesWaiting(gpu.service.clients[i].replies)) return 0;
    if (gpu.service.performance.ticket) return 0;
    /* The priority-4 worker has blocked on this same core before priority 3
     * can collect the final reply. No other owner can resume it. */
    vTaskSuspend(gpu.service.worker);
    gpu.retired=1;gpu.accepted_ticket=0;
    completed=completed_jobs(completed);
    const uint64_t report[8]={UINT64_C(0x3152475033333741),OS_GPU_RETURN_VERSION,sizeof(report),
        board.session.epoch,board.session.generation,completed,63,OS_GPU_RETURN_VALUE};
    return_report(report);
    atomic_store_explicit(&return_state,2,memory_order_release);
    return 1;
}
int os_gpu_perf_owner(void)
{return gpu.started && (pvr_gpu_service_performance_state(&gpu.service)&PVR_GPU_PERF_OWNER)!=0;}
int os_gpu_perf_ready(void)
{return gpu.started && pvr_gpu_service_performance_state(&gpu.service)==(PVR_GPU_PERF_OWNER|PVR_GPU_PERF_READY);}
enum a733_perf_status os_gpu_perf_action(enum a733_perf_action action,uint32_t value,
    uint64_t deadline,int start,struct a733_perf_point *point)
{
    if(xTaskGetCurrentTaskHandle()!=os_thermal_task_handle())return A733_PERF_FAILED;
    if(!gpu.started)return A733_PERF_REFUSED;
    if(!board_live(NULL) || (pvr_gpu_service_performance_state(&gpu.service)&PVR_GPU_PERF_FAILED))return A733_PERF_FAILED;
    uint64_t now=a733_smp_counter()/24;
    if(now<gpu.performance.last)return A733_PERF_FAILED;
    gpu.performance.last=now;
    if(start) {
        if(gpu.performance.ticket)return A733_PERF_FAILED;
        uint64_t end=atomic_load_explicit(&board.live_until,memory_order_acquire);
        if(board.session.deadline_us<end)end=board.session.deadline_us;
        if(end<=10000 || now>=end-10000)return A733_PERF_EXPIRED;
        end-=10000;
        gpu.performance.end=deadline<end ? deadline : end;gpu.performance.action=action;
        if(action==A733_PERF_HOLD) {
            if(gpu.performance.end>UINT64_MAX-3*A733_PERF_ACCEL_US)return A733_PERF_REFUSED;
            gpu.performance.outer=gpu.performance.end+3*A733_PERF_ACCEL_US;
            if(end<gpu.performance.outer)gpu.performance.outer=end;
        } else if(action!=A733_PERF_READ && gpu.performance.outer && gpu.performance.outer<gpu.performance.end)
            gpu.performance.end=gpu.performance.outer;
    }
    if(gpu.performance.action!=(unsigned)action)return A733_PERF_FAILED;
    if(now>=gpu.performance.end)return gpu.performance.ticket ? A733_PERF_FAILED : A733_PERF_EXPIRED;
    if(!gpu.performance.ticket) {
        const uint64_t limit=action==A733_PERF_READ || !gpu.performance.outer ? gpu.performance.end : gpu.performance.outer;
        if(!pvr_gpu_service_performance(&gpu.service,action,value,gpu.performance.end,limit,&gpu.performance.ticket))
            return A733_PERF_PENDING;
    }
    struct pvr_gpu_service_reply reply;
    if(!pvr_gpu_service_collect(&gpu.service,gpu.performance.ticket,&reply,0))return A733_PERF_PENDING;
    /* A received late reply no longer occupies the queue, but the accepted
     * ticket remains retained here. It cannot authorize another action. */
    now=a733_smp_counter()/24;
    if(now<gpu.performance.last || now>=gpu.performance.end || !board_live(NULL))return A733_PERF_FAILED;
    gpu.performance.last=now;
    if(reply.result==PVR_GPU_SERVICE_FAULT || reply.performance_status>A733_PERF_FAILED ||
        (reply.result==PVR_GPU_SERVICE_OK && reply.performance_status==A733_PERF_PENDING))return A733_PERF_FAILED;
    enum a733_perf_status result=reply.result==PVR_GPU_SERVICE_OK ?
        (enum a733_perf_status)reply.performance_status : A733_PERF_REFUSED;
    if(result==A733_PERF_FAILED)return result;
    gpu.performance.ticket=0;
    if(result==A733_PERF_DONE && point)*point=reply.performance_point;
    if(action==A733_PERF_RELEASE && result==A733_PERF_DONE)gpu.performance.outer=0;
    return result;
}
void os_gpu_queue_irq(void)
{
#ifdef SUNSTONE_GPU_TIMING
    extern void gpu_queue_timing_irq(void);
    gpu_queue_timing_irq();
#endif
    BaseType_t woken = pdFALSE;
    /* A mask that cannot hold leaves delivery enabled: end the boot. */
    if (!gpu.started || !pvr_gpu_service_interrupt(&gpu.service, &woken)) {
        if(!os_quiesce_fault(&gpu_quiesce,SUNSTONE_CRUMB_FAIL_SITE(GPU),PVR_GPU_SERVICE_INTERRUPT,SUNSTONE_CRUMB_HERE()))
            board_fail(NULL);
    }
    portYIELD_FROM_ISR(woken);
}

int os_gpu_queue_task_privileged(void (*entry)(void *),void *context)
{ return pvr_gpu_service_task_privileged(entry, context) == pdTRUE; }
int os_gpu_queue_pins(struct a733_pin_handoff *pins) { return pins != NULL; }
int os_gpu_queue_start_entry(void)
{
    const struct ss_grant *grant=ss_grant();
    if(!grant||!(grant->devices&SS_DEVICE_GPU))return 1;
    os_accel_event(OS_ACCEL_COMPUTE, OS_ACCEL_ADMIT, 0);
    if(!ss_application.main||!os_application_main_task())return 0;
    os_gpu_client_task=os_application_main_task();
    /* The service core takes the GPU's interrupt and its worker, so their work stays off the application's cores
     * (docs/designs/service-placement.md). A client on another core pays one cross-core wake per completion. */
    for(unsigned i=0;i<a733_irq_route_count;++i)
        if(a733_irq_routes[i].intid==A733_GPU_INTID)
            return a733_irq_routes[i].core==A733_SMP_SERVICE_CORE&&os_gpu_queue_start(A733_SMP_SERVICE_CORE)==1;
    return 0;
}
int pvr_compute_queue_runtime_sync(void)
{
    if(!gpu.started)return 0;
    if (atomic_load(&gpu.manual_closed)) return 0;
    if (xTaskGetCurrentTaskHandle()!=os_gpu_client_task) {
        if (!board_live(NULL) || atomic_load(&gpu.failed) || atomic_load(&gpu.component->lost)) return -1;
        return !atomic_load(&gpu.retired) && atomic_load(&gpu.opened) &&
            !atomic_load(&gpu.component->recovering) && !os_thermal_throttled();
    }
    if(!gpu.opened&&!gpu.parked)return gpu.failed?-1:1;
    return os_gpu_queue_thermal();
}
int pvr_compute_queue_runtime_admit(void)
{
    if (!gpu.started || atomic_load(&gpu.manual_closed) || atomic_load(&gpu.retired)) return 0;
    if (atomic_load(&gpu.failed) || atomic_load(&board.fatal) || !board_live(NULL)) return -1;
    return atomic_load(&gpu.opened) && !atomic_load(&gpu.component->recovering) && !os_thermal_throttled();
}
int os_gpu_retire(void)
{
    if(os_gpu_return_ready())return 1;
    if(gpu.constructor_refusal || (!gpu.epoch && gpu.service.phase==PVR_GPU_SERVICE_COLD))
        return os_gpu_queue_return_untouched();
    return gpu.component&&os_gpu_queue_return(gpu.component->completed_jobs);
}

unsigned os_gpu_queue_state(void)
{
    if(gpu.failed||(gpu.component&&atomic_load(&gpu.component->lost)))return 2;
    return atomic_load(&gpu.waiting)||(gpu.component&&
        (pvr_compute_queue_clients_owed(gpu.component)||atomic_load(&gpu.component->recovering)||
         (atomic_load(&gpu.component->create_pending)&&!atomic_load(&gpu.component->create_done))))?1:0;
}

#ifdef SUNSTONE_A733_OS_GPU_BISECT
__attribute__((used,retain)) const uint32_t os_gpu_bisect_configuration[3]={
    1,OS_GPU_BISECT_STAGE,OS_GPU_BISECT_LIMIT};
#endif
