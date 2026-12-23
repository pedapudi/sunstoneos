/* Service startup and supervision. Active owners report actual bounded progress.
 * A registered blocked owner may instead supply a certificate for its next
 * precise wait and an absolute operation budget.
 * The supervisor accepts only that real wait and a bounded observation period
 * after wake. A failed wait, expired budget or stale active record stops
 * watchdog renewal. */
#include "os.h"
#include "os-task.h"
#include "application.h"
#include <stdatomic.h>
#include "sunstone_deadline.h"
#include "sunstone_npu_queue.h"
#ifdef SUNSTONE_A733_FAULT_PAGE
#include "a733_fault.h"
#endif
#ifndef OS_NPU_CORE
#define OS_NPU_CORE 1u
#endif
extern const struct ss_npu_queue_edges ss_npu_queue_edges __attribute__((weak));
/* The storage service's settlement (apps/os/storage.h); every OS image links it, a host check of this file may not. */
uint64_t os_storage_settled_us(void) __attribute__((weak));
uint64_t a733_smp_counter(void);

#ifndef SUNSTONE_OMIT_NPU
/* Elastic A55 pool for heavy movable OS owners (docs/designs/service-placement.md): cores 1..5 minus declared
 * real-time cores, and minus core 1 (OS_NPU_CORE) while the NPU is open or statically declared. */
#define OS_ELASTIC_MAX 16u
static TaskHandle_t elastic_tasks[OS_ELASTIC_MAX];
static unsigned elastic_count;
static atomic_uint elastic_npu_open;

static uint32_t elastic_mask_for(unsigned npu_open)
{
    const uint32_t base = a733_rt_effective_app_mask();
    const unsigned declared = &ss_npu_queue_edges != NULL && ss_npu_queue_edges.count != 0;
    if (npu_open || declared) {
        const uint32_t without_npu = base & ~(1u << OS_NPU_CORE);
        if (without_npu) return without_npu;
    }
    return base;
}

uint32_t os_elastic_pool_mask(void)
{
    return elastic_mask_for(atomic_load_explicit(&elastic_npu_open, memory_order_acquire));
}

void os_elastic_pool_register(TaskHandle_t task)
{
    if (!task) return;
    uint32_t mask = 0;
    const int running = xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
    if (running) taskENTER_CRITICAL();
    int found = 0;
    for (unsigned i = 0; i < elastic_count; ++i)
        if (elastic_tasks[i] == task) { found = 1; break; }
    if (!found && elastic_count < OS_ELASTIC_MAX)
        elastic_tasks[elastic_count++] = task;
    mask = elastic_mask_for(atomic_load_explicit(&elastic_npu_open, memory_order_acquire));
    if (running) taskEXIT_CRITICAL();
#if configNUMBER_OF_CORES > 1
    for (;;) {
        vTaskCoreAffinitySet(task, mask);
        const uint32_t now = os_elastic_pool_mask();
        if (now == mask) break;
        mask = now;
    }
#else
    (void)mask;
#endif
}

void os_elastic_pool_exclude_npu(int exclude)
{
    const unsigned want = exclude ? 1u : 0u;
    TaskHandle_t snapshot[OS_ELASTIC_MAX];
    unsigned count = 0;
    uint32_t mask = 0;
    const int running = xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
    if (running) taskENTER_CRITICAL();
    atomic_store_explicit(&elastic_npu_open, want, memory_order_release);
    mask = elastic_mask_for(want);
    count = elastic_count;
    for (unsigned i = 0; i < count; ++i) snapshot[i] = elastic_tasks[i];
    if (running) taskEXIT_CRITICAL();
#if configNUMBER_OF_CORES > 1
    for (unsigned i = 0; i < count; ++i)
        vTaskCoreAffinitySet(snapshot[i], mask);
#else
    (void)snapshot;
    (void)count;
    (void)mask;
#endif
}
#endif
/* Optional services (apps/os/os.h). The state of each: 0 closed, 1 opened and coming up, 2 running, 3 failed. A core
 * service is running from boot: its start entry already ran, and its failure to start failed the boot. A device fault
 * later makes either kind failed (3, apps/os/quiesce.c): its callers then see "no device" and the OS runs on. */
