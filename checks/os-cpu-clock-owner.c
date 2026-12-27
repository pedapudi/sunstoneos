/* Actual OS owner ordering; driver/device completion is modeled. The real
 * speed-bin tables select the requests below. */
#include <string.h>
#define a733_cpu_clock_init model_init
#define a733_cpu_clock_inspect model_inspect
#define a733_cpu_clock_burst model_burst
#define a733_cpu_clock_request model_request
#define a733_cpu_clock_close model_close
#define a733_cpu_clock_report(read,cookie,out) model_report(read,cookie,out) /* function-like: the struct tag keeps its name */
#define os_quiesce_requested model_quiesce_requested
#include "../apps/os/cpu.c"
#undef a733_cpu_clock_init
#undef a733_cpu_clock_inspect
#undef a733_cpu_clock_burst
#undef a733_cpu_clock_request
#undef a733_cpu_clock_close
#undef a733_cpu_clock_report
#undef os_quiesce_requested
struct board_application board;
struct board_provider providers;
static uint32_t fail_site,fail_value;static unsigned fail_notes;
void board_fail_note(uint32_t site,uint32_t value,const void *caller){(void)caller;fail_site=site;fail_value=value;++fail_notes;}
static struct a733_thermal_policy thermal_policy;
static uint64_t time_us=100;
static unsigned inspections,requests,domains[3],targets[3],pending,selected,returning,settles,settled[2],lowered;
static enum a733_cpu_clock_status pending_status=A733_CPU_CLOCK_COMPLETE;
volatile unsigned os_check_result;
static void check(int ok,unsigned code)
{if(!ok){os_check_result=code;__asm__ volatile("brk #0");for(;;){}}}
#ifdef SUNSTONE_SYSINFO
static uint64_t observed_hz[A733_CPU_DOMAINS];
void os_obs_clock(unsigned domain,uint64_t hz,unsigned source)
{
    check(domain<A733_CPU_DOMAINS&&source==3,40);
    observed_hz[domain]=hz;
}
#endif
/* The real performance service runs in checks/perf-os-model.c. Its two
 * terminal outcomes differ in whether the CPU driver can continue. */
static unsigned perf_steps,perf_busy;
int os_perf_busy(void){check(owner.perf!=0,93);return (int)perf_busy;}
#define PERF_WORD (UINT32_C(0x80000000)|UINT32_C(0x2a)<<4)
int os_perf_step(struct a733_cpu_clock *c,const struct a733_thermal_policy *p,int burst)
{
    (void)c;(void)p;(void)burst;check(owner.perf!=0,90);
    if(++perf_steps==1)return 0;
    return selected==11 ? OS_PERF_ACCEL_FAULT : OS_PERF_CLOCK_FAULT;
}
uint32_t os_perf_fault_word(int burst){check(owner.perf!=0,92);return PERF_WORD|(uint32_t)(burst&7);}
/* Modes 4-6 request the return after the inspections, mode 7 before the first step, and the clock owner's quiesce class
 * with it. */
int os_stop_requested(void){return (int)returning;}
int model_quiesce_requested(const struct os_quiesce *q){return returning&&q==&clock_quiesce;}
/* CPU-B at boot0's 1014 MHz through its PLL (source 3), the other domains at their boot points. Bin 2 has bin 4's top
 * points and no performance modes; mode 3 is bin 4, which has them; mode 1 is a fuse code with no bin column. */
