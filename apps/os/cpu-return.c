/* One finite staged CPU recognition. Service callbacks run on their existing
 * owners. Only the final per-core terminal stops the scheduler context. */
#include "cpu-return.h"
#include "os-task.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_task_capacity.h"
#include "cpu-return-step.h"
#include "quiesce.h"
#include "sunstone_wifi_credential.h"
#include "cpu-return-el0.h"
#include "application.h"
#include "os.h"
#include "../board/application.h"
#include "cpu-return-runtime.h"
#include "a733_usb_platform.h"
#include "platform.h"
#include "sunstone_crumb.h"
#include "cached.h"
#include <string.h>
#include "npu.h"
#include "a733_mmio.h"
/* The host arms WDT0 in this mode before launch, waits for the session
 * length plus one interval, and reads the breadcrumbs at this address after a
 * watchdog reset (apps/os/cpu-return-host.py). Version 3: the session carries
 * its length (the board prefix's lifetime_seconds), so the last word, which
 * held a compiled length in version 2, is zero. */
__attribute__((used,retain)) const uint64_t os_cpu_return_watchdog[5]={
    UINT64_C(0x31544457534f5243),3,SUNSTONE_CRUMB_WATCHDOG_MODE,SUNSTONE_CRUMB_RTC,0
};
static atomic_uint closing,thermal_done,pmic_done,ready;
static atomic_uint_fast64_t return_since_us;
/* A resident stop: its target (os_stop_request), the deadline of the class being stepped (0 in a halt's quiet state),
 * the secondary cores parked (1 << core) and the halt's quiet state. */
static atomic_uint target,parked,halted;
static atomic_uint_fast64_t stop_deadline;
/* Failure return (docs/designs/failure-return.md). failing: a failure claimed
 * the return, so the same stop sequence runs as for success and the first
 * failure leaves with it. prefail: that failure came before the scheduler
 * started, when no service task has run and nothing needs stopping. */
static atomic_uint failing,prefail;
static atomic_uint_fast64_t failing_since_us;
static StaticTask_t terminal_state[8];
SS_LINKED_TASKS(terminal, terminal_state);
static TaskHandle_t terminal_handle[8];
/* The site is the detail; the caller symbolizes the failing check. */
__attribute__((noinline)) static _Noreturn void fail(unsigned detail)
{board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_CPU_RETURN<<12|(detail&0xfff),0,__builtin_return_address(0));platform_exit(detail);}
/* The cutoff failure says what the session was waiting on: the value is the application's latest progress site (the
 * return address of its last ss_progress call) and the auxiliary field of the site holds the unmet NPU retirement
 * conditions (os_npu_retirement_state, 15 bits; zero for a session that does not grant the NPU).
 * An application that never entered waited for its devices (main_entry): the value is then the USB host's state, the
 * Type-C and platform stage (os_usb_host_state, apps/os/client.c host_stop_value), and the aux the controller's attachment:
 * its startup phase and the root port's PORTSC (os_usb_host_attach). The detail stays 0x73c, whose value reaches the breadcrumb words (FAR) without a return:
 * as application detail 0x750 the exit's own board failure replaced it (run 1797229142884779202-aed0eef7). */
__attribute__((noinline)) static _Noreturn void fail_cutoff(void)
{
    uint32_t os_usb_host_state(void),os_usb_host_attach(void);
    const int waiting=os_application_entry_waiting();
    unsigned aux=waiting?os_usb_host_attach()&0x7fffu:os_granted(OS_GRANT_NPU)?os_npu_retirement_state()&0x7fffu:0;
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_CPU_RETURN<<12|0x73c|(uint32_t)aux<<16,
        waiting?os_usb_host_state():os_application_progress_site(),__builtin_return_address(0));
    platform_exit(0x73c);
}
/* A session that grants the GPU retires its linear queue in the return phase, which takes up to 2 s of the reserve
 * (apps/os/gpu.c); every other session's return phase starts at the ordinary cutoff. */
static int gpu_granted(void){return !!(os_session_devices()&SS_DEVICE_GPU);}
static uint64_t completion_cutoff(void)
{
    if(gpu_granted())return (board.session.deadline_us-(OS_CPU_RETURN_RESERVE_US-2000000))*24;
    return os_cpu_return_cutoff();
}
/* A refusal records why: board_live_refusal() bits, bit 31 for the last
 * 10 ms before the deadline, and the deadline in seconds in the site. */
