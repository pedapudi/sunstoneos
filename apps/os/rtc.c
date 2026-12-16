/* RTC class service (include/sunstone_rtc.h): absolute time and one alarm, in every image.
 * One owner task on core 0 performs every RTC operation, as the driver (drivers/rtc/a733_rtc.c) requires. The alarm
 * interrupt (INTID 228, level) is routed to core 0: its handler only masks the line, stamps the counter and wakes the
 * owner; the owner acknowledges the RTC, clears the pending state, restores the alarm registers and wakes the
 * application. The RTC runs from the inherited internal RC oscillator and no clock-source register is written. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
static struct os_obs_device observed;
static struct ss_obs_writer observed_clock;
#endif
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "board.h"
#include "a733_rtc.h"
#include "a733_platform_locks.h"
#include "a733_mmio.h"
#include "gic-wait.h"
#include "device-fault.h"
#include "quiesce.h"
#include "sunstone_deadline.h"
#include "sunstone_rtc.h"
#include "sunstone_crumb.h"
#include <stdatomic.h>
#include <string.h>

_Static_assert(sizeof(struct ss_rtc_switch)==sizeof(struct a733_rtc_switch),"switch record layouts");
_Static_assert(sizeof(struct ss_rtc_time)==sizeof(struct a733_rtc_time),"time layouts");
#define RTC UINT32_C(0x07090000)
#define GICD UINT32_C(0x03400000)
enum op {NONE,OPEN_OP,SET_OP,READ_OP,ARM_OP,CLOSE_OP,SELECT_OP,MEASURE_OP};
enum {POSTED=1,DONE=2};
static TaskHandle_t owner;
static struct os_quiesce rtc_quiesce;
static struct {
    struct a733_rtc rtc;
    struct a733_clock_token clock;
    struct gicv3_spi gic;
    /* The phase and the fault report (apps/os/device-fault.h). The fault must be reported once a close step failed,
     * or when the fault is one the close cannot settle. fault_step is the first fault's step since the open; the
     * RTC's faults carry no value. */
    struct os_device_fault dev;
    atomic_uint request,live,irq_flag,irq_count,alarm_state;
    unsigned op;int result;
    uint32_t a,b;
    struct ss_rtc_info info;struct ss_rtc_time time;uint64_t time_ticks;
    struct ss_rtc_alarm alarm;
    struct ss_rtc_switch sw;struct ss_rtc_rate rate;atomic_uint switching;
    uint64_t irq_ticks,alarm_deadline_us;
    TaskHandle_t waiter;
} rtc={.dev={.site=0x921,.owner=&owner,.quiesce=&rtc_quiesce}};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(rtc, owner_tcb);

static uint64_t now_us(void){return sunstone_deadline_now_us();}
static uint64_t lease_now(void){uint64_t t=0;return a733_counter_clock_now(&providers.shared.counter,&t)==1?t:0;}
static int ops_now(void *c,uint64_t *n){(void)c;uint64_t t=lease_now();if(!t)return 0;*n=t;return 1;}
static int ops_read(void *c,uint32_t o,uint32_t *v)
{
    (void)c;
    if(o>0x160||(o&3)||a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,lease_now()+20000)!=1)return 0;
    *v=a733_mmio_read32_dsb_sy_both(RTC+o);
    a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 1;
}
/* Only the calendar and the alarm words are writable; the clock-source registers are not reachable. */
static int ops_write(void *c,uint32_t o,uint32_t v)
{
    (void)c;
    /* The control and status words are writable only while the owner runs the crystal selection. */
    const int source_word=(o==0||o==4)&&atomic_load_explicit(&rtc.switching,memory_order_acquire);
    if((!source_word&&o!=0x10&&o!=0x14&&(o<0x20||o>0x30||(o&3)))||a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,lease_now()+20000)!=1)return 0;
    a733_mmio_write32_dsb_sy_both(RTC+o,v);
    a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);return 1;
}
static int pause(void *c,uint64_t until)
{
    (void)c;uint64_t n=lease_now();
    if(n<until){uint64_t t=now_us()+(until-n);while(now_us()<t)(void)sunstone_deadline_wait_until(t);}
    return 1;
}
/* The driver refuses every access after its deadline, so each operation gets one when it begins. The longest are the
 * calendar set and the crystal selection, whose waits on the RTC's busy bits are at most 1 s each: four at most. */
