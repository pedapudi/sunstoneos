/* RTC class service (include/sunstone_rtc.h): absolute time and one alarm, in every image.
 * The owner task (apps/os/device-owner.h) performs every RTC operation, as the driver (drivers/rtc/a733_rtc.c) requires.
 * Open, close and every other operation an application waits for are calls of the owner. The alarm is the owner's own
 * work, which no call waits for: it is armed by a call, ends on the alarm interrupt (INTID 228, level) or at its
 * deadline, and the application polls it (ss_rtc_alarm), so the owner takes calls with os_owner_next_until. The interrupt
 * handler only masks the line, stamps the counter and wakes the owner; the owner acknowledges the RTC, clears the
 * pending state, restores the alarm registers and wakes the application. The RTC runs from the inherited internal RC
 * oscillator and no clock-source register is written. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
static struct os_obs_device observed;
static struct ss_obs_writer observed_clock;
#endif
#include "os.h"
#include "device-owner.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "a733_rtc.h"
#include "sunstone_deadline.h"
#include "sunstone_rtc.h"
#include "sunstone_crumb.h"
#include <stdatomic.h>
#include <string.h>

_Static_assert(sizeof(struct ss_rtc_switch)==sizeof(struct a733_rtc_switch),"switch record layouts");
_Static_assert(sizeof(struct ss_rtc_time)==sizeof(struct a733_rtc_time),"time layouts");
#define RTC UINT32_C(0x07090000)
#define GICD UINT32_C(0x03400000)
#define INTID 228u
#define OWNER_ID UINT64_C(0x5254430000000001)  /* "RTC" */
/* The board fault site the service reports (docs/designs/failure-return-audit.md); the value is the fault step << 24. */
#define SITE (SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x921u)
/* The two time records have the same layout (above); a copy keeps the driver's record out of the application's type. */
static void copy_time(struct ss_rtc_time *to,const struct a733_rtc_time *from){memcpy(to,from,sizeof(*to));}
enum {OPEN_OP,SET_OP,READ_OP,ARM_OP,CLOSE_OP,SELECT_OP,MEASURE_OP};
enum {POSTED=1,DONE=2};
/* Each operation is given OPERATION_US (begin_operation), which covers the calendar set and the crystal selection (a second
 * for each of their waits, four at most); a measure adds the seconds it runs (device-owner.h bound_us). */
static struct os_owner owner={.bound_us=5000000u};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(rtc, owner_tcb);
/* The service's state is the owner's, except the words an application or the handler reads (the atomics). A service is
 * CLOSED (open 0, faulted 0), OPEN (open 1) or retained after a fault (faulted 1): a fault the close can settle is closed
 * at once, so a retained service is one whose close is impossible or failed. docs/designs/failure-return-audit.md, "A
 * faulted device service closes before it reports", gives the rule. */
static struct {
    struct a733_rtc rtc;
    struct a733_clock_token clock;
    struct gicv3_spi gic;
    /* closing: a close has started since the open, and a service gets one. fault_step: the first fault's step since the
     * open (the RTC's faults carry no value). */
    unsigned open,closing,quieted;
    uint32_t fault_step;
    /* alarm_failed: a fault ended an armed alarm, so it will never be published (ss_rtc_alarm says so). */
    atomic_uint faulted,live,irq_flag,irq_count,alarm_state,alarm_failed,switching;
    struct ss_rtc_alarm alarm;
    uint64_t irq_ticks,alarm_deadline_us;
    TaskHandle_t waiter;
} rtc;

/* One call's arguments, and its results where the caller can take them: they are on the caller's stack. */
struct rtc_call {
    uint32_t a,b;
    TaskHandle_t waiter;
    union {
        struct ss_rtc_info info;
        struct ss_rtc_switch sw;
        struct ss_rtc_rate rate;
        struct {struct ss_rtc_time t;uint64_t ticks;} read;
    } out;
};

