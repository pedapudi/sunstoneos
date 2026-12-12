#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
#include "a733_device_memory_layout.h"
#endif
#include "cached.h"
#include "a733_cached_memory.h"
#include "a733_memory_local.h"
#if defined(SUNSTONE_A733_FAULT_PAGE)
#include "a733_fault.h"
#endif
#include <stddef.h>
#include "FreeRTOS.h"
#include "a733_gic_priority.h"
#include "../../kernel/scheduler/bands.h"
#include "a733_rt_partition.h"
#ifdef SUNSTONE_LATENCY_CAUSE
#include "latency_cause.h"
#endif
#define MONITOR __attribute__((section(".bss.a733_smp_monitor"),aligned(128)))
#define BIT(n) (UINT64_C(1)<<(n))
volatile struct a733_cached_record a733_cached_records[8] MONITOR;
static struct a733_cpu_coherence coherence[8] MONITOR;
/* Explicit section placement is required for every mutable pre-cache object. */
static uint64_t boot_values[4] MONITOR;
/* Set to 1 before any EL3 write to CLUSTERTHREADSID_EL1 or CLUSTERPARTCR_EL1
 * so a733_cached_el3_fault (continue.S) and failed() clear the partition only
 * when this boot enabled one. Non-declared images keep both zero. */
volatile uint32_t a733_l3_partition_active MONITOR;
static volatile uint32_t a733_l3_partition_ready MONITOR;
struct a733_cached_runtime a733_cached_runtime[8] __attribute__((aligned(128)));
unsigned char a733_cpu_el1_stacks[8*A733_CONTINUE_STACK_BYTES]
#if defined(SUNSTONE_A733_OS)
    __attribute__((section(".bss.a733_os_el1_stacks"), aligned(4096)));
#else
    __attribute__((aligned(4096)));