__attribute__((noinline)) static void bounded(void)
{
    const int late=a733_smp_counter()/24>=board.session.deadline_us-10000;
    const unsigned npu_line=atomic_load_explicit(&os_npu_first_failure.ready,memory_order_acquire)==2?os_npu_first_failure.site&0xfffu:0;
    const unsigned detail=os_cpu_return_bounded_detail(atomic_load_explicit(&board.fatal,memory_order_acquire),a733_smp_counter()/24,
        atomic_load_explicit(&board.live_until,memory_order_acquire),board.session.deadline_us,late,npu_line);
    if(!detail)return;
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_CPU_RETURN<<12|0x736|(uint32_t)((board.session.deadline_us/1000000)&0x7fff)<<16,
        board_live_refusal()|(late?1u<<31:0),__builtin_return_address(0));
    platform_exit(detail);
}
uint64_t os_cpu_return_cutoff(void)
{return (board.session.deadline_us-OS_CPU_RETURN_RESERVE_US)*24;}
uint64_t os_stop_deadline_us(void)
{
    if(!os_returning())return atomic_load_explicit(&stop_deadline,memory_order_acquire);
    uint64_t since=atomic_load_explicit(&return_since_us,memory_order_acquire);
    if(!since||board.session.deadline_us<=10000)return 0;
    uint64_t limit=since+OS_FAILURE_RETURN_US,session=board.session.deadline_us-10000;
    return limit<session?limit:session;
}
static uint64_t return_lock_deadline(void *unused)
{(void)unused;return os_stop_deadline_us();}
static int return_pin_now(void *context,uint64_t *now)
{
    struct a733_native_usb *p=context;
    if(!a733_counter_clock_now(&p->counter,now))return 0;
    uint64_t deadline=os_stop_deadline_us();
    return !deadline||*now<deadline;
}
int os_stop_requested(void){return atomic_load_explicit(&closing,memory_order_acquire);}
enum os_stop_target os_stop_target(void)
{
    if(!os_stop_requested())return OS_STOP_NONE;
    if(os_returning())return OS_STOP_RETURN;
    return (enum os_stop_target)atomic_load_explicit(&target,memory_order_acquire);
}
/* The thermal owner at a CRITICAL reading (apps/os/thermal.c): the reading starts a stop, the resident lifetime's
 * recorded as thermal or the returning lifetime's failure return, and 1 means the thermal task, the CPU clock owner's
 * only caller, is to keep stepping that owner until its close is done. 0 with no CPU clock grant, a close already done,
 * or no stop running: the thermal fault then ends the session as before. */
int os_stop_critical(uint32_t site,uint32_t value,const void *caller)
{
    const int stopping=os_returning()?os_cpu_return_owner_failure(site,value,caller):os_stop_request(OS_STOP_THERMAL);
    return os_granted(OS_GRANT_CPU_CLOCK)&&!os_cpu_return_clock_done()&&(stopping||os_stop_requested());
}
int os_stop_deadline_request(void){return os_stop_request(OS_STOP_DEADLINE);}
int os_stop_resident(void){return !os_returning()&&atomic_load_explicit(&target,memory_order_acquire)!=OS_STOP_NONE;}
int os_stop_halted(void){return atomic_load_explicit(&halted,memory_order_acquire);}
/* Whether os_stop_request would take T now: no stop yet, or a halt that a reboot or a CRITICAL reading follows. */
int os_stop_acceptable(enum os_stop_target t)
{
    if(board_session_lifetime()!=A733_LIFETIME_RESIDENT||t<OS_STOP_REBOOT||t>OS_STOP_HALT)return 0;
    const unsigned now=atomic_load_explicit(&target,memory_order_acquire);
    return now==OS_STOP_NONE||(now==OS_STOP_HALT&&(t==OS_STOP_REBOOT||t==OS_STOP_REBOOT_USB||t==OS_STOP_THERMAL));
}
int os_stop_request(enum os_stop_target t)
{
    /* The resident lifetime only: the returning lifetime has its own stop, and the supervised lifetime's supervisor steps
     * none (apps/os/main.patch supervise). */
    if(board_session_lifetime()!=A733_LIFETIME_RESIDENT||t<OS_STOP_REBOOT||t>OS_STOP_HALT)return 0;
    /* The target first, then the stop: a reader that sees closing (os_stop_target) sees its target. In a resident
     * session nothing else sets closing (os_cpu_return_begin and failure_claim are the returning lifetime's). */
    unsigned none=OS_STOP_NONE;
    if(atomic_compare_exchange_strong_explicit(&target,&none,t,memory_order_acq_rel,memory_order_acquire)){
        atomic_store_explicit(&closing,1,memory_order_release);
    }else{
        /* A halt takes a later reboot, a CRITICAL reading or its bounded session's finish time; the classes it has
         * already stopped stay done (apps/os/quiesce.h). */
        unsigned halt=OS_STOP_HALT;
        if(t==OS_STOP_HALT||
           !atomic_compare_exchange_strong_explicit(&target,&halt,t,memory_order_acq_rel,memory_order_acquire))return 0;
    }
    /* The supervisor (board.handles[7]) takes the stop at its next wake: this notification, not its 20 ms period. */
    if(board.handles[7])xTaskNotifyGive(board.handles[7]);
    return 1;
}
/* Task-context gates retain the original NPU fault. The EL3 terminal calls
 * ready() after selecting its Secure Device stack; its health read stays
 * side-effect free because breadcrumb SVC is not available at EL3. */