static int ops_now(void *c,uint64_t *n){(void)c;*n=os_owner_now_us();return 1;}
static int ops_read(void *c,uint32_t o,uint32_t *v)
{
    (void)c;
    if(o>0x160||(o&3))return 0;
    *v=os_owner_rd(RTC+o);return 1;
}
/* Only the calendar and the alarm words are writable; the clock-source registers are not reachable. */
static int ops_write(void *c,uint32_t o,uint32_t v)
{
    (void)c;
    /* The control and status words are writable only while the owner runs the crystal selection. */
    const int source_word=(o==0||o==4)&&atomic_load_explicit(&rtc.switching,memory_order_acquire);
    if(!source_word&&o!=0x10&&o!=0x14&&(o<0x20||o>0x30||(o&3)))return 0;
    os_owner_wr(RTC+o,v);return 1;
}
static int pause(void *c,uint64_t until)
{
    (void)c;
    const uint64_t n=os_owner_now_us();
    if(n<until)os_owner_sleep_us(until-n);
    return 1;
}
static struct a733_rtc_ops rtc_ops(void)
{
    return (struct a733_rtc_ops){
        ops_now,
        ops_read,
        ops_write
    };
}
/* The driver refuses every access after its deadline, so each operation gets one when it begins. The longest are the
 * calendar set and the crystal selection, whose waits on the RTC's busy bits are at most 1 s each: four at most. */
#define OPERATION_US 5000000u
static void begin_operation(void){rtc.rtc.deadline=os_owner_now_us()+OPERATION_US;}

/* Whether the close can return a FAULT service to CLOSED. The RTC has no bus master; what the close must settle is the
 * alarm. A driver that is not RETAINED holds no uncertain write, and an armed alarm is cancelled by a733_rtc_finish. A
 * RETAINED driver refuses every later operation and never rolls back (include/a733_rtc.h), so the close can settle it
 * only when the operation that retained it wrote nothing and no alarm was owned: the open (step 2) and the calendar
 * reads (steps 4 and 5) only read. A RETAINED driver after a write (the calendar, the alarm, the acknowledgment or the
 * crystal selection) keeps the service retained. */
static int settles(unsigned step)
{
    if(rtc.rtc.state!=A733_RTC_RETAINED)return 1;
    return !atomic_load(&rtc.rtc.owned)&&(step==2||step==4||step==5);
}
static unsigned close_steps(void);
static void report(void){(void)os_quiesce_fault(&owner.quiesce,SITE,rtc.fault_step<<24,SUNSTONE_CRUMB_HERE());}
/* A failed step ends this device only: the first fault since the open is kept and recorded, which outside a stop makes
 * the service unavailable ("no device") and leaves the board running. In a stop the fault is held only when the close
 * cannot settle it, so that a fault that left the hardware idle does not fail the return. A fault the close can settle is
 * closed at once; the rest stays held. -1. */
static int fail(unsigned step)
{
    if(!rtc.fault_step)rtc.fault_step=step;
    atomic_store(&rtc.live,0);
    atomic_store(&rtc.faulted,1);
    const int armed=atomic_load(&rtc.alarm_state)==POSTED;
    if(armed)atomic_store(&rtc.alarm_failed,1);
    const int settled=!rtc.closing&&settles(rtc.fault_step);
    if(!settled||!os_quiesce_stopping(&owner.quiesce))report();
    if(settled&&close_steps())report();
    if(armed)os_application_wake_task(rtc.waiter);
    return -1;
}

/* --- interrupt ------------------------------------------------------------------------------------------------------ */
void os_rtc_irq(void)
{
    (void)gicv3_spi_mask(&rtc.gic);
    if(!atomic_load_explicit(&rtc.live,memory_order_acquire))return;
    rtc.irq_ticks=ss_counter_ticks();
    atomic_fetch_add_explicit(&rtc.irq_count,1,memory_order_relaxed);
    atomic_store_explicit(&rtc.irq_flag,1,memory_order_release);
    os_owner_notify_from_isr(&owner);
}
static uint32_t gic_state(void){/* enabled, pending, active bits of INTID 228 */
    uint32_t b=1u<<(INTID%32),w=INTID/32*4;
    return (!!(os_owner_rd(GICD+0x100+w)&b))|(!!(os_owner_rd(GICD+0x200+w)&b))<<1|(!!(os_owner_rd(GICD+0x300+w)&b))<<2;
}
/* The acknowledged source takes its level line down a moment after the write, and until then the distributor sets the
 * pending bit again as soon as it is cleared: clear and look until it stays clear. The RTC runs on 32.768 kHz, so a few
 * of its periods are ample; a line that stays up for 1 ms is a fault. */
