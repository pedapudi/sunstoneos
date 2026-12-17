/* Continuous thermal service for the integrated OS image. Its driver
 * adapters follow the deleted standalone thermal image.
 * It reads the five channels every 25 ms or on the THS interrupt for as long as the OS runs
 * and feeds each result to the fixed board policy. A CRITICAL level stops the OS (apps/os/cpu-return.c). A driver
 * fault or a lost owner is a device fault: the record is kept, the thermal service reports unavailable and the
 * supervisor stops watching it, and the OS runs on. The load stays CRITICAL, so no clock may rise without a temperature
 * reading (the clock path enforces it). Faults release the owner's own clock token and mask its interrupt. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "application.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "owner-memory.h"
#include "platform.h"
#include "board.h"
#include "a733_thermal.h"
#include "a733_thermal_native.h"
#include "gicv3_spi.h"
#include "a733_mapping_check.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "boot.h"
#include <string.h>
#include "thermal-report.h"
static struct os_thermal_service {
    struct a733_thermal driver;
    struct a733_thermal_config config;
    struct a733_clock_token token;
    struct gicv3_spi irq;
    struct a733_thermal_policy policy;
    StaticTask_t task;TaskHandle_t handle;
    atomic_uint failed,pending;
    unsigned active,retaining,masked;
    uint64_t next_read,rearm_deadline;
    uint32_t cpu_critical_millicelsius;
    uint32_t critical_word;               /* the reading behind a CRITICAL stop, for the failure record (critical_reading) */
    unsigned critical_close;              /* CRITICAL began a stop; this task steps the CPU clock's close before retaining */
} thermal;
SS_LINKED_TASKS(thermal, thermal.task);
/* The host copies this optional telemetry after the owner has stopped. All
 * fields have one writer, the thermal task; live readers need its deadline
 * certificate rather than an unsynchronized snapshot of these counters. */
struct os_thermal_wake_record {
    uint64_t begin_us,last_us,waits,notifications,deadlines,errors;
} os_thermal_wake_record;
static atomic_uint thermal_stop_authorized;
static enum os_quiesce_result thermal_quiesce_step(struct os_quiesce *q)
{
    if(os_quiesce_result(q)==OS_QUIESCE_DONE)return OS_QUIESCE_DONE;
    /* After a fault the driver has left its block in reset (a733_thermal.c contain) and the task has ended. */
    if(os_quiesce_recorded(q))return OS_QUIESCE_FAULT;
    if(!os_quiesce_drained_before(OS_QUIESCE_THERMAL)){
        (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_SITE(THERMAL),0x701,SUNSTONE_CRUMB_HERE());
        return OS_QUIESCE_FAULT;
    }
    atomic_store_explicit(&thermal_stop_authorized,1,memory_order_release);
    if(thermal.handle)xTaskNotifyGive(thermal.handle);
    return os_quiesce_result(q);
}
static struct os_quiesce thermal_quiesce={.owner=OS_QUIESCE_THERMAL_OWNER,
    .order=OS_QUIESCE_THERMAL,.step=thermal_quiesce_step,.device=OS_QUIESCE_DEVICE(OS_SERVICE_THERMAL)};
/* Recognition may run before the thermal task or the first complete sensor
 * set. Keep load reduced until all channels have valid, nonstale readings. */
/* One publication binds level to the inclusive freshness deadline. The
 * architectural counter divided by 24 fits in the remaining 62 bits. */
static _Atomic uint64_t load_state=A733_THERMAL_THROTTLE;
int os_thermal_throttled(void)
{
    uint64_t state=atomic_load_explicit(&load_state,memory_order_acquire);
    uint64_t now=a733_smp_counter()/24;
    /* A refresh can race the counter read. A reader that would report stale
     * rechecks the publication once before deciding to sleep for recovery. */
    if((state&3)==A733_THERMAL_NORMAL&&now>(state>>2))
        state=atomic_load_explicit(&load_state,memory_order_acquire);
    return (state&3)!=A733_THERMAL_NORMAL||now>(state>>2);
}
/* Two slots let a higher-priority reader finish even if it preempts the owner
 * mid-publication. The owner overwrites only the older slot. The generation
 * check detects a reader that overlaps two publications. */
_Static_assert(sizeof(struct ss_thermal_status)%sizeof(uint64_t)==0,"status word layout");
static _Atomic uint64_t status_words[2][sizeof(struct ss_thermal_status)/sizeof(uint64_t)];
static _Atomic uint64_t status_generation;

static void publish_status(uint64_t load)
{
    const struct a733_thermal_policy *p=&thermal.policy;
    struct ss_thermal_status sample={.level=load&3,.deadline_us=load>>2,.start_us=p->start_us,
        .sequence=p->sequence,.seen=p->seen,.passive=p->passive,.stale=p->stale};
    memcpy(sample.millicelsius,p->millicelsius,sizeof(sample.millicelsius));
    uint64_t words[sizeof(sample)/sizeof(uint64_t)];
    memcpy(words,&sample,sizeof(words));
    uint64_t generation=atomic_load_explicit(&status_generation,memory_order_relaxed)+1;
    atomic_thread_fence(memory_order_release);
    for(unsigned i=0;i<sizeof(words)/sizeof(words[0]);++i)
        atomic_store_explicit(&status_words[generation&1][i],words[i],memory_order_relaxed);
    atomic_store_explicit(&status_generation,generation,memory_order_release);
#ifdef SUNSTONE_SYSINFO
    os_obs_thermal(p,(load&3)==A733_THERMAL_CRITICAL ? A733_THERMAL_CRITICAL : a733_thermal_policy_level(p));
#endif
}

