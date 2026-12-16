/* The CPU clusters' clocks in the OS image (docs/designs/cpu-a76-dvfs.md). Before the scheduler, the thermal start
 * reads the clock configuration once for the record that applications read through ss_clock_info().
 *
 * The thermal task owns the CPU clock driver. It inspects both clusters read-only, then raises each cluster to the top
 * operating point of the chip's speed bin (the vendor table's highest row with a voltage in the bin's column,
 * a733_cpu_clock_top) and the DSU to the vendor dsufreq point for those rates, and afterwards lets the driver follow the
 * thermal level. In a bin that has performance modes (drivers/power/a733_perf_mode.c) the performance service makes the
 * raise as its boot switch to the high mode and then serves mode changes (apps/os/perf.c). At a stop it closes the
 * driver (a733_cpu_clock_close): every domain to its boot point and each rail to 800 mV. A chip whose fuse code has no
 * column in the vendor tables keeps every clock and voltage as the boot left them: there is no voltage to pair with a
 * rate. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_crumb.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "board.h"
#include "application.h"
#include "a733_cpu_clock.h"
#include "a733_mmio.h"
#include "perf.h"
#include "a733_perf_mode.h"
#include "FreeRTOS.h"
#include <stdatomic.h>
#include <stdio.h>
static struct a733_cpu_clock_report report;
/* Applied CPU-L and CPU-B points in MHz and their voltages in mV, 11 bits
 * each, then a 20-bit count of completed transitions. One store-release by
 * the owner and one load-acquire by a reader; aligned 64-bit accesses are
 * single-copy atomic on AArch64. A zero voltage was not read. */
static _Atomic uint64_t record;
/* Written by the owner before the record's store-release and read after its
 * load-acquire; relaxed atomics because a later publication may race a read. */
static _Atomic uint32_t pattern_bits;  /* Pattern or LFM enables seen: bit 0 CPU-L, bit 1 CPU-B. */
static _Atomic uint32_t dsu_mhz;
static _Atomic uint64_t parked_max_us; /* Longest park of any transition, microseconds. */
static uint64_t pack(const uint32_t mhz[2],const uint32_t mv[2],uint32_t count)
{
    return (uint64_t)(mhz[0]&0x7ff)|(uint64_t)(mhz[1]&0x7ff)<<11|(uint64_t)(mv[0]&0x7ff)<<22|
        (uint64_t)(mv[1]&0x7ff)<<33|(uint64_t)(count&0xfffff)<<44;
}
/* Device-nGnRnE reads of the words that a733_cpu_clock_address allows; the
 * thermal start has checked their mappings. */
static int read_word(void *cookie,uintptr_t a,uint32_t *v)
{
    (void)cookie;
    if(!a733_cpu_clock_address(a,0))return 0;
    *v=a733_mmio_read32(a);return 1;
}
static uint32_t mhz(enum a733_cpu_domain d)
{return report.domain[d].decoded?(uint32_t)(report.domain[d].hz/1000000u):0;}
static atomic_uint boot_point;
/* 1 once os_cpu_admit has read the clock tree; EL0-safe. */
int os_cpu_boot_point_ok(void){return (int)atomic_load_explicit(&boot_point,memory_order_acquire);}
/* The clock tree as the boot left it, read once before the scheduler. It refuses only a failed register read. The
 * rates it finds are a starting point, not a requirement: the driver's own sequence takes a cluster from any decodable
 * source to a table point (it parks the mux on the oscillator, programs and relocks the PLL, and checks the rail
 * against the point's voltage under its leases), and it leaves a cluster it cannot decode unchanged and reports it. */