int os_cpu_return_devices_ready(void)
{return os_npu_retirement_check();}
int os_cpu_return_ready(void)
{
    if(!atomic_load_explicit(&ready,memory_order_acquire))return 0;
    /* Before the scheduler no service task has run, so no device was opened. */
    if(atomic_load_explicit(&prefail,memory_order_acquire))return 1;
    if(os_granted(OS_GRANT_NPU)&&!os_npu_complete())return 0;
    return 1;
}
/* A resident stop's end of a secondary core: interrupts masked, its timers and its GIC group off, so it takes no
 * interrupt and writes no breadcrumb again, and WFI. The core stays at EL1 (an EL3 entry would mark the fault page,
 * apps/os/services.c board_resident_renew) until the reset or the removal of power. */
static _Noreturn void park_core(unsigned core)
{
    __asm__ volatile("msr daifset,#15\n msr cntp_ctl_el0,xzr\n msr cntv_ctl_el0,xzr\n msr icc_igrpen1_el1,xzr\n dsb sy\n isb"
        :::"memory");
    atomic_fetch_or_explicit(&parked,1u<<core,memory_order_release);
    for(;;)__asm__ volatile("wfi":::"memory");
}
static void terminal(void *argument)
{
    unsigned core=(unsigned)(uintptr_t)argument;
    if(ulTaskNotifyTake(pdTRUE,portMAX_DELAY)!=1||portGET_CORE_ID()!=core)fail(0x737);
    if(!os_returning()){if(!core)fail(0x737);park_core(core);}
    if(!os_cpu_return_devices_ready()||!os_cpu_return_ready())fail(0x737);
    sunstone_crumb(SUNSTONE_CRUMB_TERMINAL,core);
    a733_qualification_worker_done(core);
}
int os_cpu_return_task_privileged(void (*entry)(void *),void *argument)
{(void)argument;return entry==terminal;}
static enum os_quiesce_result pmic_quiesce_step(struct os_quiesce *q)
{
    if(atomic_load_explicit(&pmic_done,memory_order_acquire))return OS_QUIESCE_DONE;
    xTaskNotifyGive(board.handles[0]);return os_quiesce_result(q);
}
static struct os_quiesce pmic_quiesce={.owner=OS_QUIESCE_PMIC_OWNER,
    .order=OS_QUIESCE_PMIC,.step=pmic_quiesce_step};
int os_cpu_return_pmic_fault(uint32_t site,uint32_t value,const void *caller)
{return os_quiesce_fault(&pmic_quiesce,site,value,caller);}
static enum os_quiesce_result terminal_quiesce_step(struct os_quiesce *q)
{
    if(!os_quiesce_drained_before(OS_QUIESCE_TERMINALS))return OS_QUIESCE_FAULT;
    (void)q;
    return OS_QUIESCE_DONE;
}
static struct os_quiesce terminal_quiesce={.owner=OS_QUIESCE_TERMINAL_OWNER,
    .order=OS_QUIESCE_TERMINALS,.step=terminal_quiesce_step};
int os_cpu_return_start(void)
{
    /* Every lifetime registers the PMIC and terminal owners and creates the terminals: a resident stop parks the
     * secondary cores with them. Only the returning lifetime checks its deadline. Every image registers the radio
     * owner's quiesce and the USB host's and Type-C's retirement (apps/os/client.c usb_return_poll), so any workload
     * the session decode computed from the device grant can return. */
    if(!os_returning())goto owners;
    if(board.session.deadline_us<=OS_CPU_RETURN_RESERVE_US+10000)return 0;
owners:
    providers.shared.locks.deadline=SS_STACK_BIND(a733_platform_locks.deadline,return_lock_deadline);
    providers.shared.pin_native.locks.now=SS_STACK_BIND(a733_pin_lock.now,return_pin_now);
    SS_STACK_TARGET(os_quiesce.step,pmic_quiesce_step);
    SS_STACK_TARGET(os_quiesce.step,terminal_quiesce_step);
    if(!os_quiesce_register(&pmic_quiesce)||!os_quiesce_register(&terminal_quiesce))return 0;
    for(unsigned c=0;c<8;++c){
        terminal_handle[c]=os_guarded_task_create_affinity(terminal,"os-cpu-return",1024,(void *)(uintptr_t)c,
            configMAX_PRIORITIES-1,&terminal_state[c],(UBaseType_t)1<<c);
        if(!terminal_handle[c])return 0;
    }
    return 1;
}
/* The recognizer is the sole producer. Its parallel adapter has already
 * collected every job and every worker's explicit terminal acknowledgment. */