void ss_thermal_status(struct ss_thermal_status *out)
{
    for(;;){
        uint64_t generation=atomic_load_explicit(&status_generation,memory_order_acquire);
        if(!generation){*out=(struct ss_thermal_status){.level=A733_THERMAL_THROTTLE};break;}
        uint64_t words[sizeof(*out)/sizeof(uint64_t)];
        for(unsigned i=0;i<sizeof(words)/sizeof(words[0]);++i)
            words[i]=atomic_load_explicit(&status_words[generation&1][i],memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if(atomic_load_explicit(&status_generation,memory_order_relaxed)==generation){
            memcpy(out,words,sizeof(*out));break;
        }
    }
    out->now_us=a733_smp_counter()/24;
    out->cause=(out->level!=A733_THERMAL_NORMAL?1u:0)|(out->now_us>out->deadline_us?2u:0)|(out->seen!=31?4u:0);
}
static uint64_t fresh_until(void)
{
    uint64_t until=thermal.policy.start_us;
    if(a733_thermal_policy_seen(&thermal.policy)==31){
        until=UINT64_MAX;
        for(unsigned i=0;i<5;++i)if(thermal.policy.seen_us[i]<until)until=thermal.policy.seen_us[i];
    }
    return until+A733_THERMAL_STALE_US;
}
/* The reading table is a ring of OS_THERMAL_ROWS rows that the owner fills at 8 rows a second, overwriting the oldest:
 * count is the number of rows written since boot and row n lives at n % capacity. The one reader is the report of the
 * first activity window (os_thermal_record_begin to os_thermal_record_end): from its begin the rows of the window are
 * kept, so a window longer than the ring sets overflow and loses its later rows, and once the window is published the
 * table is frozen, because the report stays readable unchanged. Readers acquire the count; rows of a published window
 * never change. No allocation, I/O, wait or additional THS read occurs here. */
/* The first count publication releases this immutable cadence origin to the
 * recognizer, which publishes its selected first slot in the version 2 header. */
static uint64_t thermal_record_origin_us;
/* One object at one address, which the runner reads after the return: "used" keeps the compiler from splitting
 * it into a global per member. */
static __attribute__((used)) struct os_thermal_readings {
    struct os_thermal_reading *rows;
    unsigned capacity;
    atomic_uint count,overflow;
    uint64_t next;
} readings;
static struct os_thermal_window {
    struct os_thermal_report header;
    unsigned first;
    atomic_uint collecting,ready;
} window;
static void record_reading(uint64_t now,enum a733_thermal_level level)
{
    if(now<readings.next&&level!=A733_THERMAL_CRITICAL)return;
    unsigned n=atomic_load_explicit(&readings.count,memory_order_relaxed);
    /* Startup throttling precedes complete sensor coverage. Its first usable
     * sample must be recorded before publish_load releases that throttling. */
    if(!n&&level!=A733_THERMAL_CRITICAL&&(thermal.policy.seen!=31||thermal.policy.stale))return;
    /* The first usable row starts the immutable record phase. Partial startup
     * sensor sets cannot establish a slot that no usable row can cover. */
    if(!readings.next){thermal_record_origin_us=now;readings.next=now;}
    /* The first window's rows stay as they are once it is complete or the ring is full, so no slot follows: a slot left
     * in the past would end every wait of the owner at once (idle_deadline), and it would hold core 0. */
    if(atomic_load_explicit(&window.ready,memory_order_acquire)){readings.next=UINT64_MAX;return;}
    if(atomic_load_explicit(&window.collecting,memory_order_acquire)&&n-window.first==readings.capacity){
        atomic_store_explicit(&readings.overflow,1,memory_order_release);readings.next=UINT64_MAX;return;}
    struct os_thermal_reading *r=&readings.rows[n%readings.capacity];
    r->time_us=now;r->sequence=thermal.policy.sequence;r->seen=thermal.policy.seen;
    r->stale=thermal.policy.stale;r->level=(uint8_t)level;r->sensor=thermal.policy.sensor;
    for(unsigned i=0;i<5;++i){
        r->millicelsius[i]=thermal.policy.millicelsius[i];
        uint64_t age=now-((r->seen&(1u<<i))?thermal.policy.seen_us[i]:thermal.policy.start_us);
        r->age_us[i]=age>UINT32_MAX?UINT32_MAX:(uint32_t)age;
    }
    /* Advance the absolute 125 ms phase, skipping missed slots. Never invent
     * a historical sample to fill a scheduling delay. */
    if(now>=readings.next)
        readings.next+=(1+(now-readings.next)/125000)*125000;
    atomic_store_explicit(&readings.count,n+1,memory_order_release);
}
/* Only the application's main task writes the first window. Publish once; the USB owner
 * acquires it before copying any header/row bytes. Later activity windows leave
 * it intact, so acknowledgments cannot change a paged diagnostic response. */
void os_thermal_record_begin(void)
{
    if(atomic_load_explicit(&window.ready,memory_order_relaxed)||atomic_load_explicit(&window.collecting,memory_order_relaxed))return;
    unsigned n=atomic_load_explicit(&readings.count,memory_order_acquire);
    /* The row before the window opens it; the owner keeps every row from it once collecting is set. */
    window.first=n?n-1:0;atomic_store_explicit(&window.collecting,1,memory_order_release);
    window.header.begin_us=a733_smp_counter()/24;
    window.header.recognition_generation=os_application_activity_generation();
}
void os_thermal_record_end(int success)
{
    if(!atomic_load_explicit(&window.collecting,memory_order_relaxed)||atomic_load_explicit(&window.ready,memory_order_relaxed))return;
    unsigned n=atomic_load_explicit(&readings.count,memory_order_acquire);
    struct os_thermal_report *h=&window.header;
    h->end_us=a733_smp_counter()/24;h->magic=OS_THERMAL_REPORT_MAGIC;h->version=2;
    h->rows=n-window.first;h->row_bytes=sizeof(struct os_thermal_reading);
    h->scheduled_first_us=0;
    if(h->rows){
        /* A nonzero acquired count publishes the producer's immutable origin. */
        h->scheduled_first_us=thermal_record_origin_us;
        uint64_t first=readings.rows[window.first%readings.capacity].time_us;
        h->scheduled_first_us+=(first-thermal_record_origin_us)/125000*125000;
    }
    h->bytes=sizeof(*h)+h->rows*h->row_bytes;
    h->epoch=os_boot()->epoch;h->generation=os_boot()->generation;
    h->overflow=atomic_load_explicit(&readings.overflow,memory_order_acquire);
    h->cpu_critical_millicelsius=thermal.policy.cpu_critical_millicelsius;h->recognition_ok=success!=0;
    atomic_store_explicit(&window.ready,1,memory_order_release);
}
size_t os_thermal_report_capacity(void)
{return sizeof(struct os_thermal_report)+(size_t)readings.capacity*sizeof(*readings.rows);}
int os_thermal_report_copy(uint64_t expected,uint32_t offset,size_t bytes,
    uint8_t *out,size_t *copied,uint32_t *total)
{
    if(!out||!copied||!total)return -1;
    *copied=0;*total=0;
    if(!bytes)return -1;
    if(!atomic_load_explicit(&window.ready,memory_order_acquire))return 0;
    const struct os_thermal_report *h=&window.header;*total=h->bytes;
    if((expected&&expected!=h->recognition_generation)||offset>*total||bytes>*total-offset)return -1;
    size_t head=offset<sizeof(*h)?sizeof(*h)-offset:0;
    if(head>bytes)head=bytes;
    if(head)memcpy(out,(const uint8_t *)h+offset,head);
    /* The window's rows as one byte stream that starts at row first and wraps at the ring's end. */
    const size_t ring=(size_t)readings.capacity*sizeof(*readings.rows);
    size_t at=((size_t)(window.first%readings.capacity)*sizeof(*readings.rows)+(offset+head-sizeof(*h)))%ring;
    for(size_t done=head;done<bytes;){
        size_t run=bytes-done<ring-at?bytes-done:ring-at;
        memcpy(out+done,(const uint8_t *)readings.rows+at,run);
        done+=run;at=0;
    }
    *copied=bytes;return 1;
}
/* The bound of one driver operation (a read of the five channels, or the stop): the policy's staleness period, after
 * which a reading no longer counts as fresh and the policy throttles whatever the read then returns
 * (A733_THERMAL_STALE_US, the thermal zones' polling delay). It does not take a stop's bound: the sampling goes on while
 * the earlier classes stop, and one of them past its bound would make the next read a thermal fault. */
static uint64_t deadline(void){return a733_smp_counter()/24+A733_THERMAL_STALE_US;}
static int live(void)
{return board_live(NULL)&&!atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)&&
    !atomic_load_explicit(&thermal.failed,memory_order_acquire);}