int os_cpu_admit(void)
{
    if(!a733_cpu_clock_report(SS_STACK_BIND(a733_cpu_clock_report.read, read_word),NULL,&report))return 0;
    const uint32_t points[2]={mhz(A733_CPU_LITTLE),mhz(A733_CPU_BIG)},mv[2]={0,0};
    atomic_store_explicit(&dsu_mhz,mhz(A733_CPU_DSU),memory_order_relaxed);
    atomic_store_explicit(&record,pack(points,mv,0),memory_order_release);
    atomic_store_explicit(&boot_point,1,memory_order_release);
    return 1;
}
/* The top operating points of this chip's speed bin, both zero when the bin has no column in the vendor tables. */
static void bin_tops(uint32_t top[2])
{
    top[0]=top[1]=0;
    if(!report.binned)return;
    const uint32_t little=a733_cpu_clock_top(A733_CPU_LITTLE,report.bin),big=a733_cpu_clock_top(A733_CPU_BIG,report.bin);
    if(little&&big){top[0]=little;top[1]=big;}
}
/* 1 when the clusters' clocks are this owner's to change: the chip's bin names its operating points. */
static int clocks_owned(void){uint32_t top[2];bin_tops(top);return top[0]!=0;}
/* The performance service runs in a bin that has performance modes; its boot switch is the raise to the top points. */
int os_cpu_perf_modes(void){return clocks_owned()&&a733_perf_entry(report.sid_word)!=NULL;}
/* EL0-safe; the recognizer task. */
int os_cpu_clock_line(char *line,size_t bytes)
{
    uint64_t w=atomic_load_explicit(&record,memory_order_acquire);
    int n=snprintf(line,bytes,"CLOCK cpu_l_mhz=%u cpu_b_mhz=%u cpu_l_mv=%u cpu_b_mv=%u transitions=%u "
        "dsu_mhz=%u sid=%08x bin=%u core=%u pattern=%u parked_max_us=%llu\n",(unsigned)(w&0x7ff),
        (unsigned)(w>>11&0x7ff),(unsigned)(w>>22&0x7ff),(unsigned)(w>>33&0x7ff),(unsigned)(w>>44&0xfffff),
        (unsigned)atomic_load_explicit(&dsu_mhz,memory_order_relaxed),(unsigned)report.sid_word,report.binned?report.bin:99u,
        (unsigned)portGET_CORE_ID(),(unsigned)atomic_load_explicit(&pattern_bits,memory_order_relaxed),
        (unsigned long long)atomic_load_explicit(&parked_max_us,memory_order_relaxed));
    return n>0&&(size_t)n<bytes?n:0;
}
/* Each pass runs one driver burst: further polls while a cluster is parked,
 * up to 200 us, as the USB0 service loop bounds its passes. */
#define BURST_US 200u
/* Request deadline: the driver's 90 ms before the PLL, two PMIC requests
 * and the ramp. */
#define REQUEST_US 120000u
/* An inspection changes nothing, so a late one is only late; its deadline exists to report a PMIC owner that runs but never
 * answers. That is the window in which the supervisor expects the owner to report: within it a slow owner is healthy, and
 * past it a silent one has already stopped the OS. An expiry ends the owner's clock changes until a restart (refused). */
#define INSPECT_US (os_task_rows[BOARD_SERVICE_PMIC].window_us)
static struct {
    struct a733_cpu_clock driver;
    unsigned phase,cluster,count,perf;
    atomic_uint ready;
} owner;
enum { START, INSPECT, REQUEST, FOLLOW };
/* A step of a733_cpu_clock_close is in flight; close_steps counts those started. */
static unsigned close_started,close_steps;
static unsigned return_clock_last;
static enum os_quiesce_result clock_quiesce_step(struct os_quiesce *q)
{
    if(os_cpu_return_clock_done())return OS_QUIESCE_DONE;
    /* After a fault the owner steps the clocks no more (os_cpu_clock_step), so no close will come. */
    return os_quiesce_recorded(q)?OS_QUIESCE_FAULT:os_quiesce_result(q);
}
/* A device owner with no service of its own: a CPU clock fault leaves the CPU clocks at their last setting, is recorded,
 * and the OS runs on (apps/os/quiesce.h). */