static atomic_uint service_state[OS_SERVICE_COUNT];
/* The tasks an open wakes: the USB host has three (Type-C, port power, USB2). Written before the scheduler starts. */
#define SERVICE_OWNERS 3u
static TaskHandle_t service_owner[OS_SERVICE_COUNT][SERVICE_OWNERS];
static const uint8_t service_class[OS_SERVICE_COUNT]=OS_SERVICE_CLASSES;
/* A service whose tasks the supervisor watches: a core service, or an optional one that is coming up or running. One
 * that failed its open has no hardware to serve, and its tasks owe no reports. */
static int service_watched(unsigned service)
{
    if(service>=OS_SERVICE_COUNT)return 1;
    const unsigned state=atomic_load_explicit(&service_state[service],memory_order_acquire);
    return service_class[service]==OS_CORE?state!=3:state==1||state==2;
}
/* Windows bound active work and the interval from a wake to its checked
 * result. They are configuration, not board measurements of worst latency. */
static atomic_uint_fast64_t seen[OS_TASKS];
static _Atomic(TaskHandle_t) blocked_owner[OS_TASKS];
/* Protected by the kernel critical section, including paired publication. */
static struct service_wait { uint64_t deadline,sequence,prior_limit; } blocked[OS_TASKS];
int board_service_deadline_register(unsigned service)
{
    if(service>=OS_TASKS||!sunstone_deadline_register())return 0;
    TaskHandle_t self=xTaskGetCurrentTaskHandle(),empty=NULL;
    return atomic_compare_exchange_strong_explicit(&blocked_owner[service],&empty,self,
        memory_order_release,memory_order_relaxed)||empty==self;
}
int board_service_blocked_until(unsigned service,uint64_t deadline)
{
    if(service>=OS_TASKS)return 0;
    TaskHandle_t owner=atomic_load_explicit(&blocked_owner[service],memory_order_acquire);
    if(!owner||owner!=xTaskGetCurrentTaskHandle()||deadline<=a733_smp_counter()/24)return 0;
    /* The caller is the owner, so its slot comes from its task-local pointer, before the lock. */
    const struct sunstone_deadline_slot *slot=sunstone_deadline_self_slot();
    taskENTER_CRITICAL();
    struct sunstone_deadline_record r;
    int ok=sunstone_deadline_slot_record(slot,&r)&&!r.failed&&!r.armed&&r.sequence<UINT64_MAX;
    if(ok){
        /* The next wait arms under a separate lock acquisition. Keep the
         * current record's own limit until then, even on recertification. */
        struct service_wait *w=&blocked[service];
        if(w->sequence==r.sequence)w->prior_limit=w->deadline;
        else if(w->sequence!=r.sequence+1)w->prior_limit=0;
        w->deadline=deadline;w->sequence=r.sequence+1;
    }
    taskEXIT_CRITICAL();return ok;
}
/* A wait's certificate (board_service_blocked_until) for an owner that sleeps until wait_end: it wakes there and has
 * its service's window to report, so the operation cutoff is wait_end plus the window, never past cutoff (the caller's
 * own budget or end, which stays hard). A cutoff at wait_end itself would make every expiring wait
 * stale until the owner's next report (resident runs 1797185989290152909-59eef3f7, 1797186464093981957-8017fdc1). */
int board_service_blocked_wait(unsigned service,uint64_t wait_end,uint64_t cutoff)
{
    if(service>=OS_TASKS)return 0;
    const uint64_t window=service==OS_TASK_APPLICATION?os_application_window_us:os_task_rows[service].window_us;
    const uint64_t limit=wait_end>UINT64_MAX-window?UINT64_MAX:wait_end+window;
    return board_service_blocked_until(service,limit<cutoff?limit:cutoff);
}
void board_service_progress(unsigned service)
{
    /* Zero means never; the counter is nonzero once the image runs. */
    if(service<OS_TASKS){
        TaskHandle_t owner=atomic_load_explicit(&blocked_owner[service],memory_order_acquire);
        if(owner){
            /* An unrelated task cannot disguise a stalled admitted owner. */
            if(owner!=xTaskGetCurrentTaskHandle())return;
            taskENTER_CRITICAL();
            blocked[service]=(struct service_wait){0};
            sunstone_deadline_owner_progress(owner);
            atomic_store_explicit(&seen[service],a733_smp_counter()/24|1,memory_order_release);
            taskEXIT_CRITICAL();return;
        }
        atomic_store_explicit(&seen[service],a733_smp_counter()/24|1,memory_order_release);
    }
}
/* Why renewal was judged, with an age in microseconds. For the first service in *first: 1 its blocked wait's record is
 * missing or failed, or the wait's own limit passed; 2 woken or expired from a blocked wait and not back within its
 * window; 3 it has not reported yet; 4 its last report is older than its window. With every service reporting (no
 * service named, age 0): 5 a core is in the EL3 fault handler; 6 the watchdog reload was refused (its register lock
 * could not be taken, as when a failed transaction retains it, or WDT0 or S_WDG no longer read as armed); 7 the
 * reset-policy write was refused. The supervisor's stop record carries them. */