#endif
_Static_assert(sizeof(struct a733_cached_record)==128,"assembly record layout");
_Static_assert(offsetof(struct a733_cached_record,esr)==40,"assembly fault layout");
extern volatile uint8_t ucPrimaryCoreInitDoneFlag,ucSecondaryCoresReadyFlags[];
extern unsigned char __bss_start[],__bss_end[];
#if defined(SUNSTONE_A733_OS)
/* The application image area (docs/designs/application-memory-layout.md); zero in an image without it. */
extern unsigned char __app_image_start[] __attribute__((weak)),__app_image_end[] __attribute__((weak));
#endif
extern unsigned char __monitor_bss_start[],__monitor_bss_end[];
static void sync_memory(void) {__asm__ volatile("dsb sy":::"memory");}
static unsigned native_core(void)
{
    uint64_t mpidr;unsigned c;
    __asm__ volatile("mrs %0,mpidr_el1":"=r"(mpidr));
    return a733_cpu_index(mpidr,&c)?c:8;
}
static _Noreturn void park(void) {for(;;)__asm__ volatile("wfe");}
static void failed(unsigned c,unsigned error)
{
    if(a733_l3_partition_active) {
        __asm__ volatile("msr S3_0_C15_C4_3,xzr\n msr S3_0_C15_C4_0,xzr\n isb":::"memory");
    }
    if(c<8) {a733_cached_records[c].error=error;sync_memory();a733_cached_records[c].state=6;sync_memory();}
    park();
}
static int time_now(void *unused,uint64_t *out)
{(void)unused;*out=a733_smp_counter()/24;return 1;}
static int read32(void *ctx,uintptr_t a,uint32_t *out)
{
    struct a733_cpu_continue *s=ctx;uintptr_t c=0x07050200+s->core*4,r=s->redistributor,g=r+0x10000;
    if(a!=0x03400000 && a!=c && a!=c+0x20 && (!r ||
       (a!=r && a!=r+0x14 && a!=r+0x24 && a!=g+0x300 && a!=g+0x80 && a!=g+0xd00 &&
        a!=g+0xc04 && a!=g+0x400 && a!=g+0x100)))return 0;
    sync_memory();*out=*(volatile uint32_t *)a;sync_memory();return 1;
}
static int read64(void *ctx,uintptr_t a,uint64_t *out)
{
    (void)ctx;if(a<0x03460008 || a>0x03540008 || ((a-0x03460008)&0x1ffff))return 0;
    sync_memory();*out=*(volatile uint64_t *)a;sync_memory();return 1;
}
static int write32(void *ctx,uintptr_t a,uint32_t value)
{
    struct a733_cpu_continue *s=ctx;uintptr_t c=0x07050200+s->core*4,r=s->redistributor,g=r+0x10000;
    if(a!=c && (!r || (a!=r+0x14 && a!=r+0x24 && a!=g+0x180 && a!=g+0x280 && a!=g+0x380 &&
       a!=g+0x80 && a!=g+0xd00 && a!=g+0xc04 && a!=g+0x400 && a!=g+0x100)))return 0;
    sync_memory();*(volatile uint32_t *)a=value;sync_memory();return 1;
}
static void prepare_core(unsigned core)
{
    struct a733_cpu_coherence *s=&coherence[core];
    if(a733_cpu_coherence_init(s,&a733_cpu_coherence_native_ops,NULL,core,boot_values[3],boot_values[1]/24)!=1)
        failed(core,1);
    int status;do {status=a733_cpu_coherence_poll(s);}while(!status);
    if(status!=1 || (core && (s->identity.clusteridr!=coherence[0].identity.clusteridr ||
        s->identity.clustercfr!=coherence[0].identity.clustercfr)))failed(core,2);
    a733_cached_records[core].epoch=boot_values[0];
    a733_cached_records[core].core=core;
    a733_cached_records[core].clusteridr=s->identity.clusteridr;
    a733_cached_records[core].startup_deadline=boot_values[1];
    a733_cached_records[core].diagnostic_deadline=boot_values[2];
    sync_memory();a733_cached_records[core].state=1;sync_memory();
    a733_cached_block_walks();
}
void a733_cached_prepare(uint64_t epoch,uint64_t startup,uint64_t diagnostic,uint64_t token)
{
    if(native_core()!=0 || !epoch || !token || a733_smp_counter()>=startup || startup>=diagnostic)
        a733_smp_stop(2,0x100);
#if defined(SUNSTONE_A733_FAULT_PAGE)
    /* Previous-boot records move to EL1 .bss before image RAM is published. */
    a733_fault_boot();
#endif
    boot_values[0]=epoch;boot_values[1]=startup;boot_values[2]=diagnostic;boot_values[3]=token;
    if(!a733_cached_memory_prepare())a733_smp_stop(2,0x101);
    /* The source image and initial RAM are immutable/idle under external cold-boot
     * ownership. Clean publication is not a substitute for that admission. */
    sync_memory();
    /* The table section needs no publication: a733_cached_memory_prepare() cleaned
     * and invalidated it and then wrote it with Device stores, which allocate no
     * line (docs/cpu-coherence.md). */
    if(a733_cpu_coherence_publish(0x41000000,0x200000,startup)!=1 ||
       a733_cpu_coherence_publish(0x41200000,(uintptr_t)__bss_end-0x41200000,startup)!=1)
        a733_smp_stop(2,0x102);
#if defined(SUNSTONE_A733_OS)
    const uintptr_t app_start=(uintptr_t)__app_image_start, app_end=(uintptr_t)__app_image_end;
    if(app_end!=app_start && a733_cpu_coherence_publish(app_start,app_end-app_start,startup)!=1)
        a733_smp_stop(2,0x102);
#endif
    prepare_core(0);
#if defined(SUNSTONE_SUPERVISED_NS_PUBLICATION)
    extern int a733_supervised_ns_publish(uint64_t deadline);
    if(a733_supervised_ns_publish(startup)!=1)a733_smp_stop(2,0x108);
#endif
    /* No subsequent CPU access to any table page, including reads. */
}
static void local_boot(unsigned c,uint64_t epoch)
{
    if(c>=8 || native_core()!=c || epoch!=boot_values[0] || !epoch)park();
    if(c)prepare_core(c);
    uint64_t mpidr;__asm__ volatile("mrs %0,mpidr_el1":"=r"(mpidr));
    struct a733_cpu_continue s={0};
    struct a733_cpu_continue_config config={.ops={read32,read64,write32,time_now},.context=&s,
        .epoch=epoch,.deadline_us=boot_values[1]/24,.mpidr=mpidr};
    if(!a733_cpu_continue_init(&s,&config))failed(c,3);
    while(a733_cpu_continue_poll(&s)==A733_CONTINUE_PENDING) {}
    if(s.state!=A733_CONTINUE_GIC_READY)failed(c,4);
#if configSS_BAND_SGIS
    {
        /* Reschedule SGIs (kernel/scheduler/bands.h), in the stored view: SGI 0 at the API level, SGIs 1-3 one level
         * each below it, band 3 nearest. The continuation wrote SGI 0 at the lowest level and enabled SGI 0 only;
         * this enables SGIs 1-3 as well. Group and modifier stay as the continuation verified them. */
        uintptr_t g=s.redistributor+0x10000;
        const uint32_t word=(uint32_t)A733_GIC_STORED_FROM_NS(SS_BAND_COMMAND_PRIORITY)|
            (uint32_t)A733_GIC_STORED_FROM_NS(SS_BAND_SGI_PRIORITY(1))<<8|
            (uint32_t)A733_GIC_STORED_FROM_NS(SS_BAND_SGI_PRIORITY(2))<<16|
            (uint32_t)A733_GIC_STORED_FROM_NS(SS_BAND_SGI_PRIORITY(3))<<24;
        /* Each priority survives the stored round trip, so Non-secure EL1 reads SGI 0 at 0xb0 and SGIs 1-3 at
         * 0xe0, 0xd0 and 0xc0, and the band masks hold exactly the lower bands. */
        _Static_assert(A733_GIC_NS_VIEW(A733_GIC_STORED_FROM_NS(SS_BAND_COMMAND_PRIORITY))==SS_BAND_COMMAND_PRIORITY &&
                       A733_GIC_NS_VIEW(A733_GIC_STORED_FROM_NS(SS_BAND_SGI_PRIORITY(1)))==SS_BAND_SGI_PRIORITY(1) &&
                       A733_GIC_NS_VIEW(A733_GIC_STORED_FROM_NS(SS_BAND_SGI_PRIORITY(2)))==SS_BAND_SGI_PRIORITY(2) &&
                       A733_GIC_NS_VIEW(A733_GIC_STORED_FROM_NS(SS_BAND_SGI_PRIORITY(3)))==SS_BAND_SGI_PRIORITY(3),
                       "every band priority is representable at Non-secure EL1");
        sync_memory();
        *(volatile uint32_t *)(g+0x400)=word;
        *(volatile uint32_t *)(g+0x100)=SS_SCHEDULER_SGI_BITS&~UINT32_C(1);
        sync_memory();
        if(*(volatile uint32_t *)(g+0x400)!=word || (*(volatile uint32_t *)(g+0x100)&SS_SCHEDULER_SGI_BITS)!=SS_SCHEDULER_SGI_BITS)failed(c,0x73a);
    }
#endif
#ifdef SUNSTONE_TASK_DEADLINES
    if(!c){
        /* GIC-600/IHI0069: PPI27 is the level-sensitive virtual timer.
         * Verify its implemented Group1NS assignment in the Secure view;
         * Nonsecure IGROUPR reads cannot validate interrupt security. */
        uintptr_t g=s.redistributor+0x10000;
        const uint32_t ppi=UINT32_C(1)<<27,edge=UINT32_C(1)<<23;
        sync_memory();
        if(!(*(volatile uint32_t *)(g+0x80)&ppi) ||
           (*(volatile uint32_t *)(g+0xd00)&ppi))failed(c,0x736);
        *(volatile uint32_t *)(g+0xc04)&=~edge;
        sync_memory();
        if(*(volatile uint32_t *)(g+0xc04)&edge)failed(c,0x737);
    }
#endif
    a733_cached_records[c].redistributor=s.redistributor;
    sync_memory();a733_cached_records[c].state=2;sync_memory();
    uint64_t last=0;
    for(unsigned i=0;i<8;++i)for(;;) {
        sync_memory();uint64_t state=a733_cached_records[i].state,now=a733_smp_counter();
        if(state==6 || now<last || now>=boot_values[1])failed(c,5);
        last=now;if(state>=2)break;
    }
    if(a733_cached_allow_ns_code()!=1)failed(c,8);
    if(a733_cpu_coherence_enable_el3((uintptr_t)a733_cached_el3_l1,boot_values[1])!=1)failed(c,6);
    uint64_t sctlr,ttbr;
    __asm__ volatile("mrs %0,sctlr_el3\n mrs %1,ttbr0_el3":"=r"(sctlr),"=r"(ttbr));
    a733_cached_records[c].sctlr3=sctlr;a733_cached_records[c].ttbr3=ttbr;
    struct a733_rt_plan rt_plan;
    if(a733_rt_plan_image(&rt_plan)!=A733_RT_PLAN_OK)failed(c,0x73d);
    /* Program DSU L3 partitioning when the linked application declares
     * ss_rt_cores, or when the legacy SUNSTONE_LATENCY_L3_PARTITION option
     * requests a measurement partition. Non-declared images execute no DSU
     * partition register writes (Arm DSU TRM 100453_0300_00_en, A5.3/B1.12/B1.18). */
    int l3_enable=rt_plan.active;
    uint64_t l3_threadsid=rt_plan.active?rt_plan.threadsid[c]:0u;
    uint64_t l3_partcr=rt_plan.active?rt_plan.clusterpartcr:0u;
#ifdef SUNSTONE_LATENCY_L3_PARTITION
    if(!l3_enable) {
        l3_enable=1;
        l3_threadsid=(SUNSTONE_LATENCY_STREAM_MASK>>c&1u)?0u:1u;
        l3_partcr=SS_LATENCY_CAUSE_L3_PARTCR;
    }
#endif
#ifdef SUNSTONE_LATENCY_CAUSE
    {
        /* Read only; S3_0_C15_C4_3 is CLUSTERPARTCR_EL1 and S3_0_C15_C4_0 is
         * CLUSTERTHREADSID_EL1 (DSU TRM 100453). EL3 translation is on here. */
        struct ss_latency_cause_dsu *d=&ss_latency_cause_dsu_boot[c];
        __asm__ volatile("mrs %0,S3_0_C15_C3_1\n mrs %1,S3_0_C15_C3_0\n mrs %2,S3_0_C15_C4_3\n"
                         " mrs %3,S3_0_C15_C4_0\n mrs %4,actlr_el3"
                         :"=&r"(d->clusteridr),"=&r"(d->clustercfr),"=&r"(d->clusterpartcr),
                          "=&r"(d->clusterthreadsid),"=r"(d->actlr_el3)::"memory");
        /* CLUSTERPWRSTAT_EL1, CLUSTERACPSID_EL1, CLUSTERSTASHSID_EL1 and
         * CLUSTERTHREADSIDOVR_EL1 (DSU TRM 100453_0300, chapter B1). */
        __asm__ volatile("mrs %0,S3_0_C15_C3_7\n mrs %1,S3_0_C15_C4_1\n mrs %2,S3_0_C15_C4_2\n"
                         " mrs %3,S3_0_C15_C4_7"
                         :"=&r"(d->clusterpwrstat),"=&r"(d->clusteracpsid),"=&r"(d->clusterstashsid),
                          "=r"(d->clusterthreadsidovr)::"memory");
        d->captured=1;
    }
#endif
    if(l3_enable) {
        uint64_t boot_partcr,boot_sid;
        __asm__ volatile("mrs %0,S3_0_C15_C4_3\n mrs %1,S3_0_C15_C4_0"
                         :"=&r"(boot_partcr),"=r"(boot_sid)::"memory");
        if(boot_partcr||boot_sid) {
            __asm__ volatile("msr S3_0_C15_C4_3,xzr\n msr S3_0_C15_C4_0,xzr\n isb":::"memory");
            failed(c,0x73b);
        }
        a733_l3_partition_active=1u;
        sync_memory();
        uint64_t sid_after;
        __asm__ volatile("msr S3_0_C15_C4_0,%1\n isb\n mrs %0,S3_0_C15_C4_0"
                         :"=r"(sid_after):"r"(l3_threadsid):"memory");
#ifdef SUNSTONE_LATENCY_CAUSE
        ss_latency_cause_dsu_boot[c].threadsid_set=l3_threadsid;
        ss_latency_cause_dsu_boot[c].threadsid_after=sid_after;
#endif
        if((sid_after&7u)!=l3_threadsid)failed(c,0x738);
    }
    sync_memory();a733_cached_records[c].state=3;sync_memory();
    for(unsigned i=0;i<8;++i)for(;;) {
        sync_memory();uint64_t state=a733_cached_records[i].state,now=a733_smp_counter();
        if(state==6 || now<last || now>=boot_values[1])failed(c,7);
        last=now;if(state==3)break;
    }
    if(l3_enable) {
        /* Every core has verified reset state and set its CLUSTERTHREADSID_EL1.
         * CPU0 checks L3 presence (CLUSTERCFR_EL1[4]) and portion power status
         * (CLUSTERPWRSTAT_EL1[7:4] == 0b1111) before writing CLUSTERPARTCR_EL1;
         * secondaries wait until the partition is live before entering EL1. */
        if(!c) {
            uint64_t cfr,pwrstat,partcr_after;
            __asm__ volatile("mrs %0,S3_0_C15_C3_0\n mrs %1,S3_0_C15_C3_7"
                             :"=&r"(cfr),"=r"(pwrstat)::"memory");
            if(!(cfr&A733_DSU_CFR_L3_PRESENT)||
               (pwrstat&A733_DSU_PWRSTAT_PORTIONS_MASK)!=A733_DSU_PWRSTAT_ALL_PORTIONS)
                failed(c,0x73c);
            __asm__ volatile("msr S3_0_C15_C4_3,%1\n isb\n mrs %0,S3_0_C15_C4_3"
                             :"=r"(partcr_after):"r"(l3_partcr):"memory");
#ifdef SUNSTONE_LATENCY_CAUSE
            ss_latency_cause_dsu_boot[0].partition=l3_partcr;
            ss_latency_cause_dsu_boot[0].partcr_after=partcr_after;
#endif
            if(partcr_after!=l3_partcr)failed(c,0x739);
            a733_l3_partition_ready=1u;
            sync_memory();
        } else {
            for(;;) {
                sync_memory();
                uint64_t state0=a733_cached_records[0].state,now=a733_smp_counter();
                if(state0==6 || now<last || now>=boot_values[1])failed(c,7);
                last=now;
                if(a733_l3_partition_ready)break;
            }
        }
    }
    a733_cached_enter_el1(c,epoch,boot_values[1],boot_values[2],s.redistributor);
}
void a733_cpu_continue_primary_boot(uint64_t epoch) {local_boot(0,epoch);}
void a733_cpu_continue_boot(unsigned long core,uint64_t epoch,
                            struct a733_cpu_report *report,struct a733_cpu_command *command)
{
    if(!core || core>=8 || report!=&a733_cpu_mailboxes[core].report ||
       command!=&a733_cpu_mailboxes[core].command || command->state!=A733_ENTRY_RELEASE ||
       report->state!=A733_ENTRY_RELEASED || command->epoch!=epoch || report->epoch!=epoch ||
       command->core!=core || report->core!=core)park();
    local_boot((unsigned)core,epoch);
}
_Noreturn void a733_cached_el1(unsigned c,uint64_t epoch,uint64_t startup,uint64_t diagnostic,uint64_t rdist)
{
    if(c>=8 || native_core()!=c || !epoch || a733_smp_counter()>=startup)a733_cached_smc(3,0x200);
    /* Units built for relaxed alignment (cmake/codegen-align.cmake) and the unaligned memory routines make unaligned accesses to
     * Normal memory. They are legal only with SCTLR_EL1.A clear on this core, which the entry code writes for every core
     * (continue.S) and this read confirms before any task runs. */
    {uint64_t sctlr;__asm__ volatile("mrs %0, sctlr_el1":"=r"(sctlr));if(sctlr&2u)a733_cached_smc(3,0x207);}
    a733_cached_runtime[c].epoch=epoch;a733_cached_runtime[c].startup_deadline=startup;
    a733_cached_runtime[c].diagnostic_deadline=diagnostic;a733_cached_runtime[c].redistributor=rdist;
    if(a733_smp_pre_scheduler(c,epoch,startup/24)!=1)a733_cached_smc(3,0x201);
#ifdef SUNSTONE_A733_CPU_TOPOLOGY
    /* Read architectural identity/cache geometry at EL1 before any task. The
     * capture restores CSSELR after its documented ISB completion sequence. */
    extern void ss_cpu_observe_boot(unsigned core);
    ss_cpu_observe_boot(c);
#endif
    if(!c) {
#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
        if (a733_device_memory_prepare() != 1) a733_cached_smc(3, 0x203);
#else
        if (!a733_memory_local_prepare()) a733_cached_smc(3, 0x203);
#endif
        a733_smp_primary_el1();a733_cached_smc(4,0x202);
    }
#if configSS_LOCAL_TIMERS
    {
        /* This CPU arms its own timer for its deadlines (kernel/scheduler/freertos.c). The continuation made PPI 30
         * Group1NS and level-sensitive on every core; it sits at the API level with the tick and SGI 0, so no band
         * mask holds it (kernel/scheduler/bands.h). The timer starts stopped, whatever an earlier image left. */
        __asm__ volatile("msr cntp_ctl_el0, xzr\n isb":::"memory");
        uintptr_t g=rdist+0x10000;
        *(volatile uint8_t *)(g+0x400+30)=portMAX_API_PRIORITY_MASK;
        *(volatile uint32_t *)(g+0x100)=1u<<30;
        __asm__ volatile("dsb sy":::"memory");
    }
#endif
    uint64_t last=0;
    while(!__atomic_load_n(&ucPrimaryCoreInitDoneFlag,__ATOMIC_ACQUIRE)) {
        uint64_t now=a733_smp_counter();
        if(now<last || now>=startup)a733_cached_smc(3,0x203);
        last=now;__asm__ volatile("yield");
    }
    __atomic_store_n(&ucSecondaryCoresReadyFlags[c-1],1,__ATOMIC_RELEASE);
    __asm__ volatile("dsb sy\n sev\n svc #106":::"memory");
    a733_cached_smc(4,0x204);
}