static struct os_quiesce clock_quiesce={.owner=OS_QUIESCE_CPU_CLOCK,
    .order=OS_QUIESCE_CLOCK,.step=clock_quiesce_step,.device=OS_QUIESCE_DEVICE_ONLY};
int os_cpu_quiesce_register(void)
{
    SS_STACK_TARGET(os_quiesce.step, clock_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    return os_quiesce_register(&clock_quiesce);
}
/* Emit once per change of return step, owner phase or driver state. The
 * thermal owner is the sole writer; repeated pending polls add no marker. */
static void return_clock_progress(unsigned step)
{
    unsigned value=step<<12|(owner.phase&3u)<<10|(owner.cluster&3u)<<8|
        (owner.driver.state&255u);
    if(value!=return_clock_last){
        sunstone_crumb(SUNSTONE_CRUMB_CLOCK_RETURN,value);
        return_clock_last=value;
    }
}
static atomic_uint return_done;
/* DCDC5, DCDC3: last confirmed PMIC readbacks at clock close; 0 is unread.
 * Captured after normal ROM return, before restoring image RAM. */
uint32_t os_cpu_return_rail_uv[2];
int os_cpu_return_clock_done(void){return atomic_load_explicit(&return_done,memory_order_acquire);}
/* Capture before retention changes shared-manager fault flags. ESR aux:
 * state[3:0], domain[5:4], origin[7:6], phase[9:8], cursor[11:10],
 * prior stored result (c->result)[14:12]. FAR: provider status[7:0]
 * (0xff local check), target MHz[18:8], flags[31:19]; see NORMAL-RETURN.md. */
void a733_cpu_clock_retained_note(const struct a733_cpu_clock *c,
    unsigned line,const void *here,uint32_t status)
{
    if(c!=&owner.driver)return;
    uint32_t aux=(c->state&15u)|(c->cluster&3u)<<4|(c->thermal&3u)<<6|
        (owner.phase&3u)<<8|(owner.cluster&3u)<<10|(c->result&7u)<<12;
    unsigned authority=a733_power_authority_load(&providers.shared.rails.authority);
    uint32_t value=(status&0xffu)|(c->target_mhz&0x7ffu)<<8|
        (uint32_t)!!c->inspect_only<<19|(uint32_t)!!os_stop_requested()<<20|
        (uint32_t)!providers.shared.counter.initialized<<21|
        (uint32_t)!!atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)<<22|
        (uint32_t)!!(authority&A733_POWER_LEDGER_FAULT)<<23|
        (uint32_t)!!(authority&A733_POWER_PROVIDER_FAULT)<<24|
        (uint32_t)!!c->clock.id<<25|(uint32_t)!!c->rail.id<<26|(uint32_t)!!c->request.id<<27|
        (uint32_t)(c->last_now>=c->deadline)<<28|(uint32_t)(c->last_now>=c->timer)<<29|
        (uint32_t)!!a733_cpu_clock_parked(c)<<30|(uint32_t)!!c->critical<<31;
    os_quiesce_record(&clock_quiesce,c->fault_order,SUNSTONE_CRUMB_FAIL_CPU_RETAINED<<12|(line&0xfffu)|aux<<16,value,here);
}
void a733_cpu_clock_pll_mismatch_note(const struct a733_cpu_clock *c,
    unsigned line,const void *here,uint32_t pll)
{
    if(c!=&owner.driver)return;
    uint32_t aux=(c->n&255u)|(c->cluster&3u)<<8|(c->state&15u)<<10|
        (uint32_t)!!os_stop_requested()<<14;
    os_quiesce_record(&clock_quiesce,c->fault_order,SUNSTONE_CRUMB_FAIL_CPU_PLL<<12|(line&0xfffu)|aux<<16,pll,here);
}
static int clock_now(void *v,uint64_t *out)
{return v==&owner&&a733_counter_clock_now(&providers.shared.counter,out);}
static int clock_read(void *v,uintptr_t a,uint32_t *out){return v==&owner&&read_word(NULL,a,out);}
/* Writes complete before the driver measures peripheral settling intervals
 * (section 1.2 of docs/performance-architecture.md). */