static int owner(void)
{return thermal.handle&&xTaskGetCurrentTaskHandle()==thermal.handle&&live();}
/* 1 ready, 0 not ready, 2 ready except that another core is inside the clock lease registry at this moment (the status
 * is a try-lock): that is a retry, not a refusal. */
int os_cpu_return_thermal_ready(void)
{
    if(!(thermal.active&&thermal.driver.initialized&&!thermal.driver.fault&&!thermal.retaining&&
         !atomic_load_explicit(&thermal.failed,memory_order_acquire)))return 0;
    const enum a733_clock_result token=a733_clock_token_status(&providers.shared.clocks,&thermal.token);
    return token==A733_CLOCK_OK?1:token==A733_CLOCK_BUSY?2:0;
}
/* Which predicates fail, one bit each, for the refusal record of the entry guard. */
uint32_t os_cpu_return_thermal_state(void)
{
    return (thermal.active?0:1)|(thermal.driver.initialized?0:2)|(thermal.driver.fault?4:0)|(thermal.retaining?8:0)|
        (atomic_load_explicit(&thermal.failed,memory_order_acquire)?16:0)|
        (a733_clock_token_status(&providers.shared.clocks,&thermal.token)==A733_CLOCK_OK?0:32)|(board_live(NULL)?0:64)|
        (atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)?256:0);
}
static int now(void *v,uint64_t *n)
{return v==&thermal?a733_counter_clock_now(&providers.shared.counter,n):0;}
static int enter(void *v,uint64_t d)
{return v==&thermal&&owner()?a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,d):-1;}
static void leave(void *v)
{if(v==&thermal)a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
static void retain(void *v)
{if(v==&thermal)(void)a733_platform_lock_retain(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
static const struct a733_mapping_rule device_rule={A733_MAPPING_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_OUTER}},0,1};
static int device(uintptr_t a)
{return a733_mapping_check(aarch64_device_translate,a,a,&device_rule);}
static int mappings(void)
{
    static const uintptr_t a[]={0x02002000,0x02002518,0x02002fc0,0x02002fe4,0x02522000,0x03006244,0x03006248,
        0x0300624c,0x07090160,0x03400000,0x03400108};
    for(unsigned i=0;i<sizeof(a)/sizeof(*a);++i)if(!device(a[i]))return 0;
    /* The CPU-L, CPU-B and DSU PLL pages that os_cpu_admit reads. */
    static const uintptr_t cpu[]={0x08871000,0x08872000,0x08873000};
    for(unsigned i=0;i<3;++i)if(!device(cpu[i]))return 0;
    return 1;
}
static int read_register(void *v,uintptr_t a,uint32_t *out)
{return v==&thermal&&owner()&&thermal.driver.held&&!atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)&&
    a733_thermal_native_read(NULL,a,out);}