#define OPERATION_US 5000000u
static void begin_operation(void){rtc.rtc.deadline=lease_now()+OPERATION_US;}
static int settles(unsigned step);
/* Only the owner task enters FAULT; the driver state settles() reads is settled at every call site. The fault the
 * close must settle is the first one since the open. */
static void fail(unsigned step)
{
    const unsigned first=rtc.dev.fault_step?rtc.dev.fault_step:step;
    atomic_store(&rtc.live,0);
    (void)os_device_fail(&rtc.dev,step,0,!settles(first));
}
/* Whether the close can return a FAULT service to CLOSED (docs/designs/failure-return-audit.md, "A faulted device
 * service closes before it reports"). The RTC has no bus master; what the close must settle is the alarm. A driver
 * that is not RETAINED holds no uncertain write, and an armed alarm is cancelled by a733_rtc_finish. A RETAINED
 * driver refuses every later operation and never rolls back (include/a733_rtc.h), so the close can settle it only
 * when the operation that retained it wrote nothing and no alarm was owned: the open (step 2) and the calendar
 * reads (steps 4 and 5) only read. A RETAINED driver after a write (the calendar, the alarm, the acknowledgment or the
 * crystal selection) keeps the service FAULT. */
static int settles(unsigned step)
{
    if(rtc.rtc.state!=A733_RTC_RETAINED)return 1;
    return !atomic_load(&rtc.rtc.owned)&&(step==2||step==4||step==5);
}
static int closable(void){return os_device_closable(&rtc.dev,settles(rtc.dev.fault_step));}

/* --- interrupt ------------------------------------------------------------------------------------------------------ */
void os_rtc_irq(void)
{
    if(!atomic_load_explicit(&rtc.live,memory_order_acquire)){(void)gicv3_spi_mask(&rtc.gic);return;}
    (void)gicv3_spi_mask(&rtc.gic);
    rtc.irq_ticks=ss_counter_ticks();
    atomic_fetch_add_explicit(&rtc.irq_count,1,memory_order_relaxed);
    atomic_store_explicit(&rtc.irq_flag,1,memory_order_release);
    BaseType_t woken=pdFALSE;
    vTaskNotifyGiveFromISR(owner,&woken);
    portYIELD_FROM_ISR(woken);
}
static int gic_masked(void)
{
    return os_gic_mask_wait(&rtc.gic)==1;
}
static uint32_t gic_state(void){/* enabled, pending, active bits of INTID 228 */
    uint32_t b=1u<<(228%32),w=228/32*4;
    return (!!(a733_mmio_read32_dsb_sy_both(GICD+0x100+w)&b))|(!!(a733_mmio_read32_dsb_sy_both(GICD+0x200+w)&b))<<1|
           (!!(a733_mmio_read32_dsb_sy_both(GICD+0x300+w)&b))<<2;
}
/* The alarm fired or timed out: acknowledge, restore, publish. */
static void end_alarm(int timed_out)
{
    atomic_store_explicit(&rtc.live,0,memory_order_release);
    begin_operation();
    if(!gic_masked()){fail(20);return;}
    int ok;
    if(!timed_out){
        ok=a733_rtc_irq(&rtc.rtc);
        /* The level interrupt may still be pending in the distributor; clear it now that the source is acknowledged. */
        a733_mmio_write32_dsb_sy_both(GICD+0x280+228/32*4,1u<<(228%32));
        if(!ok||(gic_state()&6)){fail(21);return;}
    }
    if(!a733_rtc_finish(&rtc.rtc,timed_out)){fail(22);return;}
    rtc.alarm.status=timed_out?SS_RTC_ALARM_TIMEOUT:SS_RTC_ALARM_FIRED;
    rtc.alarm.terminal=*(struct ss_rtc_time *)&rtc.rtc.snapshot.terminal;
    rtc.alarm.irq_ticks=rtc.irq_ticks;rtc.alarm.irq_count=atomic_load(&rtc.irq_count);
    rtc.alarm.done_ticks=ss_counter_ticks();
    atomic_store_explicit(&rtc.alarm_state,DONE,memory_order_release);
    os_application_wake_task(rtc.waiter);
}

