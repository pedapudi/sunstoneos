/* The one stop routine (power-plan D1). Every stop (`reboot`, `reboot usb`, `halt`, a CRITICAL reading) ends through
 * os_stop_supervise: the owners stop class by class, cores 1-7 park, and the EL3 stop resets the system (apps/os/boot.c
 * resident_reset) with GP2 naming the next boot, or, in a halt, the board waits with USB0 serving. */
#include "cpu-return.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "quiesce.h"
#include "application.h"
#include "os.h"
#include "board.h"
#include "a733_card_trial.h"
#include "a733_usb_platform.h"
#include "platform.h"
#include "sunstone_crumb.h"
#include "cached.h"
#include <string.h>
#include "a733_mmio.h"
/* The host arms WDT0 in this mode before launch, which bounds a hang: the supervisor restarts it every OS_RENEW_US
 * while the OS is live. The host reads the breadcrumbs at this address after a watchdog reset
 * (apps/os/cpu-return-host.py). Version 4: a run has no length, so the marker carries none; the host's own limit
 * bounds a run (docs/board-runner.md). */
__attribute__((used,retain)) const uint64_t os_cpu_return_watchdog[4]={
    UINT64_C(0x31544457534f5243),4,SUNSTONE_CRUMB_WATCHDOG_MODE,SUNSTONE_CRUMB_RTC
};
static atomic_uint pmic_done;
/* The stop: its target (os_stop_request), the deadline of the class being stepped (0 in a halt's quiet state), the
 * secondary cores parked (1 << core) and the halt's quiet state. */