static int write_register(void *v,uintptr_t a,uint32_t value)
{return v==&thermal&&owner()&&thermal.driver.held&&!atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)&&
    a733_thermal_native_write(NULL,a,value);}
static int authorize(void *v,const struct a733_thermal_config *c,const struct a733_clock_token *token)
{
    return v==&thermal&&owner()&&mappings()&&c->owner==thermal.config.owner&&c->handoff==thermal.config.handoff&&
        c->startup_deadline_us==thermal.config.startup_deadline_us&&c->apb1==thermal.config.apb1&&
        c->apb1_hz==thermal.config.apb1_hz&&c->configure_adc_clock==thermal.config.configure_adc_clock&&
        c->alarm_mask==31&&c->critical_mask==31&&!memcmp(c->limits,thermal.config.limits,sizeof(c->limits))&&
        token->id==thermal.token.id&&token->owner==thermal.token.owner&&token->shared==thermal.token.shared&&
        token->exclusive==thermal.token.exclusive&&
        a733_clock_token_status(&providers.shared.clocks,&thermal.token)==A733_CLOCK_OK;
}
static void cancel_from(uint32_t site,const void *here)
{
 os_npu_thermal(0,1,0,a733_smp_counter()/24,OS_NPU_STOP_THERMAL_CANCEL);
 atomic_store_explicit(&load_state,A733_THERMAL_CRITICAL,memory_order_release);
 publish_status(A733_THERMAL_CRITICAL);
 atomic_store_explicit(&thermal.failed,1,memory_order_release);
 uint32_t value=thermal.critical_word?thermal.critical_word:thermal.driver.fault_site;
 if(!os_quiesce_fault_at(&thermal_quiesce,thermal.driver.fault_order,site,value,here))board_fail_at(site,value,here);}
/* Each cancel() and fault() call site records its own line and address. */
#define cancel() cancel_from(SUNSTONE_CRUMB_FAIL_SITE(THERMAL),SUNSTONE_CRUMB_HERE())
static void publish_load(enum a733_thermal_level level)
{
    if(level==A733_THERMAL_NORMAL&&a733_thermal_policy_seen(&thermal.policy)!=31)
        level=A733_THERMAL_THROTTLE;
    uint64_t next=(fresh_until()<<2)|level;
    uint64_t previous=atomic_exchange_explicit(&load_state,next,memory_order_release);
    publish_status(next);
    uint64_t now=a733_smp_counter()/24;
    if((previous&3)!=(next&3)||((now>(previous>>2))!=(now>(next>>2))))
        os_application_wake_main();
}
/* The recognizer backs off at its checkpoints during THROTTLE, and new GPU
 * placements use the CPU. CRITICAL closes admission through board_fail.
 * The policy calls this only from a733_thermal_policy_update, after which
 * step() records the final policy fields before failing the board. */
static int policy(void *v,enum a733_thermal_level level)
{
    if(v!=&thermal)return -1;
    return level==A733_THERMAL_CRITICAL?0:1;
}
/* IRQ callbacks share the SMP kernel critical section with task rearm. They
 * never inspect driver fields, touch THS status or enter the platform mutex. */