/* --- requests ------------------------------------------------------------------------------------------------------- */
static int do_select(void)
{
    struct a733_rtc_switch s;
    atomic_store(&rtc.switching,1);
    const int ok=a733_rtc_select_crystal(&rtc.rtc,SS_STACK_BIND(a733_rtc_wait.pause, pause),&s);
    atomic_store(&rtc.switching,0);
    if(!ok){fail(10);return -1;}
    memcpy(&rtc.sw,&s,sizeof(s));
    rtc.info.source=rtc.rtc.read_source;
#ifdef SUNSTONE_SYSINFO
    os_obs_clock_readback(&observed_clock,rtc.info.source==A733_RTC_READ_EXTERNAL?32768:0,rtc.info.source,1);
#endif
    rtc.info.clock_control=rtc.rtc.snapshot.clock_control;rtc.info.clock_status=rtc.rtc.snapshot.clock_status;
    return 1;
}
static int read_seconds(uint32_t *s)
{uint32_t v;if(!ops_read(NULL,0x14,&v))return 0;*s=v&63;return 1;}
/* Sleep in 20 us steps until the seconds field changes; the counter is read right after the read that saw it. */
static int next_edge(uint32_t *seconds,uint64_t *ticks,unsigned *polls,uint64_t limit_us)
{
    uint32_t s;
    for(;;){
        (void)sunstone_deadline_wait_until(now_us()+20);
        if(!read_seconds(&s))return 0;
        ++*polls;
        if(s!=*seconds){*ticks=ss_counter_ticks();*seconds=s;return 1;}
        if(now_us()>limit_us)return 0;
    }
}
static int measure(unsigned n)
{
    memset(&rtc.rate,0,sizeof(rtc.rate));
    rtc.rate.seconds=n;rtc.rate.source=rtc.rtc.read_source;
    uint32_t s;uint64_t a,b;
    if(!read_seconds(&s)||!next_edge(&s,&a,&rtc.rate.polls,now_us()+3000000))return -1;
    /* An RTC second lasts at least 0.9 s on either source, so sleeping 0.85 s for each of the first n - 1 seconds
     * cannot pass the n-th edge. The seconds field then says how many edges have gone by. */
    const uint64_t guard=now_us()+(uint64_t)(n-1)*850000;
    while(now_us()<guard)(void)sunstone_deadline_wait_until(guard);
    uint32_t last;
    if(!read_seconds(&last))return -1;
    unsigned edges=(last+60-s)%60;
    if(edges>=n)return -1;
    while(edges<n){
        if(!next_edge(&last,&b,&rtc.rate.polls,now_us()+4000000))return -1;
        ++edges;
    }
    if(edges!=n)return -1;
    rtc.rate.edge_a_ticks=a;rtc.rate.edge_b_ticks=b;rtc.rate.status=1;
    return 1;
}
/* start: the OS-start attempt (os_rtc_task), which only tries; an application's open otherwise. */
static int do_open(int start)
{
    os_device_open_begin(&rtc.dev);
    const uint64_t limit=lease_now()+OPERATION_US;
    enum a733_clock_result c=A733_CLOCK_BUSY;
    while(c==A733_CLOCK_BUSY&&lease_now()<limit-(OPERATION_US-100000u)){
        c=a733_clock_acquire(&providers.shared.clocks,UINT64_C(0x5254430000000001),0,A733_CLOCK_RTC32K,limit,&rtc.clock);
        if(c==A733_CLOCK_BUSY)(void)sunstone_deadline_wait_until(now_us()+50);
    }
    if(c!=A733_CLOCK_OK){atomic_store(&rtc.dev.phase,OS_DEVICE_CLOSED);return -1;}
    /* The alarm line stays masked and inactive until an alarm is armed. */
    if(!gic_masked()||(gic_state()&6)){fail(1);return -1;}
    struct a733_rtc_ops ops={
        SS_STACK_BIND(a733_rtc_ops.now_us, ops_now),
        SS_STACK_BIND(a733_rtc_ops.read, ops_read),
        SS_STACK_BIND(a733_rtc_ops.write, ops_write)
    };
    if(!a733_rtc_open_rc(&rtc.rtc,&ops,&rtc,limit)){
        /* An RTC that does not answer the OS-start attempt is not a fault yet: the open only read, so nothing needs
         * undoing but the clock claim, and the application's first open tries again and reports the RTC absent then
         * (the start's comment in os_rtc_task). Recording it here would make the service absent before any client
         * asked, and leave a failure record on a board without this RTC. */
        if(start&&a733_clock_release(&providers.shared.clocks,&rtc.clock,lease_now()+50000)==A733_CLOCK_OK){
            rtc.clock=(struct a733_clock_token){0};memset(&rtc.rtc,0,sizeof(rtc.rtc));
            atomic_store(&rtc.dev.phase,OS_DEVICE_CLOSED);return -1;
        }
        fail(2);return -1;
    }
    rtc.info.initial=*(struct ss_rtc_time *)&rtc.rtc.snapshot.initial;
    rtc.info.clock_control=rtc.rtc.snapshot.clock_control;rtc.info.clock_status=rtc.rtc.snapshot.clock_status;
    rtc.info.prescaler=rtc.rtc.prescaler;rtc.info.calibration=rtc.rtc.calibration;rtc.info.oscillator=rtc.rtc.oscillator;
    rtc.info.source=rtc.rtc.read_source;
#ifdef SUNSTONE_SYSINFO
    os_obs_clock_readback(&observed_clock,rtc.info.source==A733_RTC_READ_EXTERNAL?32768:0,rtc.info.source,1);
#endif
    rtc.info.opened_ticks=ss_counter_ticks();
    memset(&rtc.sw,0,sizeof(rtc.sw));
    atomic_store(&rtc.dev.phase,OS_DEVICE_OPEN);
    if(!(rtc.a&SS_RTC_KEEP_RC)&&rtc.rtc.read_source==A733_RTC_READ_RC_NORMAL&&do_select()<0)return -1;
    memcpy(&rtc.info.crystal,&rtc.sw,sizeof(rtc.sw));
    return 1;
}
/* The close of a closable service (closable()): 1 once CLOSED, -1 when a step failed. */
static int close_service(void)
{
    (void)os_device_close_begin(&rtc.dev);
    if(rtc.rtc.state==A733_RTC_ARMED){end_alarm(1);if(atomic_load(&rtc.dev.phase)==OS_DEVICE_FAULT)return -1;}
    atomic_store(&rtc.live,0);
    if(!gic_masked()){fail(8);return -1;}
    if(a733_clock_release(&providers.shared.clocks,&rtc.clock,lease_now()+50000)!=A733_CLOCK_OK){fail(9);return -1;}
    rtc.clock=(struct a733_clock_token){0};
    memset(&rtc.rtc,0,sizeof(rtc.rtc));
    atomic_store(&rtc.alarm_state,0);
    atomic_store(&rtc.dev.phase,OS_DEVICE_CLOSED);return 1;
}
static void serve(void)
{
    if(atomic_load_explicit(&rtc.request,memory_order_acquire)!=POSTED)return;
    const unsigned phase=atomic_load(&rtc.dev.phase);
    int r=-1;
    begin_operation();
    switch(rtc.op){
    case OPEN_OP:if(phase==OS_DEVICE_CLOSED)r=do_open(0);else if(phase==OS_DEVICE_OPEN)r=1;break;
    case SELECT_OP:
        if(phase==OS_DEVICE_OPEN&&rtc.rtc.state==A733_RTC_READY&&rtc.rtc.read_source==A733_RTC_READ_RC_NORMAL)r=do_select();
        break;
    case MEASURE_OP:
        if(phase==OS_DEVICE_OPEN&&rtc.rtc.state==A733_RTC_READY&&rtc.a>=1&&rtc.a<=20)r=measure(rtc.a);
        break;
    case SET_OP:
        /* The driver refuses an invalid day or time before any access and stays READY: a refusal, not a fault. */
        if(phase==OS_DEVICE_OPEN&&rtc.rtc.state==A733_RTC_READY)
            r=a733_rtc_set_time(&rtc.rtc,rtc.a,rtc.b,SS_STACK_BIND(a733_rtc_wait.pause, pause))?1:rtc.rtc.state==A733_RTC_READY?-1:(fail(3),-1);
        break;
    case READ_OP:
        if(phase==OS_DEVICE_OPEN&&(rtc.rtc.state==A733_RTC_READY||rtc.rtc.state==A733_RTC_ARMED||
                         rtc.rtc.state==A733_RTC_FIRED||rtc.rtc.state==A733_RTC_CANCELLED)){
            struct a733_rtc_time t;
            if(a733_rtc_read(&rtc.rtc,&t)){memcpy(&rtc.time,&t,sizeof(t));rtc.time_ticks=ss_counter_ticks();r=1;}else fail(4);
        }
        break;
    case ARM_OP:
        if(phase==OS_DEVICE_OPEN&&rtc.rtc.state==A733_RTC_READY&&atomic_load(&rtc.alarm_state)==0){
            struct a733_rtc_time t;
            memset(&rtc.alarm,0,sizeof(rtc.alarm));atomic_store(&rtc.irq_flag,0);
            rtc.alarm.seconds=rtc.a;
            if(!a733_rtc_read(&rtc.rtc,&t)){fail(5);break;}
            rtc.alarm.armed=*(struct ss_rtc_time *)&t;
            atomic_store_explicit(&rtc.live,1,memory_order_release);
            rtc.alarm.arm_ticks=ss_counter_ticks();
            if(!a733_rtc_arm(&rtc.rtc,rtc.a)){
                /* Refused before any access (the driver stays READY), or failed after one. */
                atomic_store_explicit(&rtc.live,0,memory_order_release);
                if(rtc.rtc.state!=A733_RTC_READY)fail(6);
                break;
            }
            rtc.alarm.arm_ticks=ss_counter_ticks();
            rtc.alarm.target_day=rtc.rtc.snapshot.target_day;rtc.alarm.target_hms=rtc.rtc.snapshot.target_hms;
            /* Generous bound: the RC second is about 1.1 s; allow 2 s per second plus 2 s. */
            rtc.alarm_deadline_us=now_us()+(uint64_t)(rtc.a*2+2)*1000000;
            int g=0;for(unsigned i=0;i<100&&!g;++i){g=gicv3_spi_rearm(&rtc.gic);if(g<0)break;if(!g)(void)sunstone_deadline_wait_until(now_us()+10);}
            if(g<=0){fail(7);break;}
            atomic_store(&rtc.alarm_state,POSTED);r=1;
        }
        break;
    case CLOSE_OP:
        if(closable())r=close_service();
        else if(phase==OS_DEVICE_CLOSED)r=1;
        break;
    default:break;
    }
    /* A fault outside a stop that the close can settle: the service is unavailable, and the close cancels its alarm,
     * masks the line and releases the clock. */
    if(os_device_contain(&rtc.dev,settles(rtc.dev.fault_step)))(void)close_service();
    rtc.result=r;
    atomic_store_explicit(&rtc.request,DONE,memory_order_release);
    os_application_wake_task(rtc.waiter);
}
void os_rtc_task(void *unused)
{
    (void)unused;
    if(sunstone_deadline_register()!=1)for(;;)vTaskSuspend(NULL);
    /* The RTC keeps an alarm armed across a reset, and one that fires later holds the level line. The owner touches the
     * RTC only once the application has asked for it: before its first request it disarms such an alarm, so that the
     * application's own alarms start from a quiet RTC, as the open requires. An RTC that does not answer faults the
     * service, which refuses its calls; the board runs on. */
    unsigned quieted=0;
    const struct a733_rtc_ops ops={
        SS_STACK_BIND(a733_rtc_ops.now_us, ops_now),
        SS_STACK_BIND(a733_rtc_ops.read, ops_read),
        SS_STACK_BIND(a733_rtc_ops.write, ops_write)
    };
    /* The calendar runs on the 32.768 kHz crystal from OS start, when the crystal is healthy (do_open selects it; an
     * unhealthy one leaves the RC): the card gate's boot-loop window (include/a733_card_fel_gate.h) counts in RTC
     * seconds, and the RC's are about 1.19 s (docs/status/buses-rtc.md), so on the RC 10 minutes would be about 12 to
     * 14. The RTC domain keeps the selection across watchdog resets, so after the first boot of a power epoch the open
     * finds the crystal already selected. The open needs a quiet RTC, so the start quiets a kept alarm first; the device
     * closes again at once and an application opens it as before. If the RTC does not answer here, the application's
     * first request tries again and the service reports the RTC absent then. */
    {
        struct a733_rtc scratch;unsigned found=0;
        if(a733_rtc_quiet_alarm(&scratch,&ops,NULL,lease_now()+20000,&found)){
            quieted=1;os_service_ready(OS_SERVICE_RTC);
            if(atomic_load(&rtc.dev.phase)==OS_DEVICE_CLOSED&&do_open(1)==1){
                if(a733_clock_release(&providers.shared.clocks,&rtc.clock,lease_now()+50000)!=A733_CLOCK_OK)fail(9);
                else{
                    (void)os_device_close_begin(&rtc.dev);
                    rtc.clock=(struct a733_clock_token){0};
                    memset(&rtc.rtc,0,sizeof(rtc.rtc));
                    atomic_store(&rtc.dev.phase,OS_DEVICE_CLOSED);
                }
            }
        }
    }
    for(;;){
        uint64_t next=now_us()+10000000;
        if(!quieted&&atomic_load_explicit(&rtc.request,memory_order_acquire)==POSTED){
            struct a733_rtc scratch;unsigned found=0;
            quieted=1;
            if(a733_rtc_quiet_alarm(&scratch,&ops,NULL,lease_now()+20000,&found))os_service_ready(OS_SERVICE_RTC);
            else{fail(8);os_service_absent(OS_SERVICE_RTC);}
        }
        serve();
        if(atomic_load_explicit(&rtc.irq_flag,memory_order_acquire)&&atomic_load(&rtc.alarm_state)==POSTED){
            atomic_store(&rtc.irq_flag,0);end_alarm(0);
        }else if(atomic_load(&rtc.alarm_state)==POSTED){
            if(now_us()>=rtc.alarm_deadline_us)end_alarm(1);
            else if(rtc.alarm_deadline_us<next)next=rtc.alarm_deadline_us;
        }
        if(atomic_load(&rtc.dev.quiesce_wanted)&&atomic_load(&rtc.request)!=POSTED){
            if(closable()){rtc.op=CLOSE_OP;atomic_store(&rtc.request,POSTED);continue;}
            if(atomic_load(&rtc.dev.phase)==OS_DEVICE_CLOSED)atomic_store(&rtc.dev.quiesced,1);
        }
#ifdef SUNSTONE_SYSINFO
        os_obs_device_state(&observed,atomic_load(&rtc.dev.phase),rtc.dev.fault_step,rtc.dev.fault_value);
#endif
        /* Alarm teardown may have taken the notification for a new request. */
        if(atomic_load_explicit(&rtc.request,memory_order_acquire)==POSTED)continue;
        if(now_us()<next)(void)sunstone_deadline_wait_until(next);
    }
}
int os_rtc_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
/* A FAULT service that its close can settle first gets that close: DONE when every close step read back, FAULT (site
 * 0x921) when one failed or when the close cannot settle the driver (apps/os/device-fault.h). The report value is the
 * fault step << 24. */
