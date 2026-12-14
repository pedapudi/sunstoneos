/* Resident service supervision. Active owners report actual bounded progress.
 * A registered blocked owner may instead supply a certificate for its next
 * precise wait and an absolute operation budget within the admitted session.
 * The supervisor accepts only that real wait and a bounded observation period
 * after wake. A failed wait, expired budget or stale active record stops
 * watchdog renewal. */
#include "os.h"
#include "application.h"
#include <stdatomic.h>
#include "sunstone_deadline.h"
#ifdef SUNSTONE_A733_FAULT_PAGE
#include "a733_fault.h"
#endif
uint64_t a733_smp_counter(void);
/* The absolute runtime deadline (apps/board/main.c). The sealed session's
 * board prefix has zero time fields and cannot bound a wait. */
uint64_t board_runtime_deadline_us(void);
/* Windows bound active work and the interval from a wake to its checked
 * result. They are configuration, not board measurements of worst latency. */
static atomic_uint_fast64_t seen[OS_SERVICES];
static _Atomic(TaskHandle_t) blocked_owner[OS_SERVICES];
/* Protected by the kernel critical section, including paired publication. */
static struct { uint64_t deadline,sequence; } blocked[OS_SERVICES];
int board_service_deadline_register(unsigned service)
{
    if(service>=OS_SERVICES||!sunstone_deadline_register())return 0;
    TaskHandle_t self=xTaskGetCurrentTaskHandle(),empty=NULL;
    return atomic_compare_exchange_strong_explicit(&blocked_owner[service],&empty,self,
        memory_order_release,memory_order_relaxed)||empty==self;
}
int board_service_blocked_until(unsigned service,uint64_t deadline)
{
    if(service>=OS_SERVICES)return 0;
    TaskHandle_t owner=atomic_load_explicit(&blocked_owner[service],memory_order_acquire);
    const struct os_session *session=os_session_admitted();
    if(!owner||owner!=xTaskGetCurrentTaskHandle()||!session||
       deadline>board_runtime_deadline_us()||deadline<=a733_smp_counter()/24)return 0;
    /* The caller is the owner, so its slot comes from its task-local pointer, before the lock. */
    const struct sunstone_deadline_slot *slot=sunstone_deadline_self_slot();
    taskENTER_CRITICAL();
    struct sunstone_deadline_record r;
    int ok=sunstone_deadline_slot_record(slot,&r)&&!r.failed&&!r.armed&&r.sequence<UINT64_MAX;
    if(ok){blocked[service].deadline=deadline;blocked[service].sequence=r.sequence+1;}
    taskEXIT_CRITICAL();return ok;
}
/* A wait's certificate (board_service_blocked_until) for an owner that sleeps until wait_end: it wakes there and has
 * its service's window to report, so the operation cutoff is wait_end plus the window, never past cutoff (the caller's
 * own budget or end, which stays hard) or the session's end. A cutoff at wait_end itself would make every expiring wait
 * stale until the owner's next report (resident runs 1797185989290152909-59eef3f7, 1797186464093981957-8017fdc1). */
int board_service_blocked_wait(unsigned service,uint64_t wait_end,uint64_t cutoff)
{
    if(service>=OS_SERVICES)return 0;
    const uint64_t window=service==OS_SERVICE_APPLICATION?os_application_window_us:os_services[service].window_us;
    const uint64_t limit=wait_end>UINT64_MAX-window?UINT64_MAX:wait_end+window,end=board_runtime_deadline_us();
    if(cutoff>end)cutoff=end;
    return board_service_blocked_until(service,limit<cutoff?limit:cutoff);
}
void board_service_progress(unsigned service)
{
    /* Zero means never; the counter is nonzero once the image runs. */
    if(service<OS_SERVICES){
        TaskHandle_t owner=atomic_load_explicit(&blocked_owner[service],memory_order_acquire);
        if(owner){
            /* An unrelated task cannot disguise a stalled admitted owner. */
            if(owner!=xTaskGetCurrentTaskHandle())return;
            taskENTER_CRITICAL();
            blocked[service].deadline=blocked[service].sequence=0;
            sunstone_deadline_owner_progress(owner);
            atomic_store_explicit(&seen[service],a733_smp_counter()/24|1,memory_order_release);
            taskEXIT_CRITICAL();return;
        }
        atomic_store_explicit(&seen[service],a733_smp_counter()/24|1,memory_order_release);
    }
}
/* Why the first service in *first was judged, with its age in microseconds: 1 its blocked wait's record is missing or
 * failed, or the wait's own limit passed; 2 woken or expired from a blocked wait and not back within its window; 3 it
 * has not reported yet; 4 its last report is older than its window. The supervisor's stop record carries them. */