void os_thermal_irq(void)
{
    UBaseType_t saved=taskENTER_CRITICAL_FROM_ISR();
    if(!thermal.masked){thermal.masked=1;if(!gicv3_spi_mask(&thermal.irq))atomic_store_explicit(&thermal.failed,1,memory_order_release);}
    atomic_store_explicit(&thermal.pending,1,memory_order_release);
    taskEXIT_CRITICAL_FROM_ISR(saved);
    /* The owner sleeps between readings; the interrupt wakes it for the reading it announces. */
    BaseType_t woken=pdFALSE;
    if(thermal.handle)vTaskNotifyGiveFromISR(thermal.handle,&woken);
    portYIELD_FROM_ISR(woken);
}
static int mask(void)
{
    taskENTER_CRITICAL();int ok=1;
    if(!thermal.masked){thermal.masked=1;ok=gicv3_spi_mask(&thermal.irq);}
    taskEXIT_CRITICAL();
    return ok;
}
static int rearm(void)
{
    int ok=1;taskENTER_CRITICAL();
    if(live()&&!atomic_load_explicit(&thermal.pending,memory_order_acquire)&&thermal.masked){
        uint64_t now=a733_smp_counter()/24;
        if(thermal.rearm_deadline&&now>=thermal.rearm_deadline)ok=0;
        else {
            int r=gicv3_spi_rearm(&thermal.irq);
            if(r==1){thermal.masked=0;thermal.rearm_deadline=0;}
            else if(r<0)ok=0;
            /* Preserve the GIC propagation availability budget in elapsed
             * time; extra device notifications do not consume attempts. */
            else if(!thermal.rearm_deadline)thermal.rearm_deadline=now+100000;
        }
    }
    taskEXIT_CRITICAL();return ok;
}
/* A stop returns no report, so the failure record (RTC word 0x11c, the "value" of the first board failure) carries the reading that
 * caused a CRITICAL stop: bit 31 set; bit 30 the channel is critical for lack of a reading (stale), its value then the last one;
 * bits 26:24 the lowest critical channel (the channel that tripped, else the one the policy last read); bits 23:0 its millicelsius,
 * clamped to 0..0xffffff. A driver fault still records the driver's fault site, which has bit 31 clear. */
static uint32_t critical_reading(void)
{
    unsigned mask=thermal.policy.critical?thermal.policy.critical:(1u<<thermal.policy.sensor),i=0;
    while(i<4&&!(mask&(1u<<i)))++i;
    int32_t c=thermal.policy.millicelsius[i];
    if(c<0)c=0;
    if(c>0xffffff)c=0xffffff;
    return 0x80000000u|((thermal.policy.stale&(1u<<i))?0x40000000u:0)|((uint32_t)i<<24)|(uint32_t)c;
}
/* The thermal owner lost its liveness (owner() false) without a reading or a driver fault behind it. The value word then holds
 * 0x20000000 | which terms of live() failed: bit 0 board_live, 2 the clock provider failed, 3 the thermal service failed,
 * 5 the platform register lock is retained; bits 10:8 board_live_refusal() >> 28 (bit 8 board fatal). */
static uint32_t lost_liveness(void)
{
#ifdef SUNSTONE_A733_USB_FAILURE_TEST
    /* The diagnostic build reports the USB2 host platform's first fault instead when it failed the clock registry:
     * 0xb0000000, its fault line (a733_usb2_platform.c) in bits 8:0, the Type-C provider revoked before it in bit 9,
     * the Type-C power task's stop reason in bits 12:10, the provider's own fault in bit 13 with its state in bits
     * 18:14, and the provider's present state in bits 23:19. Otherwise the retaining call's return address. */
    if(atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)&&a733_clock_failed_by){
        const struct a733_usb2_platform *p=&board.host.platform;const struct a733_typec *t=&board.typec.provider;
        /* Revoked first with neither a provider fault nor a power-task stop: the revoking call's return address. */
        if(p->failed&&p->fault_revoked&&!t->fault_record&&!board.typec.stop_reason&&t->observation_revoke)
            return t->observation_revoke;
        if(p->failed&&p->fault_revoked&&!t->fault_record&&!board.typec.stop_reason&&t->revoked_by)return (uint32_t)t->revoked_by;
        if(p->failed)return 0xb0000000u|(p->fault_line&0x1ffu)|!!p->fault_revoked<<9|(board.typec.stop_reason&7u)<<10|
            !!t->fault_record<<13|(t->fault_record&31u)<<14|((unsigned)t->state&31u)<<19;
        return (uint32_t)a733_clock_failed_by;
    }
#endif
    return 0x20000000u|(board_live(NULL)?0u:1u)|
        (atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)?4u:0u)|
        (atomic_load_explicit(&thermal.failed,memory_order_acquire)?8u:0u)|
        ((atomic_load_explicit(&providers.shared.locks.retained,memory_order_acquire)&1u)?32u:0u)|((board_live_refusal()>>28&7u)<<8);
}
static int fault_from(uint32_t site,const void *here)
{cancel_from(site,here);thermal.retaining=1;(void)mask();return -1;}
#define fault() fault_from(SUNSTONE_CRUMB_FAIL_SITE(THERMAL),SUNSTONE_CRUMB_HERE())
/* A CRITICAL reading stops the OS (power-plan D1): the stop recorded as thermal (a reset to the USB loader). This task is the CPU clock owner's only caller, and the clocks
 * that CRITICAL found raised are the ones to lower, so it keeps stepping the owner, which closes when the stop's CLOCK
 * class asks, and retains its own token only after that (cpu-close handoff). Until then the load stays CRITICAL: the
 * NPU is cancelled and no new GPU or CPU raise is admitted. Once no stop can begin, the fault fails the board. */