static unsigned stale_reason;
static uint64_t stale_age_us;
/* As os_services_healthy; *first is the first stale service, or else the
 * first silent one. */
static int services_watched(uint64_t now,unsigned *first,unsigned watched)
{
    int pending=0;
    /* A task reports once its service has started: an optional service's tasks wait for its first open and report
     * nothing before it (apps/os/os-services.h names the service of each supervised task). */
    static const uint8_t follows[OS_TASKS]=OS_TASK_SERVICES;
    unsigned required=0;
    for(unsigned i=0;i<OS_TASKS;++i)
        if(service_watched(follows[i]))required|=1u<<i;
    /* The tasks that wait for the volume are watched from its settlement (OS_TASKS_AFTER_VOLUME). */
    const uint64_t settled=os_storage_settled_us?os_storage_settled_us():1u;
    for(unsigned i=0;i<OS_TASKS;++i){
        if(!(required&watched&(1u<<i)))continue;
        const unsigned after_volume=OS_TASKS_AFTER_VOLUME&(1u<<i);
        if(after_volume&&!settled)continue;
        if(i==OS_TASK_APPLICATION&&(!ss_application.main||os_application_stopped()))continue;
        const uint64_t window=i==OS_TASK_APPLICATION?os_application_window_us:os_task_rows[i].window_us;
        /* The finite caller publishes only after actual local stop. Its
         * suspended terminal state needs no artificial heartbeat. */
        OS_WITH_NPU(if(i==OS_TASK_NPU&&os_npu_complete())continue;)
        TaskHandle_t owner=atomic_load_explicit(&blocked_owner[i],memory_order_acquire);
        if(owner){
            /* A service's owner never changes once set, and a slot never changes owner once bound, so the owner's
             * slot is found once, by a scan outside the lock; every caller that fills the cache stores the same
             * value. Under the lock only the record and the blocked state are read, as a pair. */
            static _Atomic(const struct sunstone_deadline_slot *) owner_slot[OS_TASKS];
            const struct sunstone_deadline_slot *slot=atomic_load_explicit(&owner_slot[i],memory_order_relaxed);
            if(!slot){
                slot=sunstone_deadline_owner_slot(owner);
                atomic_store_explicit(&owner_slot[i],slot,memory_order_relaxed);
            }
            struct sunstone_deadline_record r;
            taskENTER_CRITICAL();
            uint64_t limit=blocked[i].deadline,sequence=blocked[i].sequence,prior=blocked[i].prior_limit;
            int recorded=sunstone_deadline_slot_record(slot,&r);
            taskEXIT_CRITICAL();
            /* Until the new cutoff, a record still one wait behind is
             * judged against its original limit and observation window. */
            if(recorded&&prior&&r.sequence==sequence-1&&now<limit){
                limit=prior;
                --sequence;
            }
            if(!recorded||r.failed||(limit&&now>=limit)){*first=i;stale_reason=1;stale_age_us=limit&&now>=limit?now-limit:0;return 0;}
            if(limit&&r.sequence==sequence&&r.deadline_us<=limit){
                /* Alarm expiry can be a successful hold. Its certificate
                 * survives wake until real progress, bounded by both the
                 * operation budget and this service's observation window. */
                uint64_t observation=r.woken_us&&r.woken_us<r.deadline_us?
                    r.woken_us:r.deadline_us;
                /* A lost or late alarm cannot extend the device deadline.
                 * Early device notification starts the same window sooner. */
                if(now>=observation&&now-observation>window){*first=i;stale_reason=2;stale_age_us=now-observation;return 0;}
                if(r.woken_us){
                    continue;
                }
                if(r.armed)continue;
            }
        }
        uint64_t t=atomic_load_explicit(&seen[i],memory_order_acquire);
        if(!t){if(!pending){*first=i;stale_reason=3;stale_age_us=0;}pending=1;continue;}
        if(after_volume&&t<settled)t=settled;
        /* A record newer than now comes from another core's later read. */
        if(t<now&&now-t>window){*first=i;stale_reason=4;stale_age_us=now-t;return 0;}
    }
    return pending?-1:1;
}
/* Every task of a started service. */
static int services_state(uint64_t now,unsigned *first){return services_watched(now,first,~0u);}
/* The application's supervision window (ss_progress_window); its row of os_task_rows names it. */
uint64_t os_application_window_us=1000000;
int os_services_healthy(uint64_t now)
{unsigned first;return services_state(now,&first);}
/* Supervising task only: why renewal was refused. The supervisor stops at
 * its first refusal, so the value is never reset. */