void os_cpu_return_begin(const uint8_t *text,size_t bytes)
{
    if((!text&&bytes)||bytes>os_application_result_capacity()||os_stop_requested()||
       a733_smp_counter()>=completion_cutoff())fail(0x738);
    if(gpu_granted()&&!os_gpu_return_ready())fail(0x740);
    if(!os_cpu_return_devices_ready())fail(0x741);
    const struct ss_result *result=os_application_result();
    if(result->magic!=SS_RESULT_MAGIC||result->status!=SS_RESULT_FINISHED||result->payload_bytes!=bytes)fail(0x738);
    sunstone_crumb(SUNSTONE_CRUMB_OUTPUT,(uint32_t)bytes);
    unsigned none=0;
    if(!atomic_compare_exchange_strong_explicit(&closing,&none,1,memory_order_acq_rel,memory_order_acquire))fail(0x738);
}
int os_cpu_return_failing(void){return atomic_load_explicit(&failing,memory_order_acquire);}
int os_cpu_return_prescheduler_requested(void){return atomic_load_explicit(&prefail,memory_order_acquire);}
/* Interrupts and priorities open on this core: the scheduler can still run a
 * task here, and a pinned terminal can take the core. */
static int core_can_schedule(void)
{
    uint64_t daif,mask;
    __asm__ volatile("mrs %0,daif\n mrs %1,icc_pmr_el1":"=r"(daif),"=r"(mask)::"memory");
    return !(daif&0x80)&&mask>portMAX_API_PRIORITY_MASK;
}
extern volatile uint8_t ucPrimaryCoreInitDoneFlag;
/* Claim the return for the first failure. The caller has recorded the
 * breadcrumb. Returns 1 when the board returns to the ROM (after the
 * scheduler) or when a claimed return is already running, and does not return
 * to a caller before the scheduler. Returns 0 when the failure keeps its
 * watchdog ending. Device failures never claim a return: their owners retain
 * resources that only the watchdog reset releases. */
static int failure_claim(unsigned context,uint32_t site,uint64_t value,const void *caller)
{
    if(atomic_load_explicit(&failing,memory_order_acquire))return 1;
    /* A retained device failure already closed admission: only the watchdog ends it. */
    if(atomic_load_explicit(&board.fatal,memory_order_acquire))return 0;
    unsigned none=0;
    const int before_scheduler=xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED;
    if(before_scheduler){
        /* Core 0 before it releases the other cores: all of them wait in the
         * start sequence and take the terminal without a task. */
        if(portGET_CORE_ID()||ucPrimaryCoreInitDoneFlag||a733_smp_counter()>=completion_cutoff())return 0;
    }else{
        if(a733_smp_counter()>=completion_cutoff())return 0;
    }
    if(!atomic_compare_exchange_strong_explicit(&closing,&none,1,memory_order_acq_rel,memory_order_acquire))return 0;
    struct ss_failure record={.magic=SS_FAILURE_MAGIC,.version=SS_FAILURE_VERSION,
        .context=before_scheduler?SS_FAILURE_STARTUP:context,.value=value,.caller=(uintptr_t)caller,
        .core=(uint32_t)portGET_CORE_ID(),.site=site,.counter=a733_smp_counter()};
    atomic_store_explicit(&failing_since_us,a733_smp_counter()/24,memory_order_release);
    /* An application task calls this at EL0: only EL1 code, which runs before
     * the scheduler, may read the monitor's epoch. */
    uint64_t epoch=board.session.epoch;
    if(!epoch&&before_scheduler)epoch=a733_cached_runtime[0].epoch;
    os_application_failed(&record,epoch,board.session.generation);
    /* The host validates the NPU stop report of every failure return of a session that grants the NPU. Before the
     * scheduler no NPU task can run, so a service that has not run (a refusal
     * in os_npu_start, or a failure before it) publishes that nothing was
     * started. After the scheduler started, the service's own client publishes
     * the report when it stops; a bootstrap task that has not run yet could still
     * power the NPU, so no such report is made here. The session may not be decoded yet, so the report is published
     * whatever it grants; the host reads it only for a session that grants the NPU. */
    if(before_scheduler)os_npu_report_unstarted(epoch,board.session.generation);
    atomic_store_explicit(&failing,1,memory_order_release);
    /* The claim also runs where the task API is not legal (the unexpected-interrupt handler with interrupts masked, the SVC handler of
     * ss_fail, the EL0 fault stub), so it only publishes `failing`; the supervisor, a task, drives registered owner steps. */
    if(!before_scheduler)return 1;
    atomic_store_explicit(&prefail,1,memory_order_release);
    atomic_store_explicit(&ready,1,memory_order_release);
    sunstone_crumb(SUNSTONE_CRUMB_CLOSE,0);
    a733_qualification_worker_done(0);
}
/* Synchronous exceptions from an application task at EL0 (docs/designs/
 * failure-return.md). The EL1 vector calls os_cpu_return_el0_try
 * (apps/os/cpu-return-el0.S), which admits the exception, abandons the faulting
 * context (its stack pointer and registers may be corrupt, and the kernel stack
 * is not used) and returns the task to EL0 in the function below on a reserved
 * stack. A fault that is not admitted ends at the watchdog. */