#define LINE_US 1000u
static int line_quiet(void *unused)
{
    (void)unused;
    os_owner_wr(GICD+0x280+INTID/32*4,1u<<(INTID%32));
    return !(gic_state()&6);
}
/* The alarm fired or timed out: acknowledge, restore, publish. 0, or the step that failed. */
static unsigned alarm_steps(int timed_out)
{
    atomic_store_explicit(&rtc.live,0,memory_order_release);
    begin_operation();
    if(!os_owner_gic_disable(&rtc.gic))return 20;
    if(!timed_out){
        if(!a733_rtc_irq(&rtc.rtc)||!os_owner_settle(line_quiet,NULL,os_owner_now_us()+LINE_US,20))
            return 21;
    }
    if(!a733_rtc_finish(&rtc.rtc,timed_out))return 22;
    rtc.alarm.status=timed_out?SS_RTC_ALARM_TIMEOUT:SS_RTC_ALARM_FIRED;
    copy_time(&rtc.alarm.terminal,&rtc.rtc.snapshot.terminal);
    rtc.alarm.irq_ticks=rtc.irq_ticks;rtc.alarm.irq_count=atomic_load(&rtc.irq_count);
    rtc.alarm.done_ticks=ss_counter_ticks();
    atomic_store_explicit(&rtc.alarm_state,DONE,memory_order_release);
    os_application_wake_task(rtc.waiter);
    return 0;
}
static int end_alarm(int timed_out)
{
    const unsigned step=alarm_steps(timed_out);
    return step?fail(step):1;
}

/* --- calls ---------------------------------------------------------------------------------------------------------- */
static int do_select(struct ss_rtc_switch *record)
{
    struct a733_rtc_switch s;
    atomic_store(&rtc.switching,1);
    const int ok=a733_rtc_select_crystal(&rtc.rtc,pause,&s);
    atomic_store(&rtc.switching,0);
    if(!ok)return fail(10);
    memcpy(record,&s,sizeof(s));
#ifdef SUNSTONE_SYSINFO
    os_obs_clock_readback(&observed_clock,rtc.rtc.read_source==A733_RTC_READ_EXTERNAL?32768:0,rtc.rtc.read_source,1);
#endif
    return 1;
}
static int read_seconds(uint32_t *s)
{uint32_t v;if(!ops_read(NULL,0x14,&v))return 0;*s=v&63;return 1;}
/* Sleep in 20 us steps until the seconds field changes; the counter is read right after the read that saw it. */
static int next_edge(uint32_t *seconds,uint64_t *ticks,unsigned *polls,uint64_t limit_us)
{
    uint32_t s;
    for(;;){
        os_owner_sleep_us(20);
        if(!read_seconds(&s))return 0;
        ++*polls;
        if(s!=*seconds){*ticks=ss_counter_ticks();*seconds=s;return 1;}
        if(os_owner_now_us()>limit_us)return 0;
    }
}
static int measure(unsigned n,struct ss_rtc_rate *rate)
{
    memset(rate,0,sizeof(*rate));
    rate->seconds=n;rate->source=rtc.rtc.read_source;
    uint32_t s;uint64_t a,b;
    if(!read_seconds(&s)||!next_edge(&s,&a,&rate->polls,os_owner_now_us()+3000000))return -1;
    /* An RTC second lasts at least 0.9 s on either source, so sleeping 0.85 s for each of the first n - 1 seconds
     * cannot pass the n-th edge. The seconds field then says how many edges have gone by. */
    os_owner_sleep_us((uint64_t)(n-1)*850000);
    uint32_t last;
    if(!read_seconds(&last))return -1;
    unsigned edges=(last+60-s)%60;
    if(edges>=n)return -1;
    while(edges<n){
        if(!next_edge(&last,&b,&rate->polls,os_owner_now_us()+4000000))return -1;
        ++edges;
    }
    if(edges!=n)return -1;
    rate->edge_a_ticks=a;rate->edge_b_ticks=b;rate->status=1;
    return 1;
}
/* start: the OS-start attempt (rtc_task), which only tries; an application's open otherwise. */
static int do_open(int start,uint32_t flags,struct ss_rtc_info *info)
{
    rtc.closing=0;rtc.fault_step=0;atomic_store(&rtc.faulted,0);
    memset(info,0,sizeof(*info));
    if(!os_owner_clock(OWNER_ID,0,A733_CLOCK_RTC32K,&rtc.clock))return -1;
    /* The alarm line stays masked and inactive until an alarm is armed. */
    if(!os_owner_gic_disable(&rtc.gic)||(gic_state()&6))return fail(1);
    const struct a733_rtc_ops ops=rtc_ops();
    if(!a733_rtc_open_rc(&rtc.rtc,&ops,&rtc,os_owner_now_us()+OPERATION_US)){
        /* An RTC that does not answer the OS-start attempt is not a fault yet: the open only read, so nothing needs
         * undoing but the clock claim, and the application's first open tries again and reports the RTC absent then
         * (the start's comment in rtc_task). Recording it here would make the service absent before any client
         * asked, and leave a failure record on a board without this RTC. */
        if(start&&os_owner_clock_release(&rtc.clock)){memset(&rtc.rtc,0,sizeof(rtc.rtc));return -1;}
        return fail(2);
    }
    copy_time(&info->initial,&rtc.rtc.snapshot.initial);
    info->prescaler=rtc.rtc.prescaler;info->calibration=rtc.rtc.calibration;info->oscillator=rtc.rtc.oscillator;
#ifdef SUNSTONE_SYSINFO
    os_obs_clock_readback(&observed_clock,rtc.rtc.read_source==A733_RTC_READ_EXTERNAL?32768:0,rtc.rtc.read_source,1);
#endif
    info->opened_ticks=ss_counter_ticks();
    rtc.open=1;
    if(!(flags&SS_RTC_KEEP_RC)&&rtc.rtc.read_source==A733_RTC_READ_RC_NORMAL&&do_select(&info->crystal)<0)return -1;
    info->source=rtc.rtc.read_source;
    info->clock_control=rtc.rtc.snapshot.clock_control;info->clock_status=rtc.rtc.snapshot.clock_status;
    return 1;
}
/* The close of an open service or of a FAULT one that the close can settle: an armed alarm cancelled, the line masked,
 * the lease released. 0 once CLOSED, or the step that failed, which leaves the service retained. */