static int critical_from(uint32_t site,const void *here)
{
    thermal.critical_word=critical_reading();
    /* A CRITICAL reading that no stop can follow is the board's: it must not run on at that temperature. */
    if(!os_stop_critical(site,thermal.critical_word,here)){board_fail_at(site,thermal.critical_word,here);return fault_from(site,here);}
    os_npu_thermal(0,1,0,a733_smp_counter()/24,OS_NPU_STOP_THERMAL_CRITICAL);
    atomic_store_explicit(&load_state,A733_THERMAL_CRITICAL,memory_order_release);
    publish_status(A733_THERMAL_CRITICAL);
    os_application_wake_main();
    thermal.critical_close=1;
    return 1;
}
#define critical() critical_from(SUNSTONE_CRUMB_FAIL_SITE(THERMAL),SUNSTONE_CRUMB_HERE())
/* Owner task only. 1 after a completed bounded step, -1 once failed. */
static int step(void)
{
    if(thermal.critical_close){
        (void)mask();
        /* In a stop the owner is busy until its close is done (os_cpu_clock_busy). */
        if(os_cpu_clock_step(&thermal.policy)<0||!os_cpu_clock_busy())return fault();
        return 1;
    }
    /* A driver fault retained the clock token, which is what owner() then sees; the driver's own fault site names the
     * cause, and lost_liveness() would hide it behind the registry's flag. */
    if(!owner()&&!thermal.retaining){thermal.critical_word=thermal.driver.fault?0:lost_liveness();cancel();thermal.retaining=1;}
    if(thermal.retaining){(void)mask();return -1;}
    if(!thermal.active){
        enum a733_thermal_result r=a733_thermal_poll(&thermal.driver);
        uint64_t t;
        if(thermal.driver.fault||(r!=A733_THERMAL_READY&&r!=A733_THERMAL_PENDING&&r!=A733_THERMAL_BUSY))return fault();
        if(r!=A733_THERMAL_READY)return 1;
        if(!a733_counter_clock_now(&providers.shared.counter,&t)||!a733_thermal_policy_init(&thermal.policy,t,SS_STACK_BIND(a733_thermal_policy.notify, policy),&thermal)||
           !a733_thermal_policy_cpu_limit(&thermal.policy,thermal.cpu_critical_millicelsius))
            return fault();
#ifdef SUNSTONE_THERMAL_PERF_PASSIVE_MC
        if(!a733_thermal_policy_cpu_passive(&thermal.policy,SUNSTONE_THERMAL_PERF_PASSIVE_MC))
            return fault();
#endif
        thermal.active=1;
    }
    unsigned notified=atomic_exchange_explicit(&thermal.pending,0,memory_order_acq_rel);
    uint64_t n=a733_smp_counter()/24;
    if(notified||n>=thermal.next_read){
        if(!thermal.next_read)thermal.next_read=n;
        struct a733_thermal_sample sample;
        enum a733_thermal_result r=a733_thermal_read(&thermal.driver,deadline(),&sample);
        uint64_t t;
        enum a733_thermal_level level;
        if(!a733_counter_clock_now(&providers.shared.counter,&t))return fault();
        level=a733_thermal_policy_update(&thermal.policy,t,thermal.driver.fault?A733_THERMAL_INVALID:r,&sample);
        record_reading(t,level);
        /* A read that faulted the driver has already retained the clock token, and the next pass would find only the lost
         * owner. Stop now, with the driver's fault site as the failure value: it names the cause, which the reading behind
         * a CRITICAL level (from the invalid read) does not. */
        if(thermal.driver.fault){thermal.critical_word=0;return fault();}
        if(level==A733_THERMAL_CRITICAL)return critical();
        /* The final missing channel may arrive without changing policy level,
         * so the transition callback alone cannot release startup throttling. */
        publish_load(level);
        /* Fresh readings of every channel admit NPU work at NORMAL and at THROTTLE, which is a load hint
         * (include/a733_thermal.h); a CRITICAL reading stops the board above. Admission uses an exclusive deadline; the
         * policy's age==1 s remains fresh, so its equivalent boundary is one microsecond later. */
        os_npu_thermal(a733_thermal_policy_seen(&thermal.policy)==31,0,fresh_until()+1,t,OS_NPU_STOP_THERMAL_LEVEL);
        /* Keep the 25 ms phase. Completion time skips slots crossed during
         * a read; an early IRQ read leaves the next periodic deadline intact. */
        if(t>=thermal.next_read)
            thermal.next_read+=(1+(t-thermal.next_read)/25000)*25000;
    }else{
        /* Expire clock admission between reads without extra THS accesses.
         * Checkpoints independently enforce this same inclusive deadline. */
        uint64_t state=atomic_load_explicit(&load_state,memory_order_relaxed);
        if((state&3)==A733_THERMAL_NORMAL&&n>(state>>2)){
            enum a733_thermal_level level=a733_thermal_policy_update(&thermal.policy,n,A733_THERMAL_AGAIN,NULL);
            record_reading(n,level);
            if(level==A733_THERMAL_CRITICAL)return critical();
            publish_load(level);
            os_npu_thermal(0,1,0,n,OS_NPU_STOP_THERMAL_EXPIRED);
        }
    }
    if(!rearm())return fault();
    /* Snapshot the cached policy at its own deadline, including passes with
     * no THS read. Quantizing this through 25 ms reads can exceed 125 ms. */
    record_reading(a733_smp_counter()/24,a733_thermal_policy_level(&thermal.policy));
    /* After the thermal step, so a CRITICAL reading stops the OS first. A CPU clock fault is the clock owner's own,
     * recorded by it (apps/os/cpu.c refused): it leaves the CPU clocks where they are, and temperature monitoring goes on. */
    (void)os_cpu_clock_step(&thermal.policy);
    return 1;
}
/* THS interrupts wake the owner before these deadlines. Admission, GIC RWP
 * propagation and the CPU clock adapter expose no completion notification;
 * their existing one-millisecond retry interval uses the precise timer too.
 * Sampling and record slots retain separate absolute phases. */