/* Runs at EL0 on the faulting task, in place of the faulting instruction: the
 * same claim as ss_fail, with the ESR class as the detail, the low ESR syndrome
 * bits as the site's auxiliary field, the faulting address as the value and
 * ELR_EL1 as the caller. The task never runs application code again. The
 * address is meaningful only for instruction aborts, data aborts and PC
 * alignment faults. */
__attribute__((noinline)) _Noreturn void os_cpu_return_el0_fault(uint64_t esr,uint64_t far,uint64_t elr)
{
    const uint32_t site=os_cpu_return_el0_site(esr);
    const uint64_t value=os_cpu_return_el0_value(esr,far);
    board_fail_note(site,(uint32_t)value,(const void *)(uintptr_t)elr);
    if(!failure_claim(SS_FAILURE_FAULT,site,value,(const void *)(uintptr_t)elr))board_fail(NULL);
    for(;;)vTaskSuspend(NULL);
}
/* An application failure (ss_fail) takes the failure return in any phase. */
int os_cpu_return_failure(uint32_t site,uint32_t value,const void *caller)
{
    if(((site>>12)&15u)!=SUNSTONE_CRUMB_FAIL_APPLICATION)return 0;
    /* The failure that starts the return also keeps a breadcrumb: when the return itself then fails, LAST is replaced
     * by the return's own stop, and only this record says what started it (entry 1797235416693230803-b0d50def). */
    if(!atomic_load_explicit(&failing,memory_order_acquire)&&!atomic_load_explicit(&closing,memory_order_acquire))
        board_fail_note(site,value,caller);
    return failure_claim(SS_FAILURE_RUNNING,site,value,caller);
}
/* Unlike a device failure, which retains resources that only the watchdog reset releases, an owner whose wait failed
 * still holds a device it can stop: it is not parked, so its registered quiesce step runs in the return. */
int os_cpu_return_owner_failure(uint32_t site,uint32_t value,const void *caller)
{
    if(atomic_load_explicit(&closing,memory_order_acquire)&&!atomic_load_explicit(&failing,memory_order_acquire))return 0;
    board_fail_note(site,value,caller);
    if(xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED||!core_can_schedule())return 0;
    return failure_claim(SS_FAILURE_RUNNING,site,value,caller);
}
/* platform_panic and the unexpected-interrupt path: a software-detected
 * fault on a core that can still run. A fault with interrupts or priorities
 * masked, in a critical section or in an interrupt, cannot be handed to a
 * terminal task, and keeps its watchdog ending. */
int os_cpu_return_panic(const char *file,unsigned line,const void *caller)
{
    const uint32_t site=SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|(line&0xfffu);
    if(atomic_load_explicit(&failing,memory_order_acquire)||atomic_load_explicit(&closing,memory_order_acquire))return 0;
    /* Note the file and the caller before the masked-context exit below, so a panic with the mask raised, which
     * ends with the watchdog, still leaves the source file and return address in the breadcrumbs. */
    board_fail_note(site,(uint32_t)(uintptr_t)file,caller);
    if(xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED&&!core_can_schedule())return 0;
    return failure_claim(SS_FAILURE_FAULT,site,(uint32_t)(uintptr_t)file,caller);
}
/* An interrupt nothing owns, taken by a running core. The caller masked the
 * source. The interrupted task reaches its terminal after this handler. */