static unsigned close_steps(void)
{
    rtc.closing=1;
    if(rtc.rtc.state==A733_RTC_ARMED){
        const unsigned step=alarm_steps(1);
        if(step)return step;
    }
    atomic_store(&rtc.live,0);
    if(!os_owner_gic_disable(&rtc.gic))return 8;
    if(!os_owner_clock_release(&rtc.clock))return 9;
    memset(&rtc.rtc,0,sizeof(rtc.rtc));
    atomic_store(&rtc.alarm_state,0);
    rtc.open=0;rtc.closing=0;atomic_store(&rtc.faulted,0);
    return 0;
}
static int close_service(void)
{
    const unsigned step=close_steps();
    return step?fail(step):1;
}
/* The application's close, and the close of a stop. A service whose fault its close cannot settle, or whose one close
 * has failed, stays as it is. */
static int close_op(void)
{
    if(atomic_load(&rtc.faulted)&&(rtc.closing||!settles(rtc.fault_step)))return -1;
    return rtc.open||atomic_load(&rtc.faulted)?close_service():1;
}
static int usable(void){return rtc.open&&!atomic_load(&rtc.faulted);}
static int arm_op(struct rtc_call *x)
{
    if(!usable()||rtc.rtc.state!=A733_RTC_READY||atomic_load(&rtc.alarm_state)==POSTED)return -1;
    struct a733_rtc_time t;
    memset(&rtc.alarm,0,sizeof(rtc.alarm));atomic_store(&rtc.irq_flag,0);atomic_store(&rtc.alarm_failed,0);
    atomic_store(&rtc.irq_count,0);
    rtc.alarm.seconds=x->a;rtc.waiter=x->waiter;
    if(!a733_rtc_read(&rtc.rtc,&t))return fail(5);
    copy_time(&rtc.alarm.armed,&t);
    atomic_store_explicit(&rtc.live,1,memory_order_release);
    rtc.alarm.arm_ticks=ss_counter_ticks();
    if(!a733_rtc_arm(&rtc.rtc,x->a)){
        /* Refused before any access (the driver stays READY), or failed after one. */
        atomic_store_explicit(&rtc.live,0,memory_order_release);
        return rtc.rtc.state!=A733_RTC_READY?fail(6):-1;
    }
    rtc.alarm.arm_ticks=ss_counter_ticks();
    rtc.alarm.target_day=rtc.rtc.snapshot.target_day;rtc.alarm.target_hms=rtc.rtc.snapshot.target_hms;
    /* Generous bound, for an interrupt that never comes: the RC second is about 1.19 s, so allow 2 s per second plus 2 s. */
    rtc.alarm_deadline_us=os_owner_now_us()+((uint64_t)x->a*2+2)*1000000;
    if(!os_owner_gic_enable(&rtc.gic))return fail(7);
    atomic_store(&rtc.alarm_state,POSTED);
    return 1;
}
static int dispatch(unsigned op,void *arg)
{
    struct rtc_call *x=arg;
    begin_operation();
    switch(op){
    case OPEN_OP:
        if(atomic_load(&rtc.faulted))return -1;
        if(rtc.open)return 1;
        return do_open(0,x->a,&x->out.info);
    case SELECT_OP:
        return usable()&&rtc.rtc.state==A733_RTC_READY&&rtc.rtc.read_source==A733_RTC_READ_RC_NORMAL?do_select(&x->out.sw):-1;
    case MEASURE_OP:
        return usable()&&rtc.rtc.state==A733_RTC_READY&&x->a>=1&&x->a<=20?measure(x->a,&x->out.rate):-1;
    case SET_OP:
        /* The driver refuses an invalid day or time before any access and stays READY: a refusal, not a fault. */
        if(!usable()||rtc.rtc.state!=A733_RTC_READY)return -1;
        return a733_rtc_set_time(&rtc.rtc,x->a,x->b,pause)?1:
            rtc.rtc.state==A733_RTC_READY?-1:fail(3);
    case READ_OP:
        if(usable()&&(rtc.rtc.state==A733_RTC_READY||rtc.rtc.state==A733_RTC_ARMED)){
            struct a733_rtc_time t;
            if(!a733_rtc_read(&rtc.rtc,&t))return fail(4);
            memcpy(&x->out.read.t,&t,sizeof(t));x->out.read.ticks=ss_counter_ticks();
            return 1;
        }
        return -1;
    case ARM_OP:return arm_op(x);
    case CLOSE_OP:return close_op();
    }
    return -1;
}
/* The RTC keeps an alarm armed across a reset, and one that fires later holds the level line. The owner touches the
 * RTC only once the application has asked for it: before its first call it disarms such an alarm, so that the
 * application's own alarms start from a quiet RTC, as the open requires. An RTC that does not answer faults the
 * service, which refuses its calls; the board runs on. */