static uint64_t stop_detail;
/* A GPU loss: a GPU fault ended the boot, or the recognizer went silent while
 * it waited for OPEN or for a job's record. The supervisor calls this after
 * board_live's acquire of the board failure, and the recognizer records the
 * queue's state before its release of that failure, so no renewal pass is
 * needed: after board_fail, supervise() never calls board_resident_renew. */
uint64_t board_resident_stop_detail(void)
{
#ifndef SUNSTONE_OMIT_GPU
    unsigned gpu=os_gpu_queue_state();
    if(gpu==2||(gpu==1&&stop_detail==OS_TASK_APPLICATION+1))
        return OS_STOP_DETAIL_GPU_LOSS;
#endif
    return stop_detail;
}
int os_watchdog_policy(void *supervisor,int running);

struct board_radio;
struct board_radio *os_board_radio(void) __attribute__((weak));
uint32_t board_radio_state(const struct board_radio *) __attribute__((weak));
/* Supervising task only: the failure record of a refused renewal, as the supervisor's board_fail_at value (bits 31:0)
 * and caller (bits 63:32). The value is the stopped service's own state where it has one (the radio's and the
 * network's: board_radio_state); the caller word is the reason (stale_reason) in bits 31:28, the service named, as
 * its task index plus one (0 none; the STOP detail), in bits 27:24, and the age in milliseconds, saturated, in bits
 * 23:0. */
_Static_assert(OS_TASKS<16,"the stop record names a task in four bits");
uint64_t board_resident_stop_record(void)
{
    const uint64_t service=stop_detail?stop_detail-1:OS_TASKS;
    const uint32_t value=(service==OS_TASK_RADIO||service==OS_TASK_NETWORK)&&os_board_radio&&board_radio_state?
        board_radio_state(os_board_radio()):0;
    const uint64_t ms=stale_age_us/1000;
    return value|(uint64_t)((uint32_t)(stale_reason&15u)<<28|(uint32_t)(stop_detail&15u)<<24|
        (uint32_t)(ms<0xffffffu?ms:0xffffffu))<<32;
}
/* A refusal that names no service: its reason replaces the last pass's. */
static int refused(unsigned reason){stale_reason=reason;stale_age_us=0;return 0;}
/* Supervising task only: renewal while the watched services report within their windows. 1 renewed or not yet due, 0
 * refused, -1 a watched service has not reported yet; *first names the service behind 0 or -1. */
static int renew(void *supervisor,uint64_t now,unsigned watched,unsigned *first)
{
    static uint64_t renewed;
#ifdef SUNSTONE_A733_FAULT_PAGE
    /* A core in the EL3 fault handler has marked its byte; that core may be
     * parked with services that still report. One relaxed load: the byte is
     * the only datum, and the next 20 ms pass sees a later store. */
    if(__atomic_load_n(&a733_fault_pending,__ATOMIC_RELAXED))return refused(5);
#endif
    /* services_state names a service only when one is stale or silent; a fault byte or a failed reload names none. */
    const int healthy=services_watched(now,first,watched);
    if(healthy!=1)return healthy;
    if(renewed&&now-renewed<OS_RENEW_US)return 1;
    if(os_watchdog_reload(supervisor)!=1)return refused(6);
    renewed=now;return 1;
}
/* Supervising task only. */
int board_resident_renew(void *supervisor,uint64_t first_expiry)
{
    const uint64_t ticks=a733_smp_counter(),now=ticks/24;
    unsigned first=OS_TASKS;
    const int r=renew(supervisor,now,~0u,&first);
    /* Services start after the supervisor's first pass. Until each has
     * reported once, renewal waits and the loader's first expiry bounds
     * startup. Records never return to zero, so this precedes any renewal. */
    if(r<0&&ticks<first_expiry)return 1;
    if(r!=1){if(first<OS_TASKS)stop_detail=first+1;return 0;}
    /* Every started service has reported, USB0's console among them, so the host can reach this OS. From here a card
     * boot is serving, and a hang of it boots the card again instead of entering FEL (docs/designs/card-boot.md,
     * rule 3). A bench boot's hang keeps the path to FEL, where the runner is, and its record. */
    if(os_watchdog_policy(supervisor,1)!=1)return refused(7);
    return 1;
}
/* Supervising task only, in a halt's quiet state (apps/os/cpu-return.c): the owners a halt keeps are the PMIC, USB0 and
 * thermal monitoring; every other service has stopped and reports nothing. Renewal follows those three exactly as
 * board_resident_renew follows the started services, so a halted board whose USB0 or thermal owner stops is reset. */