static int clock_write(void *v,uintptr_t a,uint32_t value)
{
    if(v!=&owner||!a733_cpu_clock_write_allowed(a,value))return 0;
    a733_mmio_write32(a,value);
    a733_mmio_dsb_sy();
    return 1;
}
static const struct a733_cpu_clock_ops clock_ops={clock_now,clock_read,clock_write};
#ifdef SUNSTONE_SYSINFO
void os_cpu_obs_publish(void)
{
    if (!os_cpu_boot_point_ok()) return;
    for (unsigned d=0; d<A733_CPU_DOMAINS; ++d) {
        const struct a733_cpu_clock_domain *boot=&report.domain[d];
        uint64_t applied=owner.driver.applied_mhz[d];
        /* The transition driver accepts an applied point only on the domain PLL. */
        os_obs_clock(d,applied ? applied*1000000 : boot->hz,applied ? 3 : boot->source);
    }
}
#endif
static void publish(void)
{
    const struct a733_cpu_clock *c=&owner.driver;
    uint32_t points[2],mv[2],pattern=0;
    for(unsigned i=0;i<2;++i){
        points[i]=c->applied_mhz[i]?c->applied_mhz[i]:mhz(i);
        mv[i]=c->rail_uv[i]/1000u;
        if((c->words[i][0]&(UINT32_C(3)<<29))||(c->words[i][1]>>31)||(c->words[i][2]>>31))pattern|=1u<<i;
    }
    atomic_store_explicit(&pattern_bits,pattern,memory_order_relaxed);
    atomic_store_explicit(&dsu_mhz,c->applied_mhz[A733_CPU_DSU]?c->applied_mhz[A733_CPU_DSU]:mhz(A733_CPU_DSU),memory_order_relaxed);
    atomic_store_explicit(&parked_max_us,c->parked_max_us,memory_order_relaxed);
    atomic_store_explicit(&record,pack(points,mv,owner.count),memory_order_release);
#ifdef SUNSTONE_SYSINFO
    os_cpu_obs_publish();
#endif
}
/* The clocks return to their boot points at a stop, and when the thermal service has faulted: without a temperature
 * reading nothing could lower them when the die gets hot (the other half of a733_clock_rise's rule). */
static int returning_to_boot(void)
{
    return os_stop_requested()||atomic_load_explicit(&providers.shared.clocks.no_temperature,memory_order_acquire);
}
/* The thermal task retries clock and performance-mode work in one millisecond. Once both
 * owners are idle it sleeps until a notification or its next sensor reading. A return to the boot points keeps
 * the retry until the close is done; after that, or after a fault, nothing is left to retry. */
int os_cpu_clock_busy(void)
{
    if(os_quiesce_recorded(&clock_quiesce))return 0;
    if(returning_to_boot())return !os_cpu_return_clock_done();
    return (owner.phase!=FOLLOW||owner.driver.state!=0||owner.driver.cooling_work||(owner.perf&&os_perf_busy()));
}
/* EL0-safe: the recognizer waits for this before each timed run. */
int os_cpu_clock_ready(void){return (int)atomic_load_explicit(&owner.ready,memory_order_acquire);}
static void publish_ready(void)
{
    if(!atomic_exchange_explicit(&owner.ready,1,memory_order_release))os_application_wake_main();
}
static uint64_t later(uint64_t us)
{uint64_t now;return a733_counter_clock_now(&providers.shared.counter,&now)?now+us:0;}
/* Each refusal records its line, phase, cluster and full status word (include/sunstone_crumb.h); from then on the owner
 * changes no clock (os_cpu_clock_step). */