static uint64_t idle_deadline(void)
{
    uint64_t now=a733_smp_counter()/24,until=thermal.next_read;
    if(!thermal.active||thermal.retaining||thermal.masked||!live()||os_cpu_clock_busy()||
       atomic_load_explicit(&thermal_stop_authorized,memory_order_acquire))
    {
        until=now+1000;
        if(thermal.rearm_deadline&&thermal.rearm_deadline<until)until=thermal.rearm_deadline;
        return until;
    }
    uint64_t state=atomic_load_explicit(&load_state,memory_order_relaxed);
    if((state&3)==A733_THERMAL_NORMAL&&(state>>2)+1<until)until=(state>>2)+1;
    if(readings.next&&readings.next<until)until=readings.next;
    return until;
}
/* The owner performs one stop operation per pass; it never waits inside a
 * supervisor callback. Keep sampling until the earlier classes have drained. */
static unsigned stop_masked;
static void thermal_stop_step(void)
{
    if(!live()){cancel();return;}
    if(!stop_masked){if(!mask()){cancel();return;}stop_masked=1;return;}
    if(*(volatile uint32_t *)(uintptr_t)thermal.irq.distributor&(UINT32_C(1)<<31))return;
    enum a733_thermal_result result=a733_thermal_stop(&thermal.driver,deadline());
    if(result==A733_THERMAL_BUSY)return;
    if(result!=A733_THERMAL_STOPPED||!live()){cancel();return;}
    sunstone_crumb(SUNSTONE_CRUMB_THERMAL_DONE,0);os_quiesce_complete(&thermal_quiesce);
}
/* The task's end after a fault. Retaining the token tells the clock registry that there is no temperature reading
 * (a733_clock_rise), on which the CPU clocks return to their boot points (apps/os/cpu.c returning_to_boot). This task
 * is the CPU clock owner's only caller, so it steps that owner until the return is done; then nothing is left to do. */
static void end(void)
{
    while(a733_clock_retain(&providers.shared.clocks,&thermal.token)==A733_CLOCK_BUSY)vTaskDelay(1);
    while(os_cpu_clock_busy()&&os_cpu_clock_step(&thermal.policy)>0)vTaskDelay(1);
    for(;;)vTaskSuspend(NULL);
}
void os_thermal_task(void *unused)
{
    (void)unused;
    if(!sunstone_deadline_register()){(void)fault();end();}
    os_thermal_wake_record.begin_us=a733_smp_counter()/24;
    for(;;){
        if(atomic_load_explicit(&thermal_stop_authorized,memory_order_acquire)&&os_quiesce_result(&thermal_quiesce)!=OS_QUIESCE_FAULT){
            thermal_stop_step();
            if(os_quiesce_result(&thermal_quiesce)==OS_QUIESCE_DONE)for(;;)vTaskSuspend(NULL);
        }else if(step()==1)BOARD_PROGRESS(OS_TASK_THERMAL);
        if(thermal.retaining)end();
        int result=sunstone_deadline_wait_until(idle_deadline());
        os_thermal_wake_record.last_us=a733_smp_counter()/24;
        ++os_thermal_wake_record.waits;
        if(result==SUNSTONE_DEADLINE_NOTIFIED)++os_thermal_wake_record.notifications;
        else if(result==SUNSTONE_DEADLINE_EXPIRED)++os_thermal_wake_record.deadlines;
        else {++os_thermal_wake_record.errors;(void)fault();end();}
    }
}
/* A lower CPU-only CRITICAL trip for a test image that exercises the stop without real heat: a build definition in
 * millicelsius, at most the vendor trip's 110 C. 0, the default, keeps the vendor trip. */