/* BOARD_SERVICE_PMIC and BOARD_SERVICE_USB0 (apps/os/board.h, checked by apps/os/start.c), and thermal. */
#define HALT_SERVICES ((1u<<0)|(1u<<1)|(1u<<OS_TASK_THERMAL))
int board_resident_halt_renew(void *supervisor)
{
    unsigned first=OS_TASKS;
    const int r=renew(supervisor,a733_smp_counter()/24,
        HALT_SERVICES,&first);
    /* A halt can come before a kept owner's first report (an application that finishes as USB0 starts): until it
     * reports, renewal waits without renewing, and the armed watchdog bounds an owner that never does. */
    if(r<0)return 1;
    if(r!=1){if(first<OS_TASKS)stop_detail=first+1;return 0;}
    return 1;
}

/* The supervised tasks of each service start their windows at its open: the open is their first report. */
static void service_opened(enum os_service service)
{
    static const uint8_t follows[OS_TASKS]=OS_TASK_SERVICES;
    const uint64_t now=a733_smp_counter()/24|1;
    for(unsigned i=0;i<OS_TASKS;++i)if(follows[i]==service){
        uint64_t never=0;
        (void)atomic_compare_exchange_strong_explicit(&seen[i],&never,now,memory_order_release,memory_order_relaxed);
    }
}
int os_service_started(enum os_service service)
{
    return service<OS_SERVICE_COUNT&&(service_class[service]==OS_CORE||
        atomic_load_explicit(&service_state[service],memory_order_acquire)!=0);
}
int os_service_failed(enum os_service service)
{
    return service<OS_SERVICE_COUNT&&atomic_load_explicit(&service_state[service],memory_order_acquire)==3;
}
int os_service_running(enum os_service service)
{
    if(service>=OS_SERVICE_COUNT)return 0;
    const unsigned state=atomic_load_explicit(&service_state[service],memory_order_acquire);
    return service_class[service]==OS_CORE?state!=3:state==2;
}
void os_service_owner(enum os_service service,TaskHandle_t task)
{
    if(service>=OS_SERVICE_COUNT)return;
    for(unsigned i=0;i<SERVICE_OWNERS;++i)if(!service_owner[service][i]){service_owner[service][i]=task;return;}
}
int os_service_open(enum os_service service)
{
    if(service>=OS_SERVICE_COUNT)return -1;
    if(service_class[service]==OS_CORE)return atomic_load_explicit(&service_state[service],memory_order_acquire)==3?-1:1;
    unsigned state=0;
    /* The windows start first: the supervisor watches the service from the state's change, and a watched task that
     * never reported stops the renewal. */
    service_opened(service);
    if(atomic_compare_exchange_strong_explicit(&service_state[service],&state,1,memory_order_acq_rel,memory_order_acquire)){
        for(unsigned i=0;i<SERVICE_OWNERS;++i)if(service_owner[service][i])xTaskNotifyGive(service_owner[service][i]);
        state=1;
    }
    return state==2?1:state==3?-1:0;
}
void os_service_await(enum os_service service)
{
    while(!os_service_started(service))(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
}
static void service_publish(enum os_service service,unsigned state)
{
    /* A core service is running from boot; it can only fail. */
    if(service>=OS_SERVICE_COUNT||(service_class[service]==OS_CORE&&state!=3))return;
    if(state==2)service_opened(service);
    /* Failed is final: a device fault may be reported while its owner still reports the service ready. */
    unsigned old=atomic_load_explicit(&service_state[service],memory_order_acquire);
    while(old!=3&&!atomic_compare_exchange_weak_explicit(&service_state[service],&old,state,memory_order_acq_rel,memory_order_acquire));
}
void os_service_ready(enum os_service service){service_publish(service,2);}
void os_service_absent(enum os_service service){service_publish(service,3);}