static int quiet(void)
{
    struct a733_rtc scratch;unsigned found=0;
    const struct a733_rtc_ops ops=rtc_ops();
    return a733_rtc_quiet_alarm(&scratch,&ops,NULL,os_owner_now_us()+20000,&found);
}
static int serve_call(unsigned op,void *arg)
{
    if(!rtc.quieted){
        rtc.quieted=1;
        if(quiet())os_service_ready(OS_SERVICE_RTC);else return fail(8);
    }
    return dispatch(op,arg);
}
static int alarm_pending(void){return atomic_load(&rtc.alarm_state)==POSTED&&!atomic_load(&rtc.faulted);}
static void rtc_task(void *unused)
{
    (void)unused;
    os_owner_begin(&owner);
    /* The calendar runs on the 32.768 kHz crystal from OS start, when the crystal is healthy (do_open selects it; an
     * unhealthy one leaves the RC): the card gate's boot-loop window (include/a733_card_fel_gate.h) counts in RTC
     * seconds, and the RC's are about 1.19 s (docs/status/buses-rtc.md), so on the RC 10 minutes would be about 12 to
     * 14. The RTC domain keeps the selection across watchdog resets, so after the first boot of a power epoch the open
     * finds the crystal already selected. The open needs a quiet RTC, so the start quiets a kept alarm first; the device
     * closes again at once and an application opens it as before. If the RTC does not answer here, the application's
     * first call tries again and the service reports the RTC absent then. */
    if(quiet()){
        rtc.quieted=1;os_service_ready(OS_SERVICE_RTC);
        struct ss_rtc_info scratch;
        if(do_open(1,0,&scratch)==1)(void)close_service();
    }
    for(;;){
        int stop;
        struct os_owner_call *const call=os_owner_next_until(&owner,alarm_pending()?rtc.alarm_deadline_us:OS_NO_DEADLINE_US,&stop);
        if(stop)os_owner_closed(&owner,close_op());
        else if(call)os_owner_finish(call,serve_call(os_owner_call_op(call),os_owner_call_arg(call)));
        if(alarm_pending()){
            if(atomic_load_explicit(&rtc.irq_flag,memory_order_acquire)){atomic_store(&rtc.irq_flag,0);(void)end_alarm(0);}
            else if(os_owner_now_us()>=rtc.alarm_deadline_us)(void)end_alarm(1);
        }
#ifdef SUNSTONE_SYSINFO
        os_obs_device_state(&observed,atomic_load(&rtc.faulted)?4:rtc.open?2:0,rtc.fault_step,0);
#endif
    }
}
int os_rtc_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
int os_rtc_start(void)
{
    if(!os_owner_register(&owner,OS_QUIESCE_RTC,OS_SERVICE_RTC))return 0;
    rtc.gic=(struct gicv3_spi){GICD,INTID};
    owner.priority=OS_PRIORITY_RTC;
    owner.task=os_guarded_task_create_affinity(rtc_task,"os-rtc",2048,NULL,owner.priority,&owner_tcb,1);
    return owner.task!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
/* The first call starts the service. A service a fault made unavailable refuses the open: no device. */
static int call(unsigned op,struct rtc_call *a)
{
    if(os_service_open(OS_SERVICE_RTC)<0&&op==OPEN_OP)return -1;
    return os_owner_call_for(&owner,op,a,op==MEASURE_OP?(uint64_t)a->a*1000000u:0);
}
int ss_rtc_open(struct ss_rtc_info *info)
{return ss_rtc_open_with(info,0);}
int ss_rtc_open_with(struct ss_rtc_info *info,uint32_t flags)
{struct rtc_call a={.a=flags};int r=call(OPEN_OP,&a);if(r==1&&info)*info=a.out.info;return r;}
int ss_rtc_select_crystal(struct ss_rtc_switch *record)
{struct rtc_call a={0};int r=call(SELECT_OP,&a);if(r==1&&record)*record=a.out.sw;return r;}
int ss_rtc_measure(unsigned seconds,struct ss_rtc_rate *rate)
{struct rtc_call a={.a=seconds};int r=call(MEASURE_OP,&a);if(r==1&&rate)*rate=a.out.rate;return r;}
int ss_rtc_set(uint32_t day,uint32_t hms){struct rtc_call a={.a=day,.b=hms};return call(SET_OP,&a);}
int ss_rtc_read(struct ss_rtc_time *t,uint64_t *ticks)
{
    struct rtc_call a={0};
    const int r=call(READ_OP,&a);
    if(r==1&&t){*t=a.out.read.t;if(ticks)*ticks=a.out.read.ticks;}
    return r;
}
int ss_rtc_arm(unsigned seconds)
{
    if(!seconds)return -1;
    struct rtc_call a={.a=seconds,.waiter=xTaskGetCurrentTaskHandle()};
    return call(ARM_OP,&a);
}
int ss_rtc_alarm(struct ss_rtc_alarm *a)
{
    if(!a)return -1;
    if(atomic_load_explicit(&rtc.alarm_state,memory_order_acquire)==DONE){*a=rtc.alarm;return 1;}
    return atomic_load(&rtc.alarm_failed)||!atomic_load(&rtc.alarm_state)?-1:0;
}
static int alarm_ready(void)
{return atomic_load(&rtc.alarm_state)==DONE||atomic_load(&rtc.alarm_failed);}
void ss_rtc_wait(uint32_t wait_us)
{
    const uint64_t until=sunstone_deadline_now_us()+(wait_us?wait_us:1);
    if(os_application_wait_unless(until,alarm_ready)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x759);
}
int ss_rtc_close(void){struct rtc_call a={0};return call(CLOSE_OP,&a);}
int ss_rtc_fault(uint32_t *step)
{
    if(step)*step=rtc.fault_step;
    return rtc.fault_step?1:0;
}

#ifdef SUNSTONE_SYSINFO
int os_rtc_obs_start(void)
{
    return os_obs_clock_register(&observed_clock,"clock/rtc") && os_obs_device_register(&observed,"rtc",OS_OBS_RTC,owner.task!=NULL,1);
}
#endif