int os_cpu_return_unexpected_interrupt(unsigned interrupt,const void *caller)
{
    const uint32_t site=SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|(0x800u|(interrupt&0x7ffu));
    if(xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED||
       atomic_load_explicit(&failing,memory_order_acquire)||atomic_load_explicit(&closing,memory_order_acquire))return 0;
    board_fail_note(site,interrupt,caller);
    return failure_claim(SS_FAILURE_FAULT,site,interrupt,caller);
}
void os_cpu_return_thermal_done(void)
{sunstone_crumb(SUNSTONE_CRUMB_THERMAL_DONE,0);atomic_store_explicit(&thermal_done,1,memory_order_release);}
/* Called at the top of the sole PMIC owner loop, before another service step. */
void os_cpu_return_pmic(void)
{
    if(!os_quiesce_requested(&pmic_quiesce))return;
    struct a733_native_usb *p=&providers.shared;
    unsigned fault=0;
    if(p->pmic.held||p->pmic.retained||p->pmic.failed||p->pmic.active!=A733_PMIC_REQUESTS||
       atomic_load_explicit(&p->locks.retained,memory_order_acquire))fault=0x739;
    for(unsigned i=0;!fault&&i<A733_PMIC_REQUESTS;++i)
        if(p->pmic.slots[i].state||p->pmic.slots[i].borrow.id)fault=0x73a;
    if(!fault&&(xSemaphoreGetMutexHolder(p->locks.mutex[0])||xSemaphoreGetMutexHolder(p->locks.mutex[1])))fault=0x73b;
    if(fault){
        (void)os_cpu_return_pmic_fault(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_PMIC<<12|fault,
            fault,SUNSTONE_CRUMB_HERE());
    }else{
        sunstone_crumb(SUNSTONE_CRUMB_PMIC_STOP,0);
        atomic_store_explicit(&pmic_done,1,memory_order_release);
        os_quiesce_complete(&pmic_quiesce);
    }
    for(;;)vTaskSuspend(NULL);
}
extern void os_radio_watch(void) __attribute__((weak));
void os_cpu_return_supervise(void)
{
    bounded();
    /* Live and before the deadline: restart WDT0. fail() never returns, and a
     * stalled supervisor stops the restarts, so WDT0 resets one interval later. */
    sunstone_watchdog_restart();
    if(!os_stop_requested()){
        /* The radio's stall watch (apps/os/radio.c), in images with the radio station. */
        if(os_radio_watch)os_radio_watch();
        uint64_t cutoff=os_cpu_return_cutoff();
        /* The recognizer starts this phase before its original cutoff, after
         * every inference worker stopped. Recognition itself gets no extension. */
        if(os_gpu_return_started())cutoff=completion_cutoff();
        if(a733_smp_counter()>=cutoff)fail_cutoff();
        return;
    }
    uint64_t now=a733_smp_counter()/24;
    uint64_t since=atomic_load_explicit(&return_since_us,memory_order_acquire);
    if(!since){
        since=os_cpu_return_failing()?atomic_load_explicit(&failing_since_us,memory_order_acquire):now;
        atomic_store_explicit(&return_since_us,since,memory_order_release);
    }
    SS_STACK_TARGET(os_quiesce.note,board_fail_note);
    if(os_cpu_return_expired(now,since,OS_FAILURE_RETURN_US)){
        os_quiesce_expire();os_quiesce_note_faults(board_fail_note);fail(0x742);}
    if(os_quiesce_step(board_fail_note)!=OS_QUIESCE_DONE)return;
    /* The readiness task never calls USB0 startup. Constructors
     * alone cannot acquire USB ownership or invoke controller callbacks. */
    const struct a733_native_usb *p=&providers.shared;
    if(p->usb_step||atomic_load_explicit(&p->usb_prepared,memory_order_acquire)||
       p->usb.wrote||p->usb.writes_attempted||p->usb.token.id||p->usb_rail.id||p->usb_power.provider)fail(0x73d);
    for(unsigned i=0;i<4;++i)if(p->usb_request[i].id)fail(0x73e);
    atomic_store_explicit(&ready,1,memory_order_release);
    /* The supervisor is pinned to CPU0. Notify it last so its higher-priority
     * terminal cannot preempt publication to the other seven CPUs. */
    if(portGET_CORE_ID()!=0)fail(0x73f);
    sunstone_crumb(SUNSTONE_CRUMB_CLOSE,0);
    for(unsigned c=1;c<8;++c)xTaskNotifyGive(terminal_handle[c]);
    xTaskNotifyGive(terminal_handle[0]);
    for(;;)vTaskSuspend(NULL);
}
/* The resident stop (power-plan D1). The supervisor steps it on each pass; nothing here waits. */
extern int os_watchdog_reload(void *supervisor);
extern int board_resident_halt_renew(void *supervisor);
struct board_radio;
extern struct board_radio *os_board_radio(void) __attribute__((weak));
extern uint32_t board_radio_state(const struct board_radio *) __attribute__((weak));
static uint64_t class_since,class_bound,renewed,park_since;
static unsigned class_at=~0u,class_ceiling,overran,parking;
static uint64_t drain_since;
/* USB0 (apps/os/usb0.c) and its console (apps/os/console.c). */
extern int os_usb0_sending(void);
#include "console.h"
#include "sunstone_session.h"
/* The host's last reply has left: the console holds no command or status and USB0 no frame. The wait for it is bounded
 * by one bulk wait and one transfer of the host (SS_HOST_CONSOLE_WAIT_MS each), as a console command's own host bound
 * (apps/os/console.c CONSOLE_HOST_GONE_US). A session without USB0 has nothing to drain. */