static int refused(uint32_t site,const void *here,uint32_t status)
{
    site|=SUNSTONE_CRUMB_CPU_AUX|((uint32_t)owner.phase<<8|(owner.cluster&0xffu))<<16;
    if(!os_quiesce_fault_at(&clock_quiesce,owner.driver.fault_order,site,status,here))board_fail_note(site,status,here);
    return -1;
}
#define REFUSED(status) refused(SUNSTONE_CRUMB_FAIL_SITE(CPU_CLOCK),SUNSTONE_CRUMB_HERE(),(uint32_t)(status))
/* The close, after each driver burst that is not PENDING. A transition in flight when it was asked for ends as it
 * ends (closing lets it lower but not raise); each step of the close must complete. In a stop the steps start once the
 * supervisor requests this owner's quiesce class, after the device owners; after a thermal fault they start at once. */
static int close_clocks(struct a733_cpu_clock *c,enum a733_cpu_clock_status r)
{
    if(close_started&&r!=A733_CPU_CLOCK_COMPLETE)return REFUSED(r);
    if(r==A733_CPU_CLOCK_COMPLETE&&!c->inspect_only&&!c->settling)++owner.count;
    close_started=0;
    if(!os_quiesce_requested(&clock_quiesce)&&os_stop_requested())return 1;
    enum a733_cpu_clock_status s=a733_cpu_clock_close(c,later(REQUEST_US));
    if(s==A733_CPU_CLOCK_PENDING){
        close_started=1;++close_steps;return_clock_progress(c->settling?6u:2u);return 1;
    }
    if(s!=A733_CPU_CLOCK_READY)return REFUSED(s);
    return_clock_progress(4);
    /* The close has released every lease. The rates it leaves are not checked against a fixed point: the stop ends in a
     * system reset, after which boot0 programs the clusters again. */
    if(c->clock.id||c->rail.id||c->request.id)return REFUSED(0);
    os_cpu_return_rail_uv[0]=c->rail_uv[0];os_cpu_return_rail_uv[1]=c->rail_uv[1];
    publish();
    atomic_store_explicit(&return_done,1,memory_order_release);
    return_clock_progress(5);return 1;
}
int os_cpu_clock_step(const struct a733_thermal_policy *policy)
{
    struct a733_cpu_clock *c=&owner.driver;
    if(atomic_load_explicit(&return_done,memory_order_acquire))return 1;
    if(os_quiesce_result(&clock_quiesce)==OS_QUIESCE_FAULT||os_quiesce_recorded(&clock_quiesce))return -1;
    /* A stop or a thermal fault may come in any phase, including before the raises finish: an application need not wait for
     * ss_clock_ready(). From then on the driver is closing, so the owner starts no inspection or request, the driver
     * no thermal transition, and a transition in flight finishes without raising. The close then lowers every
     * domain that is above its boot point and settles each rail to the voltage its cluster's rate needs
     * (a733_cpu_clock_close): both rails end at 800 mV, the CPU-B rate at boot0's 1014 MHz. */
    const int stopping=returning_to_boot();
    if(owner.phase==START){
        SS_STACK_TABLE(a733_cpu_clock_ops.now, clock_ops, now);
        SS_STACK_TABLE(a733_cpu_clock_ops.read, clock_ops, read);
        SS_STACK_TABLE(a733_cpu_clock_ops.write, clock_ops, write);
        SS_STACK_TABLE(a733_cpu_clock_report.read, clock_ops, read);
        /* The driver may set any point of the chip's speed bin, up to its top points; a chip without a bin column has
         * no points, and the driver inspects and reports and changes nothing. */
        const struct a733_cpu_clock_config config={.owner=A733_BOARD_CPU_OWNER};
        owner.perf=os_cpu_perf_modes();
        if(!a733_cpu_clock_init(c,&config,&clock_ops,&owner,&providers.shared.clocks,&providers.shared.rails,
               &providers.shared.pmic,policy))return REFUSED(0);
        owner.phase=INSPECT;owner.cluster=A733_CPU_LITTLE;
        /* A stop before the first pass inspects nothing: the close reads what it needs. */
        if(!stopping){
            if(a733_cpu_clock_inspect(c,A733_CPU_LITTLE,later(INSPECT_US))!=A733_CPU_CLOCK_PENDING)return REFUSED(0);
            return 1;
        }
    }
    if(stopping){c->closing=1;return_clock_progress(close_steps?3u:1u);}
    enum a733_cpu_clock_status r=a733_cpu_clock_burst(c,BURST_US);
    /* In a bin with performance modes the service replaces the one-request-per-cluster start: its boot switch moves the
     * CPU domains to the high mode, and it then serves USB0 operation 8 (apps/os/perf.c). It sees every burst result,
     * including a retained driver, before the boot ends. Its refusal records the service's state word
     * (os_perf_fault_word). In any other bin the requests below raise the clusters and nothing serves mode changes. */
    if(owner.phase==FOLLOW&&owner.perf) {
        /* During a stop too: a closing driver makes the service release its shared rail lease and refuse commands. */
        int ready=os_perf_step(c,policy,(int)r);
        if(ready<0)return REFUSED(os_perf_fault_word((int)r));
        if(ready&&!stopping)publish_ready();
    }
    if(r==A733_CPU_CLOCK_RETAINED||r==A733_CPU_CLOCK_INVALID)return REFUSED(r);
    if(r==A733_CPU_CLOCK_PENDING)return 1;
    if(stopping)return close_clocks(c,r);
    if(r==A733_CPU_CLOCK_COMPLETE&&owner.phase!=INSPECT)++owner.count;
    if(r!=A733_CPU_CLOCK_READY)publish();
    if(owner.phase==INSPECT){
        if(r!=A733_CPU_CLOCK_COMPLETE)return REFUSED(r);
        if(owner.cluster==A733_CPU_LITTLE){
            owner.cluster=A733_CPU_BIG;
            return a733_cpu_clock_inspect(c,A733_CPU_BIG,later(INSPECT_US))==A733_CPU_CLOCK_PENDING?1:REFUSED(0);
        }
        if(owner.perf){owner.phase=FOLLOW;return 1;}
        owner.phase=REQUEST;owner.cluster=0;
    }
    if(owner.phase==REQUEST){
        /* One request per domain once its sensor has a reading (CPUL is physical channel 3, CPUB channel 0), in the
         * default path's order (docs/designs/cpu-top-opp.md): CPU-B, CPU-L, then the DSU at the vendor dsufreq point
         * for the clusters' top points. A chip without a bin column has no points and gets no request. */
        static const unsigned order[3]={A733_CPU_BIG,A733_CPU_LITTLE,A733_CPU_DSU};
        static const unsigned sensor[3]={1u<<0,1u<<3,1u<<3};
        uint32_t top[2];bin_tops(top);
        for(;top[0]&&owner.cluster<3;++owner.cluster){
            const unsigned d=order[owner.cluster];
            if(!(a733_thermal_policy_seen(policy)&sensor[owner.cluster]))return 1;
            uint32_t target=d==A733_CPU_DSU ? 0 : top[d];
            if(d==A733_CPU_DSU){
                const uint32_t big=c->applied_mhz[A733_CPU_BIG] ? c->applied_mhz[A733_CPU_BIG] : mhz(A733_CPU_BIG);
                target=c->report.binned ? a733_cpu_clock_dsu_top(c->report.bin,c->applied_mhz[A733_CPU_LITTLE],big) : 0;
                if(!target)continue;
            }
            sunstone_crumb(SUNSTONE_CRUMB_CLOCK_CHANGE,d<<12|target);
            enum a733_cpu_clock_status q=a733_cpu_clock_request(c,(enum a733_cpu_domain)d,target,later(REQUEST_US));
            ++owner.cluster;
            if(q==A733_CPU_CLOCK_PENDING)return 1;
            if(q==A733_CPU_CLOCK_RETAINED||q==A733_CPU_CLOCK_INVALID)return REFUSED(q);
        }
        owner.phase=FOLLOW;publish_ready();
        sunstone_crumb(SUNSTONE_CRUMB_CLOCK_READY,0);
    }
    return 1;
}