static unsigned stale_reason;
static uint64_t stale_age_us;
/* As os_services_healthy; *first is the first stale service, or else the
 * first silent one. */
static int services_watched(uint64_t now,unsigned *first,unsigned watched)
{
    int pending=0;
    /* The supervisor is the sole reader. The admitted session is sealed for
     * this boot; derive its task set once, outside the steady renewal path.
     * Board service IDs 2..4 are Type-C, power and USB2 (start.c asserts them). */
    static unsigned required;
    if(!required){
        const struct os_session *session=os_session_admitted();
        if(!session){*first=OS_SERVICE_APPLICATION;return 0;}
        required=(1u<<OS_SERVICES)-1;
        if(!a733_board_host_workload(session->board.workload))
            required&=~((1u<<2)|(1u<<3)|(1u<<4));
        /* A service the session does not grant has no task and reports nothing (the grant of each supervised task is
         * declared in apps/os/os-services.h). */
        static const unsigned needs[OS_SERVICES]=OS_SERVICE_GRANTS;
        for(unsigned i=0;i<OS_SERVICES;++i)if(needs[i]&&(session->granted&needs[i])!=needs[i])required&=~(1u<<i);
    }
    for(unsigned i=0;i<OS_SERVICES;++i){
        /* main.c creates these three tasks only for host workloads. Keep
         * their stable service IDs without demanding reports from absent tasks. */
        if(!(required&watched&(1u<<i)))continue;
        if(i==OS_SERVICE_APPLICATION&&(!ss_application.main||os_application_finished()))continue;
        const uint64_t window=i==OS_SERVICE_APPLICATION?os_application_window_us:os_services[i].window_us;
        /* The finite caller publishes only after actual local stop. Its
         * suspended terminal state needs no artificial heartbeat. */
        if(i==OS_SERVICE_NPU&&os_npu_complete())continue;
        TaskHandle_t owner=atomic_load_explicit(&blocked_owner[i],memory_order_acquire);
        if(owner){
            /* A service's owner never changes once set, and a slot never changes owner once bound, so the owner's
             * slot is found once, by a scan outside the lock; every caller that fills the cache stores the same
             * value. Under the lock only the record and the blocked state are read, as a pair. */
            static _Atomic(const struct sunstone_deadline_slot *) owner_slot[OS_SERVICES];
            const struct sunstone_deadline_slot *slot=atomic_load_explicit(&owner_slot[i],memory_order_relaxed);
            if(!slot){
                slot=sunstone_deadline_owner_slot(owner);
                atomic_store_explicit(&owner_slot[i],slot,memory_order_relaxed);
            }
            struct sunstone_deadline_record r;
            taskENTER_CRITICAL();
            uint64_t limit=blocked[i].deadline,sequence=blocked[i].sequence;
            int recorded=sunstone_deadline_slot_record(slot,&r);
            taskEXIT_CRITICAL();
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
        /* A record newer than now comes from another core's later read. */
        if(t<now&&now-t>window){*first=i;stale_reason=4;stale_age_us=now-t;return 0;}
    }
    return pending?-1:1;
}
/* Every required service (the session's set). */
static int services_state(uint64_t now,unsigned *first){return services_watched(now,first,~0u);}
/* The application's supervision window (ss_progress_window); its row of os_services names it. */
uint64_t os_application_window_us=1000000;
int os_services_healthy(uint64_t now)
{unsigned first;return services_state(now,&first);}
/* Supervising task only: why renewal was refused. The supervisor stops at
 * its first refusal, so the value is never reset. */
static uint64_t stop_detail;
#ifdef SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH
/* Immutable diagnostic identity, consumed by the runner before selecting an
 * expected reset: magic, version and the LAST value of the stop the profile
 * ends with, the DEADLINE stop (OS_STOP_STATUS 6 << 12 | OS_STOP_DEADLINE 4).
 * Version 1 ended with the completion stop 0x5000, deleted by power-plan D2. */
__attribute__((used,retain)) const uint64_t os_resident_test_profile[3]={
    UINT64_C(0x3154534554525353),2,0x6004};
#endif
/* Whether completion ends a resident session: always in the stop-on-finish
 * diagnostic, otherwise when the session bounds the application's run (its
 * run description's run time, so the application has a finish time). A
 * bounded session is a bench card boot: its end resets the board, and the
 * card gate returns it to FEL. An unbounded session, a production card boot,
 * continues supervising after completion. The finish time is published before
 * the application starts and never changes. */
static int stops_on_finish(void)
{
#ifdef SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH
    return 1;
#else
    return os_application_finish_by_us()!=0;
#endif
}
/* A bounded session ends through the stop routine (D2), so a renewal that stops is never its completion: a board_live
 * refusal, which bypasses renewal, records 0xfff when no selected service has gone stale. */
static uint64_t resident_stop_detail(void)
{
    if(!stops_on_finish())return stop_detail;
    return stop_detail?stop_detail:0xfff;
}
/* A GPU loss: a GPU fault ended the boot, or the recognizer went silent while
 * it waited for OPEN or for a job's record. The supervisor calls this after
 * board_live's acquire of the board failure, and the recognizer records the
 * session state before its release of that failure, so no renewal pass is
 * needed: after board_fail, supervise() never calls board_resident_renew. */
uint64_t board_resident_stop_detail(void)
{
    unsigned gpu=os_gpu_queue_state();
    if(gpu==2||(gpu==1&&stop_detail==OS_SERVICE_APPLICATION+1))
        return OS_STOP_DETAIL_GPU_LOSS;
    return resident_stop_detail();
}
#include "sunstone_session.h"
const struct ss_run_fact *os_session_run(void);
int os_watchdog_policy(void *supervisor,int running);
/* A session with no end: no run time in its run description (and not the stop-on-finish diagnostic). Read from the
 * sealed session, so it holds from the first supervisor pass, before the application publishes its finish time. */
static int serves_indefinitely(void)
{
#ifdef SUNSTONE_A733_OS_RESIDENT_STOP_ON_FINISH
    return 0;
#else
    const struct ss_run_fact *run=os_session_run();
    return !run||!run->run_us;
#endif
}

struct board_radio;
struct board_radio *os_board_radio(void) __attribute__((weak));
uint32_t board_radio_state(const struct board_radio *) __attribute__((weak));
/* Supervising task only: the failure record of a refused renewal, as the supervisor's board_fail_at value (bits 31:0)
 * and caller (bits 63:32). The value is the stopped service's own state where it has one (the radio's and the
 * network's: board_radio_state); the caller word is the reason (services_state) in bits 31:28 and the age in
 * milliseconds, saturated, in bits 27:0. */
uint64_t board_resident_stop_record(void)
{
    const uint64_t service=stop_detail?stop_detail-1:OS_SERVICES;
    const uint32_t value=(service==OS_SERVICE_RADIO||service==OS_SERVICE_NETWORK)&&os_board_radio&&board_radio_state?
        board_radio_state(os_board_radio()):0;
    const uint64_t ms=stale_age_us/1000;
    return value|(uint64_t)((uint32_t)(stale_reason&15u)<<28|(uint32_t)(ms<0xfffffffu?ms:0xfffffffu))<<32;
}
/* Supervising task only: renewal while the watched services report within their windows. 1 renewed or not yet due, 0
 * refused, -1 a watched service has not reported yet; *first names the service behind 0 or -1. */
static int renew(void *supervisor,uint64_t now,unsigned watched,unsigned *first)
{
    static uint64_t renewed;
#ifdef SUNSTONE_A733_FAULT_PAGE
    /* A core in the EL3 fault handler has marked its byte; that core may be
     * parked with services that still report. One relaxed load: the byte is
     * the only datum, and the next 20 ms pass sees a later store. */
    if(__atomic_load_n(&a733_fault_pending,__ATOMIC_RELAXED))return 0;
#endif
    /* services_state names a service only when one is stale or silent; a fault byte or a failed reload names none. */
    const int healthy=services_watched(now,first,watched);
    if(healthy!=1)return healthy;
    if(renewed&&now-renewed<OS_RENEW_US)return 1;
    if(os_watchdog_reload(supervisor)!=1)return 0;
    renewed=now;return 1;
}
/* apps/os/cpu-return.c, linked in every OS image. Weak: the host models of this supervisor link no stop. */
extern int os_stop_deadline_request(void) __attribute__((weak));
/* Supervising task only. */
int board_resident_renew(void *supervisor,uint64_t first_expiry)
{
    const uint64_t ticks=a733_smp_counter(),now=ticks/24;
    unsigned first=OS_SERVICES;
    const int r=renew(supervisor,now,~0u,&first);
    /* Services start after the supervisor's first pass. Until each has
     * reported once, renewal waits and the loader's first expiry bounds
     * startup. Records never return to zero, so this precedes any renewal. */
    if(r<0&&ticks<first_expiry)return 1;
    if(r!=1){if(first<OS_SERVICES)stop_detail=first+1;return 0;}
    /* Every service the session granted has reported, USB0's console among them, so the host can reach this OS: from
     * here a session with no end is serving, and a hang of it boots the card again instead of entering FEL
     * (docs/designs/card-boot.md, rule 3). A bounded session's hang keeps the warm path to FEL and its record. */
    if(serves_indefinitely()&&os_watchdog_policy(supervisor,1)!=1)return 0;
    /* A bounded session (its application has a finish time) ends through the stop routine (power-plan D2), once the
     * selected services report: when its application finishes, or one application window before the finish time, so
     * the application, told by ss_stop_requested, finishes inside the window it declared before the finish time fails
     * it; at the finish time itself when the run is no longer than the window, so the run is not cut short before it
     * starts. The finish time is published as the run starts (apps/os/application.c), which this pass first sees within
     * one supervisor period. */
    static uint64_t run_seen;
    const uint64_t finish=os_application_finish_by_us(),window=os_application_window_us;
    if(finish&&!run_seen)run_seen=now;
    const uint64_t stop_at=!finish?0:finish>window&&finish-window>run_seen?finish-window:finish;
    if(stops_on_finish()&&(os_application_succeeded()||(stop_at&&now>=stop_at))&&os_stop_deadline_request)
        (void)os_stop_deadline_request();
    return 1;
}
/* Supervising task only, in a halt's quiet state (apps/os/cpu-return.c): the owners a halt keeps are the PMIC, USB0 and
 * thermal monitoring; every other service has stopped and reports nothing. Renewal follows those three exactly as
 * board_resident_renew follows the session's set, so a halted board whose USB0 or thermal owner stops is reset. */
/* BOARD_SERVICE_PMIC and BOARD_SERVICE_USB0 (apps/board/application.h, checked by apps/os/start.c), and thermal. */
#define HALT_SERVICES ((1u<<0)|(1u<<1)|(1u<<OS_SERVICE_THERMAL))
int board_resident_halt_renew(void *supervisor)
{
    unsigned first=OS_SERVICES;
    const int r=renew(supervisor,a733_smp_counter()/24,
        HALT_SERVICES,&first);
    /* A halt can come before a kept owner's first report (an application that finishes as USB0 starts): until it
     * reports, renewal waits without renewing, and the armed watchdog bounds an owner that never does. */
    if(r<0)return 1;
    if(r!=1){if(first<OS_SERVICES)stop_detail=first+1;return 0;}
    return 1;
}