#define STOP_REPLY_US (2u*1000u*SS_HOST_CONSOLE_WAIT_MS)
static int reply_drained(void){return !os_granted(OS_GRANT_USB0)||(os_console_idle()&&!os_usb0_sending());}
/* WDT0 is restarted every OS_RENEW_US while the stop is inside its bound, as board_resident_renew does outside it. */
static int stop_renew(void *supervisor,uint64_t now)
{
    if(renewed&&now-renewed<OS_RENEW_US)return 1;
    if(os_watchdog_reload(supervisor)!=1)return 0;
    renewed=now;return 1;
}
/* The secondary cores' terminals (park_core); each takes its core at the highest priority. */
static void park_secondaries(uint64_t now)
{
    if(parking)return;
    parking=1;park_since=now;
    for(unsigned c=1;c<8;++c)xTaskNotifyGive(terminal_handle[c]);
}
static int secondaries_parked(void){return atomic_load_explicit(&parked,memory_order_acquire)==0xfeu;}
/* The stop record's words beyond LAST's 12-bit detail, for the EL3 stop to store beside LAST (boot.patch
 * resident_reset): EL1 has no mapping of the RTC words, and the call carries one 64-bit detail. Core 0 writes it, cleans
 * it to the point of coherency and makes the call on the same core. */
struct os_stop_record os_stop_record;
static void stop_record(void)
{
    os_stop_record.faulted=os_quiesce_faulted();
    os_stop_record.radio=os_board_radio&&board_radio_state&&os_board_radio()?board_radio_state(os_board_radio()):0;
    os_stop_record.magic=OS_STOP_RECORD_MAGIC;
    __asm__ volatile("dc civac,%0\n dsb sy"::"r"(&os_stop_record):"memory");
}
/* The status LED in a halt, which "slowly flashes" (the owner, power-plan D1): PL7, active high (docs/board-wiring.md), on
 * and off for 1 s each (0.5 Hz, chosen), stepped by the supervisor's pass. The lease expects PL7 as it is at reset, IO
 * disabled (function 15, pull 0, drive 1: A733 User Manual V1.00 18.14.7.2, 18.14.7.5, 18.14.7.6), and the manager
 * checks the bank's present outputs against the session's bank-L latch before it writes PL_DAT (drivers/pinctrl/
 * a733_pins.c latch_consistent). Whether boot0 leaves PL7 or PL_DAT at reset on a card boot is unknown; a pin found
 * otherwise is refused, not guessed at. A refusal is logged and the halt goes on dark. A busy pin lock is tried again on
 * the next pass; the 1 ms lock bound is chosen to keep the pass short. DCDC1 also feeds the LED through R85
 * (docs/pwm.md), so the off half is dimmer, not necessarily dark. */
