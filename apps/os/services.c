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
#include "sunstone_app.h"
#include "sunstone_notify.h"
#include "supervisor-wait.h"
#ifdef SUNSTONE_A733_FAULT_PAGE
#include "a733_fault.h"
#endif
/* The storage service's settlement (apps/os/storage.h); every OS image links it, a host check of this file may not. */
uint64_t os_storage_settled_us(void) __attribute__((weak));
uint64_t a733_smp_counter(void);

/* The state only advances. A fault can still end a core or ready service. */
static atomic_uint service_state[OS_SERVICE_COUNT];
/* The tasks an open wakes: the USB host has three (Type-C, port power, USB2). Written before the scheduler starts. */
#define SERVICE_OWNERS 3u
static TaskHandle_t service_owner[OS_SERVICE_COUNT][SERVICE_OWNERS];
static const uint8_t service_class[OS_SERVICE_COUNT]=OS_SERVICE_CLASSES;
enum os_activation os_service_status(enum os_service service)
{
    if(service>=OS_SERVICE_COUNT)return OS_UNSTARTED;
    unsigned state=atomic_load_explicit(&service_state[service],memory_order_acquire);
    if(state==OS_UNSTARTED&&service_class[service]==OS_CORE)return OS_READY;
    return state;
}
static int service_watched(unsigned service)
{
    if(service>=OS_SERVICE_COUNT)return 1; /* Task supervised from boot. */
    enum os_activation state=os_service_status(service);
    return state==OS_REQUESTED||state==OS_READY;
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
/* The kernel lock protects the list and its records. One entry per watched
 * task bounds the scan. Only arm and disarm change membership. A new token
 * prevents a late report from renewing a rearmed record. */
static struct ss_worker_watch *workers;
uint32_t ss_worker_watch_arm(struct ss_worker_watch *w,uint64_t window_us)
{
    static uint32_t issued;
    if(!w||!window_us||xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED)return 0;
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
#if configUSE_APPLICATION_TASK_TAG
    if(!xTaskGetApplicationTaskTag(NULL)||self==os_application_main_task())return 0;
#else
    return 0; /* No application identity. */
#endif
    uint32_t token=0;
    taskENTER_CRITICAL();
    if(!w->owner&&issued!=UINT32_MAX){
        struct ss_worker_watch *p=workers;
        while(p&&p->owner!=self)p=p->next;
        if(!p){
            token=++issued;
            *w=(struct ss_worker_watch){workers,self,a733_smp_counter()/24,window_us,token};
            workers=w;
        }
    }
    taskEXIT_CRITICAL();
    return token;
}
int ss_worker_progress(struct ss_worker_watch *w,uint32_t token)
{
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
    taskENTER_CRITICAL();
    int ok=w&&token&&w->owner==self&&w->token==token;
    if(ok)w->seen_us=a733_smp_counter()/24;
    taskEXIT_CRITICAL();
    return ok?0:-1;
}
int ss_worker_watch_disarm(struct ss_worker_watch *w,uint32_t token)
{
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
    taskENTER_CRITICAL();
    struct ss_worker_watch **link=&workers;
    while(*link&&*link!=w)link=&(*link)->next;
    int ok=*link&&w->owner==self&&w->token==token;
    if(ok){
        *link=w->next;
        *w=(struct ss_worker_watch){0};
    }
    taskEXIT_CRITICAL();
    return ok?0:-1;
}
/* Why renewal was judged, with an age in microseconds. For the first service in *first: 1 its blocked wait's record is
 * missing or failed, or the wait's own limit passed; 2 woken or expired from a blocked wait and not back within its
 * window; 3 it has not reported yet; 4 its last report is older than its window. For refusals outside a service (no
 * service named, age 0): 5 a core is in the EL3 fault handler; 6 the watchdog reload was refused (its register lock
 * could not be taken, as when a failed transaction retains it, or WDT0 or S_WDG no longer read as armed); 7 the
 * reset-policy write was refused. Reason 8 names a stale application worker by its token in the value word. */
enum { STALE_WORKER=8 };
static uint32_t stale_worker;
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
        if(i==OS_TASK_APPLICATION){
            /* Main can finish or enter a certified wait while workers run.
             * A halt omits this entire row once the OS parks the workers. */
            taskENTER_CRITICAL();
            for(struct ss_worker_watch *w=workers;w;w=w->next){
                if(now>w->seen_us&&now-w->seen_us>w->window_us){
                    *first=i;stale_reason=STALE_WORKER;stale_worker=w->token;stale_age_us=now-w->seen_us;
                    taskEXIT_CRITICAL();
                    return 0;
                }
            }
            taskEXIT_CRITICAL();
            if(!ss_application.main||os_application_stopped())continue;
        }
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
    if(gpu==2||(gpu==1&&stop_detail==OS_TASK_APPLICATION+1&&stale_reason!=STALE_WORKER))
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
    uint32_t value=0;
    if(stale_reason==STALE_WORKER)value=stale_worker;
    else if((service==OS_TASK_RADIO||service==OS_TASK_NETWORK)&&os_board_radio&&board_radio_state)
        value=board_radio_state(os_board_radio());
    const uint64_t ms=stale_age_us/1000;
    return value|(uint64_t)((uint32_t)(stale_reason&15u)<<28|(uint32_t)(stop_detail&15u)<<24|
        (uint32_t)(ms<0xffffffu?ms:0xffffffu))<<32;
}
/* A refusal that names no service: its reason replaces the last pass's. */
int board_resident_refused(unsigned reason){stale_reason=reason;stale_age_us=0;return 0;}
/* Supervising task only: renewal while the watched services report within their windows. 1 renewed or not yet due, 0
 * refused, -1 a watched service has not reported yet; *first names the service behind 0 or -1. */