static atomic_uint target,parked,halted;
static atomic_uint overran;
static atomic_uint_fast64_t stop_deadline;
static StaticTask_t terminal_state[8];
SS_LINKED_TASKS(terminal, terminal_state);
static TaskHandle_t terminal_handle[8];
/* The site is the detail; the caller symbolizes the failing check. */
__attribute__((noinline)) static _Noreturn void fail(unsigned detail)
{board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_CPU_RETURN<<12|(detail&0xfff),0,__builtin_return_address(0));platform_exit(detail);}
uint64_t os_stop_deadline_us(void){return atomic_load_explicit(&stop_deadline,memory_order_acquire);}
static uint64_t return_lock_deadline(void *unused)
{
    (void)unused;
    /* Device owners obey their class deadline. The supervisor must still
     * renew while recording overruns and parking cores. Its watchdog accesses
     * keep their own 100 ms bound and take the same register mutex. */
    const uint64_t deadline=os_stop_deadline_us();
    return deadline&&xTaskGetCurrentTaskHandle()==board.handles[BOARD_SLOT_SUPERVISOR]?0:deadline;
}
static int return_pin_now(void *context,uint64_t *now)
{
    struct a733_native_usb *p=context;
    if(!a733_counter_clock_now(&p->counter,now))return 0;
    uint64_t deadline=os_stop_deadline_us();
    return !deadline||*now<deadline;
}
/* Publishing the target closes admission in the same atomic operation. */
int os_stop_requested(void){return os_stop_target()!=OS_STOP_NONE;}
enum os_stop_target os_stop_target(void)
{return (enum os_stop_target)atomic_load_explicit(&target,memory_order_acquire);}
int os_stop_resident(void){return os_stop_requested();}
int os_stop_critical(uint32_t site,uint32_t value,const void *caller)
{
    /* Preserve the reading before waking the supervisor. */
    board_fail_note(site,value,caller);
    return os_stop_request(OS_STOP_THERMAL)||os_stop_target()==OS_STOP_THERMAL;
}
int os_stop_halted(void){return atomic_load_explicit(&halted,memory_order_acquire);}
int os_stop_snapshot_ready(void)
{
    /* A bounded halt permits console and reset even after an overrun. An expired owner can still write.
     * Observe the sealed registry after the halt's publication, including faults reported after it. */
    return os_stop_halted()&&!atomic_load_explicit(&overran,memory_order_acquire)&&
        os_quiesce_drained_before(OS_QUIESCE_THERMAL)&&
        !atomic_load_explicit(&board.fatal,memory_order_acquire)&&os_stop_target()==OS_STOP_HALT;
}
/* A critical reading takes precedence over every command, including a pending card reboot. */
int os_stop_acceptable(enum os_stop_target t)
{
    if(t<OS_STOP_REBOOT||t>OS_STOP_HALT)return 0;
    const enum os_stop_target now=os_stop_target();
    return now==OS_STOP_NONE||(t==OS_STOP_THERMAL&&now!=t)||
        (now==OS_STOP_HALT&&(t==OS_STOP_REBOOT||t==OS_STOP_REBOOT_USB));
}
int os_stop_request(enum os_stop_target t)
{
    if(t<OS_STOP_REBOOT||t>OS_STOP_HALT)return 0;
    unsigned none=OS_STOP_NONE;
    if(t==OS_STOP_THERMAL){
        if(atomic_exchange_explicit(&target,t,memory_order_acq_rel)==t)return 0;
    }else if(!atomic_compare_exchange_strong_explicit(&target,&none,t,memory_order_acq_rel,memory_order_acquire)){
        /* A reboot after halt resumes at the first class left running. */
        unsigned halt=OS_STOP_HALT;
        if(t==OS_STOP_HALT||
           !atomic_compare_exchange_strong_explicit(&target,&halt,t,memory_order_acq_rel,memory_order_acquire))return 0;
    }
    /* Wake the supervisor for the stop before its next 20 ms check. */
    if(board.handles[BOARD_SLOT_SUPERVISOR])xTaskNotifyGive(board.handles[BOARD_SLOT_SUPERVISOR]);
    return 1;
}
int ss_card_boot_trial(unsigned slot,uint64_t generation,uint64_t attempt)
{
    const struct os_boot *boot=os_boot();
    if(boot->boot_source!=A733_BOOT_SOURCE_CARD||!boot->trial.unit||boot->trial.attempt||
       slot>SS_CARD_SLOT_B||slot!=(boot->slot^1u)||generation<=boot->generation||!attempt||
       !os_application_main_task()||xTaskGetCurrentTaskHandle()!=os_application_main_task()||
       os_application_live()!=1||os_stop_requested())return 0;

    /* The main task is the sole writer. Only a successful claim from NONE
     * publishes the request. A concurrent halt or reboot keeps its own target. */
    os_stop_record.trial_slot=slot;
    os_stop_record.trial_attempt=attempt;
    os_stop_record.trial_key=a733_card_trial_key(boot->trial.cid,slot,generation,attempt);
    unsigned none=OS_STOP_NONE;
    if(!atomic_compare_exchange_strong_explicit(&target,&none,OS_STOP_TRIAL,memory_order_release,memory_order_relaxed))
        return 0;
    xTaskNotifyGive(board.handles[BOARD_SLOT_SUPERVISOR]);
    for(;;)vTaskSuspend(NULL);
}
/* A stop's end of a secondary core: interrupts masked, its timers and its GIC group off, so it takes no interrupt and
 * writes no breadcrumb again, and WFI. The core stays at EL1 (an EL3 entry would mark the fault page,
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
    if(ulTaskNotifyTake(pdTRUE,portMAX_DELAY)!=1||portGET_CORE_ID()!=core||!core)fail(0x737);
    park_core(core);
}
static enum os_quiesce_result pmic_quiesce_step(struct os_quiesce *q)
{
    if(atomic_load_explicit(&pmic_done,memory_order_acquire))return OS_QUIESCE_DONE;
    xTaskNotifyGive(board.handles[BOARD_SLOT_PMIC]);return os_quiesce_result(q);
}
static struct os_quiesce pmic_quiesce={.owner=OS_QUIESCE_PMIC_OWNER,
    .order=OS_QUIESCE_PMIC,.step=pmic_quiesce_step};
int os_cpu_return_pmic_fault(uint32_t site,uint32_t value,const void *caller)
{return os_quiesce_fault_at(&pmic_quiesce,providers.domains.pmic?providers.domains.pmic->fault_order:0u,site,value,caller);}
int os_cpu_return_start(void)
{
    /* Every boot registers the PMIC owner and creates the terminals, which park the secondary cores at a stop's end. */
    providers.shared.locks.deadline=return_lock_deadline;
    providers.shared.pin_native.locks.now=return_pin_now;
    if(!os_quiesce_register(&pmic_quiesce))return 0;
    for(unsigned c=1;c<8;++c){
        terminal_handle[c]=os_guarded_task_create_affinity(terminal,"os-cpu-return",2048,(void *)(uintptr_t)c,
            OS_PRIORITY_CPU_RETURN,&terminal_state[c],(UBaseType_t)1<<c);
        if(!terminal_handle[c])return 0;
    }
    return 1;
}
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
/* The stop itself. The supervisor steps it on each pass; nothing here waits. */
extern int os_watchdog_reload(void *supervisor);
extern int board_resident_halt_renew(void *supervisor);
struct board_radio;
extern struct board_radio *os_board_radio(void) __attribute__((weak));
extern uint32_t board_radio_state(const struct board_radio *) __attribute__((weak));
static uint64_t class_since,class_bound,renewed,park_since;
static unsigned class_at,parking;   /* class_since 0: class_at not entered yet */
static uint64_t drain_since;
/* USB0 (apps/os/usb0.c) and its console (apps/os/console.c). */
extern int os_usb0_sending(void);
#include "console.h"
#include "sunstone_host.h"
/* The host's last reply has left: the console holds no command or status and USB0 no frame. The wait for it is bounded
 * by one bulk wait and one transfer of the host (SS_HOST_CONSOLE_WAIT_MS each), as a console command's own host bound
 * (apps/os/console.c CONSOLE_HOST_GONE_US). */