#define LED_OWNER UINT64_C(0x4c45445f504c3700)   /* "LED_PL7" */
#define LED_HALF_US 1000000u
#define LED_LOCK_US 1000u
extern void os_log_milestone(const char *event) __attribute__((weak));
static struct a733_pin_lease_banked led;
static unsigned led_state,led_level;   /* led_state: 0 not leased, 1 flashing, 2 refused */
static uint64_t led_since;
static void led_note(const char *event){if(os_log_milestone)os_log_milestone(event);}
static void halt_led(void)
{
    uint64_t now=0;
    if(led_state==2||a733_counter_clock_now(&providers.shared.counter,&now)!=1)return;
    enum a733_pins_result r;
    if(!led_state){
        const struct a733_pin_request_banked q={.bank=A733_PIN_L,.pin=7,.expected={15,0,1},.desired={1,0,1},.output_value=1};
        r=a733_pins_acquire_banked(&providers.shared.pins,LED_OWNER,&q,1,&led,now+LED_LOCK_US);
        if(r==A733_PINS_BUSY)return;
        if(r!=A733_PINS_OK){led_state=2;led_note(r==A733_PINS_CONFLICT?"halt LED PL7 refused: not at reset":
            "halt LED PL7 refused");return;}
        led_state=1;led_level=1;led_since=now;led_note("halt LED PL7 flashing");return;
    }
    if(now-led_since<LED_HALF_US)return;
    r=a733_pins_write_outputs(&providers.shared.pins,&led,A733_PIN_L,UINT32_C(1)<<7,led_level?0:UINT32_C(1)<<7,
        now+LED_LOCK_US);
    if(r==A733_PINS_BUSY)return;
    if(r!=A733_PINS_OK){led_state=2;led_note("halt LED PL7 write failed");return;}
    led_level^=1u;led_since=now;
}
int os_stop_supervise(void *supervisor)
{
    /* A device failure closed admission: the failure's watchdog ending, as outside a stop. */
    if(atomic_load_explicit(&board.fatal,memory_order_acquire))return 0;
    const uint64_t now=a733_smp_counter()/24;
    const enum os_stop_target t=os_stop_target();
    const int halt=t==OS_STOP_HALT;
    /* Only a reboot keeps the running policy word: if its stop hangs, WDT0's reset still boots the card, which is where
     * the reboot goes. Every other target ends serving (FEL, a deadline, a CRITICAL reading, a halt awaiting power-off),
     * so a hang in it takes the gate's warm path to FEL (apps/os/watchdog.c os_watchdog_policy). */
    if(t!=OS_STOP_REBOOT&&os_watchdog_policy(supervisor,0)!=1)return 0;
    if(halt&&atomic_load_explicit(&halted,memory_order_acquire)){
        /* A bounded session's run ends at its finish time even when halted (D2): the halt becomes its DEADLINE reset,
         * inside the session's lifetime, which renewal must not outlive. */
        const uint64_t finish=os_application_finish_by_us();
        if(!finish||now<finish||!os_stop_request(OS_STOP_DEADLINE)){halt_led();return board_resident_halt_renew(supervisor);}
        return stop_renew(supervisor,now);
    }
    /* USB0 carries the command's reply and, in a halt, the next command; the reset ends it with the board. */
    os_quiesce_exclude(1u<<OS_QUIESCE_USB0);
    SS_STACK_TARGET(os_quiesce.note,board_fail_note);
    unsigned at;
    const unsigned ceiling=halt?OS_QUIESCE_CLOCK:OS_QUIESCE_PMIC;
    const enum os_quiesce_result r=os_quiesce_step_to(board_fail_note,(enum os_quiesce_order)ceiling,&at);
    /* A reboot after a halt resumes at the halt's end, with the bound of the class it then enters. */
    if(at!=class_at||ceiling!=class_ceiling){
        class_at=at;class_ceiling=ceiling;class_since=now;
        class_bound=at<=OS_QUIESCE_TERMINALS?os_quiesce_class_bound((enum os_quiesce_order)at,OS_FAILURE_RETURN_US):
            OS_FAILURE_RETURN_US;
        atomic_store_explicit(&stop_deadline,class_since+class_bound,memory_order_release);
    }
    if(r==OS_QUIESCE_PENDING){
        /* Past the class's bound the owners still stopping record where they stood and the stop goes on (D9). */
        if(now-class_since>=class_bound){
            os_quiesce_overrun((enum os_quiesce_order)at,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_CPU_RETURN<<12|0x745);
            os_quiesce_note_faults(board_fail_note);overran=1;
        }
        return stop_renew(supervisor,now);
    }
    if(halt){
        /* Cores 1-7 stay in the kernel's idle WFI with interrupts on, not parked: the service mask can place the
         * thermal owner and the console there, and a parked core could strand a task that holds a lock core 0 needs
         * (the C library's allocator lock, the platform register lock) or a kernel call that waits for every core.
         * With their work stopped they wake only for the tick. */
        atomic_store_explicit(&stop_deadline,0,memory_order_release);
        sunstone_crumb(SUNSTONE_CRUMB_CLOSE,OS_STOP_HALT);
        atomic_store_explicit(&halted,1,memory_order_release);
        return stop_renew(supervisor,now);
    }
    /* The command's reply reaches its host before the reset: once drained, or at the host's bound (D9). */
    if(!drain_since)drain_since=now;
    if(!parking&&!reply_drained()&&now-drain_since<STOP_REPLY_US)return stop_renew(supervisor,now);
    park_secondaries(now);
    /* Every terminal runs at the highest priority on its own core; one that has not run by the shared bound leaves its
     * core unparked in the record, and the reset goes ahead. */
    if(!secondaries_parked()&&now-park_since<OS_FAILURE_RETURN_US)return stop_renew(supervisor,now);
    const uint32_t faulted=os_quiesce_faulted();
    const unsigned detail=(unsigned)t|(overran?OS_STOP_DETAIL_OVERRUN:0)|(faulted?OS_STOP_DETAIL_FAULT:0)|
        (secondaries_parked()?0:OS_STOP_DETAIL_UNPARKED);
    if(portGET_CORE_ID()!=0)fail(0x73f);
    stop_record();
    a733_smp_exit_privileged(OS_STOP_STATUS,detail);
    return 0;   /* the EL3 stop did not take the call: renewal stops and WDT0 ends the session */
}