int model_report(int (*read)(void *,uintptr_t,uint32_t *),void *cookie,struct a733_cpu_clock_report *r)
{
    (void)read;(void)cookie;
    *r=(struct a733_cpu_clock_report){.dcxo_hz=26000000,.sid_word=0x200,.bin=2,.binned=1};
    if(selected==3||selected==11){r->sid_word=0x400;r->bin=4;}
    if(selected==1){r->sid_word=0x1100;r->bin=0;r->binned=0;}
    static const uint32_t boot[3]={494,1014,494};
    for(unsigned i=0;i<3;++i)r->domain[i]=(struct a733_cpu_clock_domain){.source=3,.hz=boot[i]*UINT64_C(1000000),.decoded=1};
    return 1;
}
/* The readiness publication wakes the application's main task once (apps/os/cpu.c publish_ready). */
static unsigned ready_wakes;
void os_application_wake_main(void){++ready_wakes;}
int a733_counter_clock_now(void *v,uint64_t *out){(void)v;*out=++time_us;return 1;}
int model_init(struct a733_cpu_clock *c,const struct a733_cpu_clock_config *config,
    const struct a733_cpu_clock_ops *ops,void *cookie,struct a733_clock_leases *clocks,
    struct a733_rail_leases *rails,struct a733_pmic *pmic,const struct a733_thermal_policy *policy)
{
    (void)ops;(void)cookie;(void)clocks;(void)rails;(void)pmic;(void)policy;
    c->config=*config;c->report=report;
    c->applied_mhz[0]=494;c->applied_mhz[1]=1014;return 1;
}
/* The supervision window of the PMIC owner as the image sets it (apps/os/image-tables.c). */
const struct os_task_row os_task_rows[OS_TASKS]={[BOARD_SERVICE_PMIC]={"board-pmic",1000000}};
static uint64_t inspect_end;
enum a733_cpu_clock_status model_inspect(struct a733_cpu_clock *c,enum a733_cpu_domain d,uint64_t end)
{(void)c;check(end>time_us&&d==inspections++,2);inspect_end=end;pending=1;return A733_CPU_CLOCK_PENDING;}
enum a733_cpu_clock_status model_burst(struct a733_cpu_clock *c,uint64_t budget)
{
    check(budget==200,3);
    /* The PMIC answers the first inspection late (mode 8) or never (mode 9); the driver expires it at its deadline. */
    if(pending&&(selected==8||selected==9)&&inspections==1){
        time_us+=selected==8?900000:1000;
        if(time_us>=inspect_end){pending=0;return A733_CPU_CLOCK_EXPIRED;}
        if(selected==9)return A733_CPU_CLOCK_PENDING;
    }
    if(pending){pending=0;return pending_status;}
    if(!c->closing&&thermal_policy.cooling==A733_THERMAL_COOL_STEP&&c->applied_mhz[A733_CPU_BIG]>1404){
        c->applied_mhz[A733_CPU_BIG]=1404;return A733_CPU_CLOCK_COMPLETE;
    }
    return A733_CPU_CLOCK_READY;
}
enum a733_cpu_clock_status model_request(struct a733_cpu_clock *c,enum a733_cpu_domain d,uint32_t target,uint64_t end)
{
    check(inspections==2&&requests<3&&end>time_us&&!os_cpu_clock_ready(),4);
    domains[requests]=d;targets[requests++]=target;
    if(selected==2&&requests==1)return A733_CPU_CLOCK_RETAINED;
    c->applied_mhz[d]=target;
    pending=1;return A733_CPU_CLOCK_PENDING;
}
/* The close (checks/cpu-clock-model.c has the driver's): one step per call while the driver is idle, a raised CPU-B
 * lowered to 1014 MHz first, then each rail that is not at 800 mV (or was never read) settled to it, then READY. Mode 5's
 * first settle expires instead. */