#ifndef SUNSTONE_THERMAL_TEST_CRITICAL_MC
#define SUNSTONE_THERMAL_TEST_CRITICAL_MC 0
#endif
_Static_assert(SUNSTONE_THERMAL_TEST_CRITICAL_MC>=0&&SUNSTONE_THERMAL_TEST_CRITICAL_MC<=110000,"test CRITICAL trip");
static int construct(void)
{
    if(!board_live(NULL)||!mappings())return 0;
    thermal.cpu_critical_millicelsius=SUNSTONE_THERMAL_TEST_CRITICAL_MC;
    thermal.irq=(struct gicv3_spi){0x03400000,A733_THERMAL_INTID};thermal.masked=1;
    atomic_init(&thermal.failed,0);atomic_init(&thermal.pending,0);
    /* The driver's startup runs over the task's first passes and is bounded by the hardware's own progress; its
     * configuration names no end. */
    thermal.config=(struct a733_thermal_config){.owner=A733_BOARD_THERMAL_OWNER,.handoff=A733_BOARD_THERMAL_HANDOFF,
        .startup_deadline_us=OS_NO_DEADLINE_US,.alarm_mask=A733_BOARD_THERMAL_ALARM_MASK,
        .critical_mask=A733_BOARD_THERMAL_CRITICAL_MASK};
    /* APB1 and GPADC24M are read, not expected: the FEL ROM leaves APB1 at PERI0/6 and boot0 at SYS24M/1 (stage 3
     * rerun, 1796773759089937026-957dc553), and the sensor works from either. The driver takes APB1 as it is, because
     * the bus clock is shared with every APB1 device, and gates GPADC24M on when it finds it off. It refuses only an
     * APB1 parent whose rate it cannot name and a GPADC24M that already runs from another parent, which some other
     * user chose. Read before the lease; startup compares them again under it. */
    uint32_t apb1,gpadc,oscillator;
    if(!a733_thermal_native_read(NULL,0x02002518,&apb1)||!a733_thermal_native_read(NULL,0x02002fc0,&gpadc)||
       !a733_thermal_native_read(NULL,0x07090160,&oscillator)||
       !a733_thermal_clock_fields(apb1,gpadc,oscillator,&thermal.config))return 0;
    static const uint16_t limits[3]=A733_BOARD_THERMAL_LIMITS;
    for(unsigned i=0;i<A733_BOARD_THERMAL_SENSORS;++i)thermal.config.limits[i]=(struct a733_thermal_limits){limits[0],limits[1],limits[2]};
    a733_clock_mask_t shared=A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC;
    a733_clock_mask_t exclusive=A733_CLOCK_THS;
    if(thermal.config.configure_adc_clock)exclusive|=A733_CLOCK_GPADC24M;else shared|=A733_CLOCK_GPADC24M;
    if(thermal.config.apb1>>24==3)shared|=A733_CLOCK_PERI0;
    if(a733_clock_acquire(&providers.shared.clocks,A733_BOARD_THERMAL_OWNER,shared,exclusive,deadline(),&thermal.token)!=A733_CLOCK_OK)return 0;
    struct a733_thermal_ops ops={
        .now_us=SS_STACK_BIND(a733_thermal_ops.now_us, now),
        .authorize=SS_STACK_BIND(a733_thermal_ops.authorize, authorize),
        .enter=SS_STACK_BIND(a733_thermal_ops.enter, enter),
        .leave=SS_STACK_BIND(a733_thermal_ops.leave, leave),
        .retain=SS_STACK_BIND(a733_thermal_ops.retain, retain),
        .read=SS_STACK_BIND(a733_thermal_ops.read, read_register),
        .write=SS_STACK_BIND(a733_thermal_ops.write, write_register),
    };
    return a733_thermal_init(&thermal.driver,&thermal.config,&ops,&thermal,&providers.shared.clocks,&thermal.token);
}
int os_thermal_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
/* The ring's rows: the most that one reply page of the report operation carries. Operation 7 is read in pages whose
 * length is the request's 16-bit count, and the OS's reply page is sized for the whole report (os_host_memory,
 * os_thermal_report_capacity), so the largest report a host reads in one page is 65535 bytes: 1168 rows, 146 s at the
 * table's 125 ms period. */
#define OS_THERMAL_ROWS ((UINT16_MAX-sizeof(struct os_thermal_report))/sizeof(struct os_thermal_reading))
/* os_large_prepare allocates the reading table before the scheduler starts; the application's tasks read it
 * (ss_activity_end reads the window's first row). */
int os_thermal_memory(void)
{
    if(readings.rows)return 1;
    readings.rows=os_owner_memory(OS_THERMAL_ROWS*sizeof(*readings.rows),0,OS_MEMORY_CACHED);
    if(!readings.rows)return 0;
    readings.capacity=(unsigned)OS_THERMAL_ROWS;
    return 1;
}
int os_thermal_start(void)
{
    SS_STACK_TARGET(os_quiesce.step, thermal_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_cpu_quiesce_register()||!os_quiesce_register(&thermal_quiesce))return 0;
    /* An image without an application has not taken the table yet. */
    if(!os_thermal_memory()||!construct())return 0;
    /* The clock tree as the boot left it, for the CPU clock owner and the record applications read. */
    if(!os_cpu_admit())return 0;
    thermal.handle=os_guarded_task_create(os_thermal_task,"os-thermal",2048,NULL,4,&thermal.task);
    return thermal.handle!=NULL;
}
TaskHandle_t os_thermal_task_handle(void){return thermal.handle;}