static enum os_quiesce_result quiesce_step(struct os_quiesce *q){return os_device_quiesce_step(&rtc.dev,q);}
static struct os_quiesce rtc_quiesce={.owner=OS_QUIESCE_RTC,.order=OS_QUIESCE_DEVICES,.step=quiesce_step,
    .device=OS_QUIESCE_DEVICE(OS_SERVICE_RTC)};
int os_rtc_start(void)
{
    SS_STACK_TARGET(os_quiesce.step, quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&rtc_quiesce))return 0;
    rtc.gic=(struct gicv3_spi){GICD,228};
    owner=os_guarded_task_create_affinity(os_rtc_task,"os-rtc",2048,NULL,4, &owner_tcb,1);
    return owner!=NULL;
}

/* --- application calls ---------------------------------------------------------------------------------------------- */
static int call(unsigned op,uint32_t a,uint32_t b)
{
    if(atomic_load(&rtc.dev.quiesce_wanted))return -1;
    /* The first call starts the service: the owner touches the RTC when it serves that request. A service a fault made
     * unavailable refuses the open: no device. */
    if(os_service_open(OS_SERVICE_RTC)<0&&op==OPEN_OP)return -1;
    const unsigned state=atomic_load_explicit(&rtc.request,memory_order_acquire);
    if(state==DONE){
        if(rtc.op!=op)return -1;
        const int r=rtc.result;
        atomic_store_explicit(&rtc.request,0,memory_order_release);
        return r;
    }
    if(state==POSTED)return rtc.op==op?0:-1;
    rtc.op=op;rtc.a=a;rtc.b=b;rtc.waiter=xTaskGetCurrentTaskHandle();
    atomic_store_explicit(&rtc.request,POSTED,memory_order_release);
    xTaskNotifyGive(owner);
    return 0;
}
int ss_rtc_open(struct ss_rtc_info *info)
{return ss_rtc_open_with(info,0);}
int ss_rtc_open_with(struct ss_rtc_info *info,uint32_t flags)
{int r=call(OPEN_OP,flags,0);if(r==1&&info)*info=rtc.info;return r;}
int ss_rtc_select_crystal(struct ss_rtc_switch *record)
{int r=call(SELECT_OP,0,0);if(r==1&&record)*record=*(struct ss_rtc_switch *)&rtc.sw;return r;}
int ss_rtc_measure(unsigned seconds,struct ss_rtc_rate *rate)
{int r=call(MEASURE_OP,seconds,0);if(r==1&&rate)*rate=rtc.rate;return r;}
int ss_rtc_set(uint32_t day,uint32_t hms){return call(SET_OP,day,hms);}
int ss_rtc_read(struct ss_rtc_time *t,uint64_t *ticks)
{int r=call(READ_OP,0,0);if(r==1&&t){*t=rtc.time;if(ticks)*ticks=rtc.time_ticks;}return r;}
int ss_rtc_arm(unsigned seconds){return seconds<1||seconds>10?-1:call(ARM_OP,seconds,0);}
int ss_rtc_alarm(struct ss_rtc_alarm *a)
{
    if(!a)return -1;
    const unsigned s=atomic_load_explicit(&rtc.alarm_state,memory_order_acquire);
    if(s==DONE){*a=rtc.alarm;return 1;}
    return atomic_load(&rtc.dev.phase)==OS_DEVICE_FAULT?-1:0;
}
static int any_ready(void)
{return atomic_load(&rtc.request)==DONE||atomic_load(&rtc.alarm_state)==DONE||atomic_load(&rtc.dev.phase)==OS_DEVICE_FAULT;}
void ss_rtc_wait(uint32_t wait_us)
{
    const uint64_t until=now_us()+(wait_us?wait_us:1);
    if(os_application_wait_unless(until,any_ready)==SUNSTONE_DEADLINE_ERROR)ss_fail(0x759);
}
int ss_rtc_close(void){return call(CLOSE_OP,0,0);}
int ss_rtc_fault(uint32_t *step)
{
    if(step)*step=rtc.dev.fault_step;
    return rtc.dev.fault_step?1:0;
}

#ifdef SUNSTONE_SYSINFO
int os_rtc_obs_start(void)
{
    return os_obs_clock_register(&observed_clock,"clock/rtc") && os_obs_device_register(&observed,"rtc",OS_OBS_RTC,owner!=NULL,1);
}
#endif