enum a733_cpu_clock_status model_close(struct a733_cpu_clock *c,uint64_t end)
{
    check((returning||selected==10)&&c->closing&&!pending&&end>time_us,30);
    if(c->applied_mhz[A733_CPU_BIG]>A733_CPU_CLOCK_THROTTLE_MHZ){
        c->settling=0;c->cluster=A733_CPU_BIG;c->applied_mhz[A733_CPU_BIG]=A733_CPU_CLOCK_THROTTLE_MHZ;++lowered;
        pending=1;return A733_CPU_CLOCK_PENDING;
    }
    for(unsigned d=0;d<2;++d)if(c->rail_uv[d]!=800000){
        check(settles<2,98);
        c->settling=1;c->cluster=d;settled[settles++]=d;
        if(selected==5)pending_status=A733_CPU_CLOCK_EXPIRED;else c->rail_uv[d]=800000;
        pending=1;return A733_CPU_CLOCK_PENDING;
    }
    return A733_CPU_CLOCK_READY;
}
void os_cpu_owner_check(unsigned mode)
{
    selected=mode;
    check(os_cpu_admit(),39);
    thermal_policy.initialized=1;atomic_init(&thermal_policy.published_seen,0);
    if(mode==7){
        /* A stop before the first step: START initializes the driver, inspects nothing and goes straight to the close, which
         * settles both rails (never read) and records them. */
        returning=1;
        check(os_cpu_clock_step(&thermal_policy)==1&&!inspections&&owner.driver.closing&&settles==1,23);
        check(os_cpu_clock_step(&thermal_policy)==1&&settles==2,24);
        check(os_cpu_clock_step(&thermal_policy)==1&&os_cpu_return_clock_done()&&!os_cpu_clock_busy(),25);
        check(os_cpu_return_rail_uv[0]==800000&&os_cpu_return_rail_uv[1]==800000&&!requests&&!fail_notes,26);
        check(os_cpu_clock_ready()&&ready_wakes==1,27);
        goto done;
    }
    check(os_cpu_clock_step(&thermal_policy)==1,5);
    if(mode==9){
        /* A PMIC owner that never answers is recorded, at the end of the window in which the supervisor expects it. */
        const uint64_t begin=time_us;unsigned steps=0;
        while(os_cpu_clock_step(&thermal_policy)==1)check(++steps<2000,50);
        check(fail_notes==1&&fail_value==A733_CPU_CLOCK_EXPIRED&&inspections==1&&!requests,51);
        check(time_us-begin>=999000&&time_us-begin<=1001000,52);
        check(os_cpu_clock_ready()&&ready_wakes==1&&!os_cpu_clock_busy(),54);
        check(os_cpu_clock_step(&thermal_policy)==-1&&ready_wakes==1&&inspections==1&&fail_notes==1,55);
        goto done;
    }
    check(os_cpu_clock_step(&thermal_policy)==1,6);
    check(os_cpu_clock_step(&thermal_policy)==1&&inspections==2&&!requests,7);
    if(mode==1){check(os_cpu_clock_ready(),8);goto done;}
    if(mode==8)check(!fail_notes,53); /* A late answer within the window is no fault: both inspections completed. */
    if(mode==10){
        /* The thermal service faults with CPU-B at 2002 MHz and no stop: nothing can lower the clocks for heat any more, so
         * they return to the boot points at once. A later stop finds that done. */
        owner.driver.rail_uv[0]=800000;owner.driver.rail_uv[1]=1050000;owner.driver.applied_mhz[A733_CPU_BIG]=2002;
        atomic_store_explicit(&providers.shared.clocks.no_temperature,1,memory_order_release);
        for(unsigned steps=0;os_cpu_clock_busy();)check(os_cpu_clock_step(&thermal_policy)==1&&++steps<8,60);
        check(lowered==1&&settles==1&&settled[0]==A733_CPU_BIG&&!requests&&!fail_notes,61);
        check(owner.driver.applied_mhz[A733_CPU_BIG]==A733_CPU_CLOCK_THROTTLE_MHZ&&owner.driver.rail_uv[1]==800000,62);
        returning=1;check(clock_quiesce_step(&clock_quiesce)==OS_QUIESCE_DONE,63);
        goto done;
    }
    if(mode>=4&&mode<8){
        /* Entry 1796799500515299089-6fc4aca4 on 3-3: both raises expired after their voltage writes, so the return found
         * CPU-L at 494 MHz with DCDC5 at 1000 mV and CPU-B at 1014 MHz with DCDC3 at 1050 mV, and no clock changed. Mode
         * 6 also has CPU-B raised to 2002 MHz, which the return lowers first. */
        owner.driver.rail_uv[0]=1000000;owner.driver.rail_uv[1]=1050000;
        if(mode==6)owner.driver.applied_mhz[A733_CPU_BIG]=2002;
        const unsigned before=owner.count;
        returning=1;
        check(os_cpu_clock_busy(),94);
        if(mode==6)check(os_cpu_clock_step(&thermal_policy)==1&&owner.driver.closing&&lowered==1&&!settles,31);
        check(os_cpu_clock_step(&thermal_policy)==1&&settles==1&&settled[0]==A733_CPU_LITTLE,32);
        if(mode==5){
            /* Every step of the close must complete: an expired settle may have left its rail anywhere between the two
             * voltages, so the close fails, and the stop with it, rather than return with an unknown rail. */
            check(os_cpu_clock_step(&thermal_policy)==-1&&settles==1&&fail_notes==1&&!os_cpu_return_clock_done(),33);
            check(fail_value==A733_CPU_CLOCK_EXPIRED&&!os_cpu_clock_busy(),38);
            goto done;
        }
        check(os_cpu_clock_step(&thermal_policy)==1&&settles==2&&settled[1]==A733_CPU_BIG,34);
        check(os_cpu_clock_step(&thermal_policy)==1&&os_cpu_return_clock_done()&&!fail_notes,35);
        check(os_cpu_return_rail_uv[0]==800000&&os_cpu_return_rail_uv[1]==800000,36);
        /* Only the CPU-B lowering is a change; the settles change no clock. No request is made while closing. Once
         * done, the owner is idle, so the thermal task stops its 1 ms retry. */
        check(owner.count==before+(mode==6)&&!requests&&!os_cpu_clock_busy(),37);
        check(os_cpu_clock_step(&thermal_policy)==1&&settles==2&&!fail_notes,39);
        goto done;
    }
    if(mode==3||mode==11){
        check(os_cpu_clock_step(&thermal_policy)==1&&perf_steps==1&&!requests,20);
        perf_busy=1;check(os_cpu_clock_busy(),95);
        perf_busy=0;check(!os_cpu_clock_busy(),96);
        if(mode==11){
            /* A failed accelerator read after CPU-B rose closes the command
             * slot. The next hot sample must still reach the CPU driver. */
            owner.driver.applied_mhz[A733_CPU_BIG]=2002;owner.driver.rail_uv[A733_CPU_BIG]=1050000;
            check(os_cpu_clock_step(&thermal_policy)==1&&fail_notes==1&&os_cpu_clock_ready(),70);
            perf_busy=1;check(!os_cpu_clock_busy()&&ready_wakes==1,71);
            thermal_policy.cooling=A733_THERMAL_COOL_STEP;
            check(os_cpu_clock_step(&thermal_policy)==1&&owner.count==1&&owner.driver.applied_mhz[A733_CPU_BIG]==1404,72);
            returning=1;
            for(unsigned n=0;os_cpu_clock_busy();)check(++n<8&&os_cpu_clock_step(&thermal_policy)==1,73);
            check(clock_quiesce_step(&clock_quiesce)==OS_QUIESCE_DONE&&lowered==1&&settles==2,74);
            check(perf_steps==2&&ready_wakes==1&&fail_notes==1&&!requests,75);
            goto done;
        }
        check(os_cpu_clock_step(&thermal_policy)==-1&&perf_steps==2&&fail_notes==1,21);
        check(fail_value==(PERF_WORD|A733_CPU_CLOCK_READY)&&(fail_site>>24&3u)==FOLLOW,22);
        /* The owner steps no more: the thermal task need not retry, and a later stop is not kept waiting for a close. */
        perf_busy=1;check(!os_cpu_clock_busy(),98);
        check(os_quiesce_result(&clock_quiesce)==OS_QUIESCE_PENDING&&clock_quiesce_step(&clock_quiesce)==OS_QUIESCE_FAULT,99);
        goto done;
    }
    check(!os_cpu_clock_ready(),9);
    atomic_store_explicit(&thermal_policy.published_seen,1,memory_order_release);
    if(mode==2){check(os_cpu_clock_step(&thermal_policy)==-1&&os_cpu_clock_ready()&&ready_wakes==1&&requests==1,10);goto done;}
    check(os_cpu_clock_step(&thermal_policy)==1&&requests==1,11);
    check(os_cpu_clock_step(&thermal_policy)==1&&requests==1&&!os_cpu_clock_ready(),12);
    atomic_store_explicit(&thermal_policy.published_seen,9,memory_order_release);
    check(os_cpu_clock_step(&thermal_policy)==1&&requests==2,13);
    check(os_cpu_clock_step(&thermal_policy)==1&&requests==3&&!os_cpu_clock_ready()&&!ready_wakes,14);
    check(os_cpu_clock_step(&thermal_policy)==1&&os_cpu_clock_ready()&&ready_wakes==1,15);
    check(domains[0]==A733_CPU_BIG&&domains[1]==A733_CPU_LITTLE&&domains[2]==A733_CPU_DSU,16);
    check(targets[0]==2002&&targets[1]==1794&&targets[2]==1274,17);
    check(owner.count==3,18);
#ifdef SUNSTONE_SYSINFO
    check(observed_hz[A733_CPU_LITTLE]==UINT64_C(1794000000)&&
          observed_hz[A733_CPU_BIG]==UINT64_C(2002000000)&&
          observed_hz[A733_CPU_DSU]==UINT64_C(1274000000),41);
#endif
    /* FOLLOW without performance modes: later steps follow the driver and never reach the performance service, so it
     * makes no readback snapshot. */
    for(unsigned i=0;i<8;++i)check(os_cpu_clock_step(&thermal_policy)==1&&requests==3&&!perf_steps&&!fail_notes,19);
    check(!os_cpu_clock_busy(),97);
done:
    os_check_result=1;__asm__ volatile("brk #0");for(;;){}
}