#define STOP_REPLY_US (2u*1000u*SS_HOST_CONSOLE_WAIT_MS)
static int reply_drained(void){return os_console_idle()&&!os_usb0_sending();}
/* WDT0 is restarted every OS_RENEW_US while the stop is inside its bound, as board_resident_renew does outside it. */
static int stop_renew(void *supervisor,uint64_t now)
{
    if(renewed&&now-renewed<OS_RENEW_US)return 1;
    if(os_watchdog_reload(supervisor)!=1)return board_resident_refused(6);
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
_Alignas(64) struct os_stop_record os_stop_record;
_Static_assert(sizeof(os_stop_record)<=64,"stop record must fit one cache line");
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
 * checks the bank's present outputs against its bank-L latch before it writes PL_DAT (drivers/pinctrl/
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
    /* Only an ordinary reboot keeps the running policy word. A hang during
     * any other stop goes to FEL. EL3 arms a trial only after a clean stop. */
    if(t!=OS_STOP_REBOOT&&os_watchdog_policy(supervisor,0)!=1)return board_resident_refused(7);
    if(halt&&atomic_load_explicit(&halted,memory_order_acquire)){
        /* A halted board serves USB0 until `reboot`, `reboot usb` or the removal of power; a hang of its kept owners
         * stops the renewal. */
        halt_led();return board_resident_halt_renew(supervisor);
    }
    /* USB0 carries the command's reply and, in a halt, the next command; the reset ends it with the board. */
    os_quiesce_exclude(1u<<OS_QUIESCE_USB0);
    const unsigned ceiling=halt?OS_QUIESCE_CLOCK:OS_QUIESCE_PMIC;
    for(;;){
        /* Publish the device deadline before requesting a stop. The reply and
         * core parking have separate timers after the last class. */
        if(!class_since){
            class_since=now;
            class_bound=class_at<=ceiling?os_quiesce_class_bound((enum os_quiesce_order)class_at,OS_FAILURE_RETURN_US):
                OS_FAILURE_RETURN_US;
            atomic_store_explicit(&stop_deadline,class_since+class_bound,memory_order_release);
        }
        if(class_at>ceiling)break;
        if(os_quiesce_step_to(board_fail_note,(enum os_quiesce_order)class_at,NULL)==OS_QUIESCE_PENDING){
            /* An owner that can count its work only once asked states its bound in its step (the storage service: the
             * writes left once admission closed); the class's deadline grows to it. */
            const uint64_t bound=os_quiesce_class_bound((enum os_quiesce_order)class_at,OS_FAILURE_RETURN_US);
            if(bound>class_bound){class_bound=bound;atomic_store_explicit(&stop_deadline,class_since+bound,memory_order_release);}
            /* An owner still stopping past its own bound records where it stood and the stop goes on (D9). */
            if(os_quiesce_overrun((enum os_quiesce_order)class_at,now-class_since,OS_FAILURE_RETURN_US,
                   SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_CPU_RETURN<<12|0x745)){
                atomic_store_explicit(&overran,1,memory_order_release);
                os_quiesce_note_faults(board_fail_note);
            }
            return stop_renew(supervisor,now);
        }
        ++class_at;class_since=0;
    }
    if(halt){
        /* Cores 1-7 stay in the kernel's idle WFI with interrupts on, not parked: the service mask can place the
         * thermal owner and the console there, and a parked core could strand a task that holds a lock core 0 needs
         * (the C library's allocator lock, the platform register lock) or a kernel call that waits for every core.
         * With their work stopped they wake only for the tick. */
        atomic_store_explicit(&stop_deadline,0,memory_order_release);
        class_since=0;   /* a reboot goes on with the next class, under its own deadline */
        sunstone_crumb(SUNSTONE_CRUMB_CLOSE,OS_STOP_HALT);
        atomic_store_explicit(&halted,1,memory_order_release);
        return stop_renew(supervisor,now);
    }
    /* Thermal can supersede a reboot while the owners close. Apply the new watchdog policy
     * on the next pass before parking cores or committing the reset target. */
    if(os_stop_target()!=t)return 1;
    /* The command's reply reaches its host before the reset: once drained, or at the host's bound (D9). */
    if(!drain_since)drain_since=now;
    if(!parking&&!reply_drained()&&now-drain_since<STOP_REPLY_US)return stop_renew(supervisor,now);
    park_secondaries(now);
    /* Every terminal runs at the highest priority on its own core; one that has not run by the shared bound leaves its
     * core unparked in the record, and the reset goes ahead. */
    const int all_parked=secondaries_parked();
    if(!all_parked&&now-park_since<OS_FAILURE_RETURN_US)return stop_renew(supervisor,now);
    /* A thermal task past its deadline can report a trip until its core parks.
     * Commit only the target whose watchdog policy this pass applied. */
    if(os_stop_target()!=t)return 1;
    const uint32_t faulted=os_quiesce_faulted();
    const unsigned detail=(unsigned)t|(atomic_load_explicit(&overran,memory_order_relaxed)?OS_STOP_DETAIL_OVERRUN:0)|
        (faulted?OS_STOP_DETAIL_FAULT:0)|
        (all_parked?0:OS_STOP_DETAIL_UNPARKED);
    if(portGET_CORE_ID()!=0)fail(0x73f);
    stop_record();
    a733_smp_exit_privileged(OS_STOP_STATUS,detail);
    return 0;   /* the EL3 stop did not take the call: renewal stops and WDT0 resets the board */
}