static int renew(void *supervisor,uint64_t now,unsigned watched,unsigned *first)
{
    static uint64_t renewed;
#ifdef SUNSTONE_A733_FAULT_PAGE
    /* A core in the EL3 fault handler has marked its byte; that core may be
     * parked with services that still report. One relaxed load: the byte is
     * the only datum, and the next 20 ms pass sees a later store. */
    if(__atomic_load_n(&a733_fault_pending,__ATOMIC_RELAXED))return board_resident_refused(5);
#endif
    /* services_state names a service only when one is stale or silent; a fault byte or a failed reload names none. */
    const int healthy=services_watched(now,first,watched);
    if(healthy!=1)return healthy;
    if(renewed&&now-renewed<OS_RENEW_US)return 1;
    if(os_watchdog_reload(supervisor)!=1)return board_resident_refused(6);
    renewed=now;return 1;
}
/* The SD owner asks at most once, after the header checks. A pass that
 * started earlier cannot approve. The lock pairs cancellation with the
 * wake and lets a later failed pass revoke approval before consumption. */
static _Atomic(TaskHandle_t) trial_waiter;
static uint64_t trial_start;
static int trial_ok;
static __attribute__((noinline)) void trial_observed(uint64_t now,int ok)
{
    taskENTER_CRITICAL();
    TaskHandle_t waiter=atomic_load_explicit(&trial_waiter,memory_order_relaxed);
    if(waiter&&now>trial_start){
        trial_ok=ok;
        xTaskNotifyGiveIndexed(waiter,SS_NOTIFY_REQUEST_WAIT);
    }
    taskEXIT_CRITICAL();
}
int os_trial_healthy(void)
{
    /* Allow one complete supervisor interval and the following dispatch. */
    const uint64_t budget=2*OS_SUPERVISOR_OBSERVATION_US;
    taskENTER_CRITICAL();
    trial_start=a733_smp_counter()/24;
    trial_ok=0;
    atomic_store_explicit(&trial_waiter,xTaskGetCurrentTaskHandle(),memory_order_relaxed);
    taskEXIT_CRITICAL();
    int wake=sunstone_deadline_task_wait_until(trial_start+budget,SS_NOTIFY_REQUEST_WAIT);
    taskENTER_CRITICAL();
    atomic_store_explicit(&trial_waiter,NULL,memory_order_relaxed);
    int ok=wake==SUNSTONE_DEADLINE_NOTIFIED&&trial_ok&&a733_smp_counter()/24-trial_start<budget;
    taskEXIT_CRITICAL();
#ifdef SUNSTONE_A733_FAULT_PAGE
    if(__atomic_load_n(&a733_fault_pending,__ATOMIC_RELAXED))return 0;
#endif
    return ok;
}
/* Supervising task only. */
int board_resident_renew(void *supervisor,uint64_t first_expiry)
{
    const uint64_t ticks=a733_smp_counter(),now=ticks/24;
    unsigned first=OS_TASKS;
    int r=renew(supervisor,now,~0u,&first);
    /* Only a full pass marks the OS serving. During startup the loader's
     * first expiry allows time for initial reports but no trial approval. */
    if(r==1&&os_watchdog_policy(supervisor,1)!=1)r=board_resident_refused(7);
    if(atomic_load_explicit(&trial_waiter,memory_order_relaxed))trial_observed(now,r==1);
    if(r<0&&ticks<first_expiry)return 1;
    if(r!=1&&first<OS_TASKS)stop_detail=first+1;
    return r==1;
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
int os_service_started(enum os_service service){return os_service_status(service)!=OS_UNSTARTED;}
int os_service_failed(enum os_service service){return os_service_status(service)==OS_FAILED;}
int os_service_running(enum os_service service){return os_service_status(service)==OS_READY;}
void os_service_owner(enum os_service service,TaskHandle_t task)
{
    if(service>=OS_SERVICE_COUNT)return;
    for(unsigned i=0;i<SERVICE_OWNERS;++i)if(!service_owner[service][i]){service_owner[service][i]=task;return;}
}
int os_service_open(enum os_service service)
{
    if(service>=OS_SERVICE_COUNT)return -1;
    if(service_class[service]==OS_CORE)return os_service_failed(service)?-1:1;
    unsigned state=OS_UNSTARTED;
    /* The windows start first: the supervisor watches the service from the state's change, and a watched task that
     * never reported stops the renewal. */
    service_opened(service);
    if(atomic_compare_exchange_strong_explicit(&service_state[service],&state,OS_REQUESTED,memory_order_acq_rel,memory_order_acquire)){
        for(unsigned i=0;i<SERVICE_OWNERS;++i)if(service_owner[service][i])xTaskNotifyGive(service_owner[service][i]);
        state=OS_REQUESTED;
    }
    return state==OS_READY?1:state==OS_FAILED?-1:0;
}
void os_service_await(enum os_service service)
{
    while(!os_service_started(service))(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
}
static void service_publish(enum os_service service,enum os_activation state)
{
    /* A core service is running from boot; it can only fail. */
    if(service>=OS_SERVICE_COUNT||(service_class[service]==OS_CORE&&state!=OS_FAILED))return;
    if(state==OS_READY)service_opened(service);
    /* Failed is final: a device fault may be reported while its owner still reports the service ready. */
    unsigned old=atomic_load_explicit(&service_state[service],memory_order_acquire);
    while(old!=OS_FAILED&&!atomic_compare_exchange_weak_explicit(&service_state[service],&old,state,memory_order_acq_rel,memory_order_acquire));
}
void os_service_ready(enum os_service service){service_publish(service,OS_READY);}
void os_service_absent(enum os_service service){service_publish(service,OS_FAILED);}
