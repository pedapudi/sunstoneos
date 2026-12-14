#include "a733_fault_order.h"
#include "npu_construct.h"
#include "a733_npu_startup.h"
#include "sunstone_stack_callbacks.h"
#include "a733_clock_reference.h"
#include "a733_pll_lock.h"
#include "a733_gpu_spin.h"
#ifdef SUNSTONE_A733_OS
#include "sunstone_deadline.h"
#endif
#include "a733_npu_platform_native.h"
#include "a733_range.h"
#include "sunstone_crumb.h"

#define READY A733_NPU_PLATFORM_READY
#define PENDING A733_NPU_PLATFORM_PENDING
#define RETAINED A733_NPU_PLATFORM_RETAINED
#define CCU UINT32_C(0x02002000)
#define PCK A733_POWER_PCK_DOMAIN(4)
#define BIT(n) (UINT32_C(1)<<(n))
#define TICK_US (1000000u/configTICK_RATE_HZ)
#define SETTLE_US 2000u
/* PLL_NPU at CCU+0x2a0 (A733 User Manual V1.00 §4.1.6.56-60): enable 31, LDO
 * 30, lock enable 29, LOCK status 28, output gate 27, factors N 8-15, P0 20-22
 * and M1 1. Two profiles from a 24 MHz reference (docs/npu-pll.md): N=82,
 * P0=4, M1=1, a 1,968 MHz oscillator divided to 492 MHz; and N=71, P0=2,
 * M1=1, a 1,704 MHz oscillator divided to 852 MHz. DCDC2 stays at 800 mV. */
#define PLL (CCU+0x2a0)
#define PLL_LOCK BIT(28)
/* The board kernel preserves this inherited reserved bit with every PLL RMW.
 * Its function is unspecified; it is not a writable factor or SDM control. */
#define PLL_INHERITED BIT(24)
#define PLL_FACTORS UINT32_C(0x0070ff02)
#define FACTORS_492 UINT32_C(0x00305100)
#define FACTORS_852 UINT32_C(0x00104600)
#define PLL_ENABLED(f) (UINT32_C(0xe0000000)|(f)) /* After the enable table, LOCK clear. */
#define PLL_OPEN(f) (UINT32_C(0xe8000000)|(f))    /* With the output gate open. */
/* SID word 0x0300624c: the speed-bin code is bits 23:16 (dvfs_bak) when
 * nonzero, else bits 15:8 (dvfs_ori), mapped to an operating-point column by
 * vf_mapping_table (sun60iw2p1-cpu-vf.dtsi lines 3-17, linux-orangepi
 * 2ac08e8c). The NPU table's 852 MHz row (lines 2069-2091) lists 800 mV in
 * both oscillator columns of vf0200 (code 0x02), vf0201 (0x12), vf0400
 * (0x04), vf0500 (0x05) and vf0501 (0x15). Every other code, including an
 * unprogrammed 0, has no column, another voltage or no 852 MHz point. */
#define SID_DVFS UINT32_C(0x0300624c)
static unsigned bin_code(uint32_t word)
{
    unsigned code=(word>>16)&255;return code ? code : (word>>8)&255;
}
static int bin_allows_852(uint32_t word)
{
    unsigned code=bin_code(word);
    return code==0x02 || code==0x12 || code==0x04 || code==0x05 || code==0x15;
}
/* The default: the operating point the vendor driver selects for the speed
 * bin. It caps the rate at 1,008 MHz (npu-vfgear 0, vip_drv_device_platform.c
 * :655-686), lists only the table rows that have the bin's column
 * (:736-790) and keeps the highest such row at or below the cap (:703-734).
 * From the NPU table (sun60iw2p1-cpu-vf.dtsi lines 2036-2140), 24 MHz columns:
 *   vf0000 (code 0x00), vf0200 (0x02), vf0401 (0x14): 1,008 MHz at 960 mV;
 *   vf0300 (0x03), vf0501 (0x15): 1,008 MHz at 900 mV;
 *   vf0201 (0x12), vf0400 (0x04), vf0500 (0x05): 852 MHz at 800 mV;
 *   vf0100 (0x01), vf0101 (0x11), vf0600 (0x06) and unmapped codes: no row.
 * This startup sets no DCDC2 voltage; it runs a point at the verified 800 mV
 * and refuses every other bin, before any write. Both boards read code 4. */
static uint32_t vendor_top(uint32_t word)
{
    unsigned code=bin_code(word);
    return code==0x12 || code==0x04 || code==0x05 ? FACTORS_852 : 0;
}
/* Shared SRAM routing, SYSCTRL 0x03000008 bit 1, which the manual does not
 * document. Set, the 512 KiB shared SRAM (CPU 0x00074000-0x000f3fff, the NPU's
 * internal SRAM) belongs to the CPU: the boot ROM sets it on every entry
 * (fixs-brom 3a2a7d28, offsets 0x20c-0x220). Board U-Boot clears it and reads
 * it back at board init, before any NPU clock or reset change, to give the
 * SRAM to the NPU (u-boot-orangepi b791be84, board_sun60iw2.c:119-133 and
 * board.c:248-252). Images loaded through FEL never run U-Boot. */
#define SRAM_ROUTING UINT32_C(0x03000008)
#define SRAM_TO_CPU BIT(1)
/* One register write of a table: the masked field takes value, every other
 * bit keeps its read value. Bits in status are read-only status: they are
 * written as zero and ignored by the readback, as PLL LOCK is. */
struct step { uint32_t address, mask, value, status; };
/* Method-2 enable of a disabled PLL (manual §4.1.4.1): software gate enable
 * before No-Auto in CCU+0x1920, then LDO, factors, PLL enable and lock
 * enable. The output gate stays closed until LOCK. */
static const struct step pll_enable[]={
    {CCU+0x1920,BIT(16),BIT(16),0}, {CCU+0x1920,1,1,0}, {PLL,BIT(30),BIT(30),PLL_LOCK},
    {PLL,PLL_FACTORS,FACTORS_492,PLL_LOCK}, {PLL,BIT(31),BIT(31),PLL_LOCK},
    {PLL,BIT(29),BIT(29),PLL_LOCK}
};
#define PLL_ENABLE_FACTOR_STEP 3u
/* A rate change of a running, locked PLL in the order of the board kernel's
 * ccu_nm_set_rate with CONFIG_AW_STANDARD_CCU (ccu_nm.c lines 250-344 at
 * 2ac08e8c; the option is set in both shipped board kernel configurations):
 * output gate off (line 264), the N and output divider factors in one write
 * (314), lock enable cleared then set (329-334), LOCK (339); the output gate
 * opens again in the open stage (342). Each write is read back. */
static const struct step pll_retune[]={
    {PLL,BIT(27),0,PLL_LOCK}, {PLL,PLL_FACTORS,FACTORS_492,PLL_LOCK},
    {PLL,BIT(29),0,PLL_LOCK}, {PLL,BIT(29),BIT(29),PLL_LOCK}
};
#define PLL_RETUNE_FACTOR_STEP 1u
/* Apply a PLL table with its factor step set to the selected profile. */
static int apply(struct a733_npu_startup *,const struct step *,unsigned);
static int apply_factors(struct a733_npu_startup *s,const struct step *t,unsigned count,unsigned factor_step)
{
    struct step copy[6];
    for(unsigned i=0;i<count;++i)copy[i]=t[i];
    copy[factor_step].value=s->pll_factors;
    return apply(s,copy,count);
}
/* The local tables follow the pinned board kernel's fields: CCU+0xb00 module
 * divider bits 0-4, selector 24-26, gate 31; CCU+0xb04 bus gate 0, core
 * reset 16, AXI 17, AHB 18, SRAM reset 19. After domain 4 is ON and PLL_NPU
 * has locked, the PLL output gate opens; the shared SRAM is then routed to
 * the NPU while the resets are still asserted; then npu_clk_init's order in
 * the pinned VIPLite vip_drv_device_platform.c (lines 265-359): AHB, AXI and
 * core resets released, module selector PLL_NPU at divider 1, bus gate,
 * module gate. */
static const struct step pll_open[]={{PLL,BIT(27),BIT(27),PLL_LOCK}};
static const struct step local_open[]={
    {CCU+0xb04,BIT(18),BIT(18),0}, {CCU+0xb04,BIT(17),BIT(17),0}, {CCU+0xb04,BIT(16),BIT(16),0},
    {CCU+0xb00,0x0700001f,0,0}, {CCU+0xb04,1,1,0}, {CCU+0xb00,BIT(31),BIT(31),0}
};
/* npu_clk_uninit in the pinned VIPLite platform: module gate, bus gate, then
 * the AHB, AXI and core resets. PLL_NPU, the SRAM reset and domain 4 stay. */
static const struct step local_stop[]={
    {CCU+0xb00,BIT(31),0,0}, {CCU+0xb04,1,0,0},
    {CCU+0xb04,BIT(18),0,0}, {CCU+0xb04,BIT(17),0,0}, {CCU+0xb04,BIT(16),0,0}
};
#define STEPS(t) (sizeof(t)/sizeof(*(t)))
/* The supply wait ends when the owner sets its done bit. The owner bounds that
 * by its settle time after its first step, or by the PMIC provider's startup
 * deadline, plus its verification budget (docs/power-domains.md). */
#define SUPPLY_FAULTS (A733_POWER_PMIC_TRANSFER|A733_POWER_DOMAIN4_FAULT)

#if defined(__aarch64__) && !defined(__linux__)
static int privileged(void)
{uint64_t level;__asm__ volatile("mrs %0,CurrentEL":"=r"(level));return level==4;}
#else
/* Host models run the sequencer as one EL1 task. */
static int privileged(void){return 1;}
#endif

/* Native callbacks: the NPU allowlist adapter, the counter clock, the raw
 * counter and the shared register lock. */
static int native_read(void *v,uintptr_t a,uint32_t *out){(void)v;return a733_npu_platform_native_read(0,a,out);}
static int native_write(void *v,uintptr_t a,uint32_t value){(void)v;return a733_npu_platform_native_write(0,a,value);}
static int native_now(void *v,uint64_t *out)
{
    struct a733_npu_startup *s=v;
    return !atomic_load_explicit(&s->providers.locks->retained,memory_order_acquire) &&
        a733_counter_clock_now(s->providers.counter,out)==1;
}
/* Section 1.7: the LOCK spacing reads CNTPCT_EL0 directly; the counter clock
 * verified its 24 MHz frequency at initialization. */
static uint64_t native_spin_us(void *v)
{
    (void)v;uint64_t t=0;
#if defined(__aarch64__) && !defined(__linux__)
    __asm__ volatile("isb\n mrs %0,cntpct_el0":"=r"(t));
#endif
    return t/24;
}
static int native_enter(void *v,uint64_t deadline)
{struct a733_npu_startup *s=v;return a733_platform_lock_enter(s->providers.locks,A733_PLATFORM_REGISTER_LOCK,deadline);}
static void native_leave(void *v)
{struct a733_npu_startup *s=v;a733_platform_lock_leave(s->providers.locks,A733_PLATFORM_REGISTER_LOCK);}
static void native_retain(void *v)
{struct a733_npu_startup *s=v;(void)a733_platform_lock_retain(s->providers.locks,A733_PLATFORM_REGISTER_LOCK);}
/* From the power service task: the bound bootstrap task's notification. */
static void native_wake(void *v)
{struct a733_npu_startup *s=v;if(s->task)xTaskNotifyGive(s->task);}
static void row_wake(void *v)
{struct a733_npu_startup *s=v;if(s->ops.wake)SS_STACK_CALL(npu_startup_ops.wake, s->ops.wake)(s->cookie);}

/* First failure only: the shared SVC handler preserves a previous record.
 * Register aux is 0x4000 | (address & 0xffff) / 4; the caller identifies the
 * register family. Lifecycle aux is 0x2000 | startup stage. FAR preserves
 * every bit of the observed word or callback status. No extra MMIO read. */
#if defined(SUNSTONE_CRUMBS) && defined(__aarch64__) && !defined(__linux__)
#define STARTUP_REGISTER_FAIL(s,address,value,site,where) \
    sunstone_crumb_fail((site)|SUNSTONE_CRUMB_NPU_REGISTER|((((uint32_t)(address)&0xffffu)>>2)<<16),(uint32_t)(value),(where))
#define STARTUP_STATE_FAIL(s,value,site,where) \
    sunstone_crumb_fail((site)|SUNSTONE_CRUMB_NPU_STARTUP|(((s)?(s)->stage&255u:255u)<<16),(uint32_t)(value),(where))
#else
#define STARTUP_REGISTER_FAIL(s,address,value,site,where) ((void)0)
#define STARTUP_STATE_FAIL(s,value,site,where) ((void)0)
#endif
#define REGISTER_FAIL(s,address,value) STARTUP_REGISTER_FAIL(s,address,value,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
#define STATE_FAIL(s,value) STARTUP_STATE_FAIL(s,value,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
/* Keep short-circuit order: a failed comparison records the value already
 * read, at the statement which required it, before its caller can clean up. */
#define matches(s,address,value,mask,expected) \
    ((((value)&(mask))==(expected)) ? 1 : (REGISTER_FAIL(s,address,value),0))
#define state_ok(s,condition,value) ((condition) ? 1 : (STATE_FAIL(s,value),0))

static int before(struct a733_npu_startup *s,uint64_t *out,uint64_t deadline)
{
    uint64_t t;
    int result=SS_STACK_CALL(npu_startup_ops.now, s->ops.now)(s->cookie,&t);
    if(!state_ok(s,result==1,(uint32_t)result) ||
       !state_ok(s,a733_deadline_admit(t,&s->last_now,deadline),(uint32_t)t))return 0;
    if(out)*out=t;
    return 1;
}
static int now(struct a733_npu_startup *s,uint64_t *out)
{return before(s,out,s->config.deadline_us);}
static int read_at(struct a733_npu_startup *s,uintptr_t a,uint32_t *v,uint32_t site,const void *where)
{
    int result=SS_STACK_CALL(npu_startup_registers.read, s->ops.registers.read)(s->cookie,a,v);
    if(result==1)return 1;
    STARTUP_REGISTER_FAIL(s,a,(uint32_t)result,site,where);
    (void)site;(void)where;return 0;
}
#define rd(s,a,v) read_at(s,a,v,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
static int write_at(struct a733_npu_startup *s,uintptr_t a,uint32_t v,uint32_t site,const void *where)
{
    if(a==SRAM_ROUTING)sunstone_crumb((v&SRAM_TO_CPU) ? SUNSTONE_CRUMB_NPU_SRAM_TO_CPU : SUNSTONE_CRUMB_NPU_SRAM_TO_NPU,0);
    int result=SS_STACK_CALL(npu_startup_registers.write, s->ops.registers.write)(s->cookie,a,v);
    if(result==1)return 1;
    STARTUP_REGISTER_FAIL(s,a,(uint32_t)result,site,where);
    (void)site;(void)where;return 0;
}
#define wr(s,a,v) write_at(s,a,v,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
/* Apply the steps in order with a readback of each write; a field that
 * already holds its value is not written. Consecutive steps on one word use
 * the value last read from it. Returns 1 when every step completed. */
static int apply(struct a733_npu_startup *s,const struct step *t,unsigned count)
{
    uintptr_t at=0;uint32_t old=0;
    for(unsigned i=0;i<count;++i) {
        uint32_t actual,keep=~t[i].status;
        if(t[i].address!=at) {
            if(!rd(s,t[i].address,&old) ||
               (t[i].address==PLL && !matches(s,PLL,old,PLL_INHERITED,s->pll_inherited)))return 0;
            at=t[i].address;
        }
        uint32_t next=((old&~t[i].mask)|(t[i].value&t[i].mask))&keep;
        if((old&keep)==next)continue;
        if(t==local_stop)sunstone_crumb(SUNSTONE_CRUMB_NPU_LOCAL_STOP_WRITE,i);
        else if(t==local_open)sunstone_crumb(SUNSTONE_CRUMB_NPU_LOCAL_OPEN_WRITE,i);
        else if(t==pll_open)sunstone_crumb(SUNSTONE_CRUMB_NPU_PLL_OPEN_WRITE,i);
        if(!wr(s,t[i].address,next) || !rd(s,t[i].address,&actual) ||
           !matches(s,t[i].address,actual,keep,next))return 0;
        old=actual;
    }
    return 1;
}
static int check_at(struct a733_npu_startup *s,uintptr_t a,uint32_t mask,uint32_t expected,uint32_t site,const void *where)
{
    uint32_t v;
    if(!read_at(s,a,&v,site,where))return 0;
    if((v&mask)==expected)return 1;
    STARTUP_REGISTER_FAIL(s,a,v,site,where);
    (void)site;(void)where;return 0;
}
#define check(s,a,mask,expected) check_at(s,a,mask,expected,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
static int route_to_cpu(struct a733_npu_startup *s);
/* The fault's containment (A733_NPU_CONTAINED), once: local stop's table and the SRAM route back, the order of
 * a733_npu_startup_stop, under the register lock the fault holds or takes with a bounded wait. The time read is the
 * raw one: the startup deadline has often passed by the time of a fault. */
static unsigned contain(struct a733_npu_startup *s)
{
    if(!s->clock.id)return A733_NPU_CONTAIN_UNOWNED;
    const int held=s->register_held!=0;
    if(!held) {
        uint64_t t;
        if(SS_STACK_CALL(npu_startup_ops.now, s->ops.now)(s->cookie,&t)!=1 || t>UINT64_MAX-A733_NPU_CONTAIN_US ||
           SS_STACK_CALL(npu_startup_ops.enter, s->ops.enter)(s->cookie,t+A733_NPU_CONTAIN_US)!=1)
            return A733_NPU_CONTAIN_NO_LOCK;
        s->register_held=1;
    }
    const unsigned result=apply(s,local_stop,STEPS(local_stop)) && (!s->sram_routed || route_to_cpu(s)) ?
        A733_NPU_CONTAINED : A733_NPU_CONTAIN_WRITE;
    if(held)SS_STACK_CALL(npu_startup_ops.retain, s->ops.retain)(s->cookie);
    else SS_STACK_CALL(npu_startup_ops.leave, s->ops.leave)(s->cookie);
    s->register_held=0;
    return result;
}
static enum a733_npu_platform_result fault_at(struct a733_npu_startup *s,uint32_t site,const void *where)
{
    STARTUP_STATE_FAIL(s,s->stage,site,where);(void)site;(void)where;
    atomic_store_explicit(&s->window_open,0,memory_order_release);
    s->failed=1;
    (void)a733_fault_order_take(&s->fault_order);
    if(!s->contained)s->contained=contain(s);
    else if(s->register_held){SS_STACK_CALL(npu_startup_ops.retain, s->ops.retain)(s->cookie);s->register_held=0;}
    return RETAINED;
}
/* Before local PLL/NPU writes: release tokens. Established shared gates
 * persist for the resource manager lifetime. Uncertain gate effects use fault.
 * A refusal is often the startup deadline itself (the supply wait ends there now that the PMIC provider has no
 * startup deadline), so the releases get one bounded wait from the raw time, as contain() does; a failed or
 * overflowing read keeps the startup deadline. */
static enum a733_npu_platform_result refuse_at(struct a733_npu_startup *s,uint32_t site,const void *where)
{
    STARTUP_STATE_FAIL(s,s->stage,site,where);(void)site;(void)where;
    uint64_t deadline=s->config.deadline_us,t;
    if(SS_STACK_CALL(npu_startup_ops.now, s->ops.now)(s->cookie,&t)==1 && t<=UINT64_MAX-A733_NPU_CONTAIN_US &&
       t+A733_NPU_CONTAIN_US>deadline)deadline=t+A733_NPU_CONTAIN_US;
    if(s->pck.token)(void)a733_gpu_resources_release(s->providers.pck,s->config.pck_client,s->pck.token,deadline);
    if(s->rail.id)(void)a733_rail_release(s->providers.rails,&s->rail,deadline);
    if(s->clock.id)(void)a733_clock_release(s->providers.clocks,&s->clock,deadline);
    s->failed=1;return RETAINED;
}
#define fault(s) fault_at(s,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
#define refuse(s) refuse_at(s,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())
static int enter(struct a733_npu_startup *s)
{
    int held=SS_STACK_CALL(npu_startup_ops.enter, s->ops.enter)(s->cookie,s->config.deadline_us);
    if(held==1)s->register_held=1;
    else if(held)STATE_FAIL(s,(uint32_t)held);
    return held;
}
static int leave(struct a733_npu_startup *s)
{
    SS_STACK_CALL(npu_startup_ops.leave, s->ops.leave)(s->cookie);s->register_held=0;
    return now(s,0);
}

static int domain_check_at(struct a733_npu_startup *s,unsigned *domain,uint32_t site,const void *where)
{
    int result=a733_power_domain_check(s->providers.domains,4,domain);
    if(result==1)return 1;
    STARTUP_STATE_FAIL(s,(uint32_t)result,site,where);
    (void)site;(void)where;return 0;
}
#define domain_check(s,domain) domain_check_at(s,domain,SUNSTONE_CRUMB_FAIL_SITE(NPU),SUNSTONE_CRUMB_HERE())

static const uint32_t fabric_offsets[]={0x500,0x580,0x588};
/* PERI0 outputs that a fabric clock selects: the PLL is enabled, locked and
 * unmodulated, and each selected output has its No-Auto route, software
 * enable and effective gate (A733 User Manual §4.1.4.6, §4.1.6.255, 264). */
static int peri0(struct a733_npu_startup *s)
{
    uint32_t pll,a,b,automatic,status;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_PERI0,0);
    if(!rd(s,CCU+0xa0,&pll) || !matches(s,CCU+0xa0,pll,UINT32_C(0xfe000000),UINT32_C(0xfe000000)) || !matches(s,CCU+0xa0,pll,BIT(1),0) ||
       !rd(s,CCU+0xa8,&a) || !matches(s,CCU+0xa8,a,BIT(31),0) || !rd(s,CCU+0xac,&b) || !matches(s,CCU+0xac,b,BIT(27),0) ||
       !rd(s,CCU+0x1908,&automatic) || !rd(s,CCU+0x1988,&status))return 0;
    unsigned n=((pll>>8)&255)+1;
    if(n<53 || n>105){REGISTER_FAIL(s,CCU+0xa0,pll);return 0;}
    for(unsigned i=0;i<3;++i) {
        sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_PERI0_OUTPUT,i);
        unsigned mhz=a733_npu_parent_mhz[i][(s->config.fabric.fabric[i]>>24)&7],divisor,mask;
        switch(mhz) {
        case 24:continue;
        case 600:divisor=(((pll>>20)&7)+1)*2;mask=BIT(11)|BIT(9);break;
        case 400:divisor=(((pll>>20)&7)+1)*3;mask=BIT(11)|BIT(2)|BIT(1);break;
        case 800:divisor=((pll>>16)&7)+1;mask=BIT(10);break;
        case 480:divisor=((pll>>2)&7)+1;mask=BIT(8)|BIT(7);break;
        default:STATE_FAIL(s,mhz);return 0;
        }
        unsigned gates=mask<<16;
        if(!matches(s,CCU+0x1908,automatic,mask|gates,mask|gates) ||
           !matches(s,CCU+0x1988,status,gates,gates) || (24u*n!=mhz*divisor && (REGISTER_FAIL(s,CCU+0xa0,pll),1)))return 0;
    }
    return 1;
}
/* The register pass before the first write (npu-platform.md): the reference
 * clock, the fabric words against the record, PERI0 when selected, every
 * PLL_NPU consumer under its mask, PLL_NPU disabled or adopted with its
 * tuning words at reset, and the shared SRAM routed to the CPU. The owner has
 * checked coherent domain-4 policy and status; an inherited ON domain still
 * requires the same local reset/gate state. */
static int pass(struct a733_npu_startup *s)
{
    uint32_t osc,ref,v;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_REFERENCE,0);
    if(!rd(s,0x07090160,&osc) || !rd(s,CCU,&ref))return 0;
    if(!a733_clock_ref24_valid(osc,ref)) {
        if((osc&UINT32_C(0x10000002))!=UINT32_C(0x10000002))REGISTER_FAIL(s,0x07090160,osc);
        else REGISTER_FAIL(s,CCU,ref);
        return 0;
    }
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_SRAM,0);
    if(!check(s,SRAM_ROUTING,SRAM_TO_CPU,SRAM_TO_CPU))return 0;
    for(unsigned i=0;i<3;++i) {
        sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_AHB+i,i);
        if(!rd(s,CCU+fabric_offsets[i],&v) || !matches(s,CCU+fabric_offsets[i],v,a733_npu_fabric_masks[i],s->config.fabric.fabric[i]) ||
           (i && !matches(s,CCU+fabric_offsets[i],v,BIT(28)|BIT(27),0)))return 0;
    }
    if((s->shared&A733_CLOCK_PERI0) && !peri0(s))return 0;
    /* Video encode and decode gates closed, selector at most 6; bus word
     * gates closed and resets asserted. Preserve the original read order. */
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_VIDEO_ENC,0);
    if(!(rd(s,CCU+0xa80,&v) && matches(s,CCU+0xa80,v,BIT(31),0) &&
         (((v>>24)&7)<=6 || (REGISTER_FAIL(s,CCU+0xa80,v),0))))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_VIDEO_DEC,0);
    if(!(rd(s,CCU+0xa88,&v) && matches(s,CCU+0xa88,v,BIT(31),0) &&
         (((v>>24)&7)<=6 || (REGISTER_FAIL(s,CCU+0xa88,v),0))))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_VIDEO_BUS,0);
    if(!check(s,CCU+0xa8c,0x50005,0))return 0;
    /* NPU module gate closed; bus gate closed, core, AXI and AHB resets
     * asserted, SRAM reset released. */
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_MODULE,0);
    if(!(rd(s,CCU+0xb00,&v) && matches(s,CCU+0xb00,v,BIT(31),0) &&
         (((v>>24)&7)<=6 || (REGISTER_FAIL(s,CCU+0xb00,v),0))))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_RESETS,0);
    if(!check(s,CCU+0xb04,0xf0001,BIT(19)))return 0;
    /* DRAM0 gate on, DDRPLL, no update pending; the DRAM bus takes its
     * clock from the separate PHY PLL. */
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_DRAM_CLOCK,0);
    if(!check(s,CCU+0xc00,BIT(31)|BIT(27)|UINT32_C(0x07010000),BIT(31)))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_DRAM_PHY,0);
    if(!check(s,CCU+0xc0c,BIT(16),BIT(16)))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_CLOCK_MODES,0);
    if(!(check(s,CCU+0x1b10,1,0) && check(s,CCU+0x1b14,1,0) && check(s,CCU+0x1b1c,1,0)))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_PLL_PROFILE,0);
    if(!rd(s,PLL,&v))return 0;
    s->pll_inherited=v&PLL_INHERITED;
    /* The selected profile, before any write: the vendor's point for the
     * speed bin unless a733_npu_startup_rate chose one. */
    uint32_t sid;
    if(!s->pll_factors) {
        if(!rd(s,SID_DVFS,&sid) || (!(s->pll_factors=vendor_top(sid)) && (REGISTER_FAIL(s,SID_DVFS,sid),1)))return 0;
    } else if(s->pll_factors==FACTORS_852 && !(rd(s,SID_DVFS,&sid) && (bin_allows_852(sid) || (REGISTER_FAIL(s,SID_DVFS,sid),0))))return 0;
    const uint32_t other=s->pll_factors==FACTORS_852 ? FACTORS_492 : FACTORS_852;
    /* PLL_NPU adopted: enabled, locked at the selected profile with its output
     * gate open and its gate controls set, as local stop of an earlier startup
     * in this power lifetime leaves it. The vendor clock driver's enable
     * helper likewise returns without a write when the PLL's enable, LDO and
     * output gate are already set (ccu_gate.c:171-174 at 2ac08e8c). The same
     * state at the other profile is retuned by the vendor's rate change. */
    s->pll_adopted=(v&~PLL_INHERITED)==(PLL_OPEN(s->pll_factors)|PLL_LOCK);
    s->pll_retune=(v&~PLL_INHERITED)==(PLL_OPEN(other)|PLL_LOCK);
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_PLL_GATES,0);
    if(s->pll_adopted || s->pll_retune ? !check(s,CCU+0x1920,0x10001,0x10001) || !check(s,CCU+0x19a0,BIT(16),BIT(16)) :
       /* PLL_NPU disabled: enable, lock enable, LOCK and output gate clear,
        * with only the preserved inherited reserved bit outside documented fields. */
       !matches(s,PLL,v,UINT32_C(0xb8000000),0) || !matches(s,PLL,v,~(UINT32_C(0xf870ff02)|PLL_INHERITED),0))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_PLL_TUNING,0);
    if(!(check(s,CCU+0x2a4,1,0) && check(s,CCU+0x2a8,BIT(31),0) &&
        check(s,CCU+0x2ac,UINT32_C(0xff100000),UINT32_C(0x30000000)) &&
        check(s,CCU+0x2b0,UINT32_C(0x1f0000),UINT32_C(0xb0000))))return 0;
    sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_DONE,0);
    return 1;
}
/* The PLL_NPU control word without LOCK: after the enable table, or as
 * adopted with the output gate open. */
static uint32_t pll_word(const struct a733_npu_startup *s)
{return (s->pll_adopted ? PLL_OPEN(s->pll_factors) : PLL_ENABLED(s->pll_factors))|s->pll_inherited;}
/* LOCK without the register lock: the exclusive PLL_NPU token makes this
 * task the only writer of the control word. The shared wait
 * (a733_pll_lock.h) spaces every read 3 us after the previous one and makes
 * at most 100, about 420 us with the 20 us settle, so the spin does not
 * yield. An adopted PLL passes the same three consecutive observations. */
struct startup_lock_sample { struct a733_npu_startup *startup; uint32_t last; };
#ifdef SUNSTONE_A733_OS
/* The vendor's three LOCK samples, 3 us spacing and 20 us settle use
 * compare deadlines. No register lock is held while this task blocks. */
static int pll_pause(int (*now)(void *,uint64_t *),void *cookie,uint64_t next)
{
    uint64_t t;
    if(SS_STACK_CALL(npu_pll_wait.now, now)(cookie,&t)!=1)return 0;
    if(t>=next)return 1;
    const uint64_t until=sunstone_deadline_now_us()+next-t;
    do {
        const int result=sunstone_deadline_wait_until(until);
        if(result==SUNSTONE_DEADLINE_ERROR||SS_STACK_CALL(npu_pll_wait.now, now)(cookie,&t)!=1)return 0;
        if(t>=next)return 1;
        if(result==SUNSTONE_DEADLINE_EXPIRED)return 0;
    }while(1);
}
static int pll_wait(int (*read)(void *,uint32_t *),int (*now)(void *,uint64_t *),void *cookie,uint32_t word)
{
    struct a733_pll_lock lock={0};
    uint64_t t,next=0;uint32_t value;
    for(unsigned reads=0;reads<A733_PLL_LOCK_MAX_READS;++reads){
        if(!pll_pause(now,cookie,next)||SS_STACK_CALL(npu_pll_wait.read, read)(cookie,&value)!=1||
           (value&~A733_PLL_LOCK_BIT)!=word||SS_STACK_CALL(npu_pll_wait.now, now)(cookie,&t)!=1)return 0;
        next=t+A733_PLL_LOCK_GAP_US+1u;
        if(a733_pll_lock_count(&lock,t,(value&A733_PLL_LOCK_BIT)!=0))
            return pll_pause(now,cookie,a733_pll_lock_settled(&lock));
    }
    return 0;
}
#else
#define pll_wait a733_pll_lock_wait
#endif
static int lock_read(void *v,uint32_t *out)
{
    struct startup_lock_sample *sample=v;
    if(!rd(sample->startup,PLL,out))return 0;
    sample->last=*out;return 1;
}
static int lock_now(void *v,uint64_t *out)
{
    struct a733_npu_startup *s=((struct startup_lock_sample *)v)->startup;
#ifdef SUNSTONE_A733_OS
    if(!now(s,0))return 0;
#endif
    *out=SS_STACK_CALL(npu_startup_ops.spin_us, s->ops.spin_us)(s->cookie);return 1;
}
static int lock_wait(struct a733_npu_startup *s)
{
    struct startup_lock_sample sample={s,0};
    if(!pll_wait(SS_STACK_BIND(npu_pll_wait.read, lock_read),
                 SS_STACK_BIND(npu_pll_wait.now, lock_now),&sample,pll_word(s))) {
        REGISTER_FAIL(s,PLL,sample.last);return 0;
    }
    return now(s,0);
}
/* Route the shared SRAM to the NPU, with readback. The register pass found
 * the boot ROM's CPU routing, the NPU's AHB, AXI and core resets asserted
 * and its bus and module gates closed, and the exclusive NPU-local clock
 * token keeps them so. The word is read again here before the write. */
static int route_to_npu(struct a733_npu_startup *s)
{
    uint32_t entry,v;
    if(!rd(s,SRAM_ROUTING,&entry) || !matches(s,SRAM_ROUTING,entry,SRAM_TO_CPU,SRAM_TO_CPU) ||
       !wr(s,SRAM_ROUTING,entry&~SRAM_TO_CPU) ||
       !rd(s,SRAM_ROUTING,&v) || !matches(s,SRAM_ROUTING,v,UINT32_MAX,entry&~SRAM_TO_CPU))return 0;
    s->sram_routed=1;return 1;
}
/* After local stop has asserted the resets: route the shared SRAM back to
 * the CPU, with readback. A ROM return does not depend on this step; the
 * EL3 return path sets the bit again itself. */
static int route_to_cpu(struct a733_npu_startup *s)
{
    uint32_t routed,v;
    if(!s->sram_routed || !rd(s,SRAM_ROUTING,&routed) || !matches(s,SRAM_ROUTING,routed,SRAM_TO_CPU,0) ||
       !wr(s,SRAM_ROUTING,routed|SRAM_TO_CPU) ||
       !rd(s,SRAM_ROUTING,&v) || !matches(s,SRAM_ROUTING,v,UINT32_MAX,routed|SRAM_TO_CPU))return 0;
    s->sram_routed=0;return 1;
}
/* The opened state: domain 4 ON, the shared SRAM routed to the NPU, the NPU
 * resets released and its gates open, the module selector at PLL_NPU
 * divider 1, PLL_NPU locked with its output gate open. */
static int opened(struct a733_npu_startup *s)
{
    uint32_t v;
    return check(s,PCK,0xf,8) && check(s,PCK+8,0xf,8) && s->sram_routed &&
        check(s,SRAM_ROUTING,SRAM_TO_CPU,0) &&
        check(s,CCU+0xb04,0xf0001,0xf0001) && check(s,CCU+0xb00,0x8700001f,BIT(31)) &&
        rd(s,PLL,&v) && matches(s,PLL,v,UINT32_MAX,PLL_OPEN(s->pll_factors)|PLL_LOCK|s->pll_inherited);
}
static int owner_task(const struct a733_npu_startup *s)
{
    return s && s->initialized && !s->failed && s->task &&
        xTaskGetSchedulerState()==taskSCHEDULER_RUNNING && xTaskGetCurrentTaskHandle()==s->task && privileged();
}
enum a733_npu_platform_result a733_npu_startup_step(struct a733_npu_startup *s)
{
    if(!owner_task(s)){STATE_FAIL(s,0);return RETAINED;}
    uint64_t t;
    if(!now(s,&t))return s->stage<A733_NPU_STARTUP_ROW ? refuse(s) : fault(s);
    if(!s->entry_us)s->entry_us=t;
    const uint64_t deadline=s->config.deadline_us;
    for(;;) switch(s->stage) {
    case A733_NPU_STARTUP_TOKENS: {
        /* No temperature reading, so no clock may rise: PLL_NPU is not started (a733_clock_rise). */
        if(!s->clock.id && !state_ok(s,a733_clock_rise(s->providers.clocks)==A733_CLOCK_RISE_ALLOWED,
            (uint32_t)A733_CLOCK_REFUSE_NO_TEMPERATURE))return refuse(s);
        if(!s->clock.id) {
            enum a733_clock_result r=a733_clock_acquire(s->providers.clocks,s->config.owner,s->shared,
                A733_CLOCK_PLL_NPU|A733_CLOCK_NPU,deadline,&s->clock);
            if(r==A733_CLOCK_BUSY)return PENDING;
            if(!state_ok(s,r==A733_CLOCK_OK,(uint32_t)r))return refuse(s);
        }
        if(!s->rail.id) {
            enum a733_rail_result r=a733_rail_acquire(s->providers.rails,s->config.owner,
                A733_RAIL_BIT(A733_RAIL_DCDC2),0,deadline,&s->rail);
            if(r==A733_RAIL_BUSY)return PENDING;
            if(!state_ok(s,r==A733_RAIL_PENDING || r==A733_RAIL_READY,(uint32_t)r))return refuse(s);
        }
        enum a733_rail_result rail=a733_rail_poll(s->providers.rails,&s->rail);
        if(rail==A733_RAIL_BUSY || rail==A733_RAIL_PENDING)return PENDING;
        if(!state_ok(s,rail==A733_RAIL_READY,(uint32_t)rail))return refuse(s);
        if(!s->pck.token) {
            struct a733_gpu_power_resources ready={0};
            s->pck.mask=A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK|A733_GPU_RESOURCE_NPU_FABRIC|
                ((s->shared&A733_CLOCK_PERI0) ? A733_GPU_RESOURCE_PARENT : 0);
            s->pck.mode=A733_GPU_RESOURCE_STABLE;
            enum a733_gpu_resource_result r=a733_gpu_resources_acquire(s->providers.pck,s->config.pck_client,
                s->pck.mask,deadline,&s->pck.token,&ready);
            if(r==A733_GPU_RESOURCE_BUSY){s->pck.token=0;return PENDING;}
            /* FAULT can follow a completed resource-gate write. Preserve its
             * retained lease and the exclusive NPU clock and rail tokens. */
            if(r==A733_GPU_RESOURCE_FAULT){STATE_FAIL(s,(uint32_t)r);return fault(s);}
            if(r!=A733_GPU_RESOURCE_OK){STATE_FAIL(s,(uint32_t)r);s->pck.token=0;return refuse(s);}
        }
        /* The owner's done bit arrives within its supply deadline. */
        s->wait_until=a733_power_supply_deadline(s->providers.domains,deadline);
        if(!s->wait_until)return refuse(s);
        s->stage=A733_NPU_STARTUP_SUPPLY;
        break;
    }
    case A733_NPU_STARTUP_SUPPLY: {
        const unsigned w=a733_power_authority_load(&s->providers.rails->authority);
        if(w&SUPPLY_FAULTS){STATE_FAIL(s,w);return refuse(s);}
        /* DCDC2 verified is enough; the owner may still be reading DCDC4. */
        if(!(w&A733_POWER_DCDC2_VERIFIED)) {
            if(!(w&A733_POWER_SUPPLY_DONE)) {
                if(t<s->wait_until)return PENDING;
                STATE_FAIL(s,w);return refuse(s);
            }
            STATE_FAIL(s,w);return refuse(s);
        }
        s->stage=A733_NPU_STARTUP_PASS;
        break;
    }
    case A733_NPU_STARTUP_PASS: {
        /* Read-only: the owner's domain-4 check and the register pass. An
         * ordinary refusal releases tokens; shared gate enables persist. */
        sunstone_crumb(SUNSTONE_CRUMB_NPU_PASS_DOMAIN,4);
        int held=enter(s);
        if(held==0)return now(s,0) ? PENDING : refuse(s);
        if(held!=1)return fault(s);
        unsigned domain=8;
        if(!now(s,0) || !domain_check(s,&domain) ||
           !state_ok(s,domain==0 || domain==8,domain) || !pass(s)) {
            (void)leave(s);return refuse(s);
        }
        if(!leave(s))return refuse(s);
        /* Power before clocks: the vendor kernel attaches the NPU to domain 4
         * with power-on before its probe changes any NPU clock or reset
         * (drivers/base/platform.c:1399, power/domain.c:2774-2776). The owner
         * adopts an ON domain without a PCK600 write. The row was admitted
         * before the scheduler; a refusal of the request itself means an
         * earlier request is unanswered. */
        if(!a733_power_domain_request(&s->row,1) || !now(s,&t))return fault(s);
        s->wait_until=a733_power_row_deadline(s->providers.domains,t,deadline);
        /* A domain that the pass read ON is already powered, so PLL_NPU,
         * which lies outside it, starts while the owner adopts the domain.
         * An OFF domain is powered first. The local open table waits for
         * the row's ON answer in both cases. If the owner then refuses or
         * fails the row of an ON domain, the startup retains with PLL_NPU
         * enabled, possibly locked, and its output gate closed; the NPU
         * resets stay asserted and nothing is routed. */
        if(domain==8){s->stage=A733_NPU_STARTUP_ENABLE;break;}
        s->stage=A733_NPU_STARTUP_ROW;
        return PENDING;
    }
    case A733_NPU_STARTUP_ROW: {
        const enum a733_power_row_state r=a733_power_domain_state(&s->row);
        if(r==A733_POWER_ROW_PENDING)return t<s->wait_until ? PENDING : fault(s);
        if(!state_ok(s,r==A733_POWER_ROW_ON,(uint32_t)r))return fault(s);
        s->stage=s->pll_locked ? A733_NPU_STARTUP_OPEN : A733_NPU_STARTUP_ENABLE;
        break;
    }
    case A733_NPU_STARTUP_ENABLE: {
        /* The method-2 enable table, or the adopted control word read again
         * unchanged; then LOCK in both cases. */
        int held=enter(s);
        if(held!=1)return held==0 && now(s,0) ? PENDING : fault(s);
        uint32_t v;
        if(s->pll_adopted) {
            if(!now(s,0) || !rd(s,PLL,&v) || !matches(s,PLL,v,UINT32_MAX,pll_word(s)|PLL_LOCK))return fault(s);
        } else if(s->pll_retune) {
            /* The other profile's running PLL: the vendor's rate change. */
            if(!now(s,0) || !rd(s,PLL,&v) || !matches(s,PLL,v,UINT32_MAX,PLL_OPEN(s->pll_factors==FACTORS_852 ? FACTORS_492 : FACTORS_852)|
               PLL_LOCK|s->pll_inherited) || !apply_factors(s,pll_retune,STEPS(pll_retune),PLL_RETUNE_FACTOR_STEP))
                return fault(s);
            s->pll_retune=0;
        } else if(!now(s,0) || !apply_factors(s,pll_enable,STEPS(pll_enable),PLL_ENABLE_FACTOR_STEP))return fault(s);
        if(!leave(s) || !lock_wait(s))return fault(s);
        s->pll_locked=1;s->stage=A733_NPU_STARTUP_ROW;
        break;
    }
    case A733_NPU_STARTUP_OPEN: {
        int held=enter(s);
        if(held!=1)return held==0 && now(s,0) ? PENDING : fault(s);
        uint32_t v;
        if(!now(s,0) || !rd(s,PLL,&v) || !matches(s,PLL,v,UINT32_MAX,pll_word(s)|PLL_LOCK) ||
           !check(s,CCU+0x1920,0x10001,0x10001) || !check(s,CCU+0x19a0,BIT(16),BIT(16)) ||
           !apply(s,pll_open,STEPS(pll_open)) || !route_to_npu(s) ||
           !apply(s,local_open,STEPS(local_open)) || !now(s,&t) ||
           !a733_deadline_after(t,SETTLE_US+1,&s->wait_until))return fault(s);
        if(!leave(s))return fault(s);
        s->stage=A733_NPU_STARTUP_SETTLE;
        return PENDING;
    }
    case A733_NPU_STARTUP_SETTLE:
        /* The vendor platform waits 2 ms after its power and clock hook
         * (vip_drv_device_platform.c:1386-1387); checked against the counter.
         * The task blocks until the last tick before the end and spins the
         * remainder, at most one tick, on the raw counter. */
        if(t<s->wait_until) {
#ifdef SUNSTONE_A733_OS
            return PENDING; /* The owner arms the exact settle deadline. */
#else
            const uint64_t left=s->wait_until-t;
            if(left>TICK_US)return PENDING;
            uint64_t raw=SS_STACK_CALL(npu_startup_ops.spin_us, s->ops.spin_us)(s->cookie),until;
            if(!a733_deadline_after(raw,left,&until))return fault(s);
            struct a733_gpu_spin spin={0};
            while(raw<until) {
                if(!a733_gpu_spin_advancing(&spin,raw))return PENDING;
                raw=SS_STACK_CALL(npu_startup_ops.spin_us, s->ops.spin_us)(s->cookie);
            }
            if(!now(s,&t))return fault(s);
            if(t<s->wait_until)return PENDING;
#endif
        }
        s->stage=A733_NPU_STARTUP_FINAL;
        break;
    case A733_NPU_STARTUP_FINAL: {
        int held=enter(s);
        if(held!=1)return held==0 && now(s,0) ? PENDING : fault(s);
        if(!now(s,0) || !opened(s) || !now(s,0))return fault(s);
        if(!leave(s))return fault(s);
        s->stage=A733_NPU_STARTUP_READY;s->ready_us=s->last_now;
        atomic_store_explicit(&s->window_open,1,memory_order_release);
        return READY;
    }
    case A733_NPU_STARTUP_READY:
        return READY;
    default:
        return fault(s);
    }
}
enum a733_npu_platform_result a733_npu_startup_stop(struct a733_npu_startup *s)
{
    if(!owner_task(s)){STATE_FAIL(s,0);return RETAINED;}
    if(s->stage==A733_NPU_STARTUP_STOPPED)return READY;
    if(s->stage!=A733_NPU_STARTUP_READY || !now(s,0))return fault(s);
    /* The controller has closed; no register access follows. */
    atomic_store_explicit(&s->window_open,0,memory_order_release);
    int held=enter(s);
    if(held!=1)return held==0 && now(s,0) ? A733_NPU_PLATFORM_BUSY : fault(s);
    if(!now(s,0) || !opened(s) || !apply(s,local_stop,STEPS(local_stop)) ||
       !route_to_cpu(s) || !now(s,0))return fault(s);
    if(!leave(s))return fault(s);
    s->stage=A733_NPU_STARTUP_STOPPED;
    return READY;
}
/* The state local stop leaves (a733_npu_startup_stop): the NPU module and
 * bus gates closed, its core, AXI and AHB resets asserted, the shared SRAM
 * back with the CPU, and PLL_NPU locked at its profile with its gate
 * controls set and its output gate open. */
static int stopped(struct a733_npu_startup *s)
{
    uint32_t v;
    return check(s,SRAM_ROUTING,SRAM_TO_CPU,SRAM_TO_CPU) && check(s,CCU+0xb00,BIT(31),0) &&
        check(s,CCU+0xb04,UINT32_C(0x70001),0) && check(s,CCU+0x1920,0x10001,0x10001) &&
        check(s,CCU+0x19a0,BIT(16),BIT(16)) &&
        rd(s,PLL,&v) && matches(s,PLL,v,UINT32_MAX,PLL_OPEN(s->pll_factors)|PLL_LOCK|s->pll_inherited);
}
enum a733_npu_platform_result a733_npu_startup_restart(struct a733_npu_startup *s)
{
    if(!owner_task(s) || s->stage!=A733_NPU_STARTUP_STOPPED){STATE_FAIL(s,0);return RETAINED;}
    if(!now(s,0) || atomic_load_explicit(&s->window_open,memory_order_acquire) ||
       s->row.domains!=s->providers.domains || s->row.rail!=&s->rail ||
       s->row.wake_context!=s || s->row.owner!=s->config.owner || s->row.domain!=4 ||
       a733_power_domain_state(&s->row)!=A733_POWER_ROW_ON)return fault(s);
    enum a733_clock_result clock=a733_clock_token_status(s->providers.clocks,&s->clock);
    enum a733_rail_result rail=a733_rail_status(s->providers.rails,&s->rail);
    enum a733_gpu_resource_result pck=a733_gpu_resources_status(s->providers.pck,s->config.pck_client,&s->pck);
    if((clock!=A733_CLOCK_OK && clock!=A733_CLOCK_BUSY) ||
       (rail!=A733_RAIL_READY && rail!=A733_RAIL_BUSY) ||
       (pck!=A733_GPU_RESOURCE_OK && pck!=A733_GPU_RESOURCE_BUSY))return fault(s);
    if(clock==A733_CLOCK_BUSY || rail==A733_RAIL_BUSY || pck==A733_GPU_RESOURCE_BUSY)return PENDING;
    int held=enter(s);
    if(held!=1)return held==0 && now(s,0) ? PENDING : fault(s);
    unsigned domain=0;
    if(!now(s,0) || !domain_check(s,&domain) || !state_ok(s,domain==8,domain) ||
       !stopped(s) || !check(s,CCU+0xb04,0xf0001,BIT(19)))return fault(s);
    if(!leave(s))return fault(s);
    /* The ON row and its rail pin remain counted. Never enter PASS, whose
     * pre-write refusal releases tokens. This is the existing adoption path. */
    s->pll_adopted=1;s->pll_locked=0;s->stage=A733_NPU_STARTUP_ENABLE;
    return a733_npu_startup_step(s);
}
/* Board policy is independent of software ledger exclusivity. The NPU can
 * be its sole recorded holder while SoC and DRAM still consume DCDC2. The
 * shared SRAM/ROM contract independently prohibits PPU4 OFF. Refusal needs
 * no transport, register lock or live domain read, even after a fault. */
static enum a733_npu_platform_result physical_off_refused(struct a733_npu_startup *s)
{
    if(!owner_task(s)){STATE_FAIL(s,0);return RETAINED;}
    sunstone_crumb(SUNSTONE_CRUMB_NPU_POWER_PRECHECK,0);
    if(!s->off_refusal) {
        s->off_authority=a733_power_authority_load(&s->providers.rails->authority);
        s->off_rail_shared=s->rail.shared;s->off_rail_exclusive=s->rail.exclusive;
        s->off_request=atomic_load_explicit(&s->row.request,memory_order_relaxed);
        /* counted belongs to the service. Read it only after acquiring its
         * completed answer, which ends its mutation for this request. */
        s->off_counted=a733_power_domain_state(&s->row)==A733_POWER_ROW_PENDING ?
            UINT32_MAX : s->row.counted;
        s->off_sram_routed=s->sram_routed;
        s->off_refusal=A733_NPU_OFF_SHARED_SUPPLY|A733_NPU_OFF_SHARED_SRAM|
            ((s->off_authority&A733_POWER_DCDC2_VERIFIED) ? A733_NPU_OFF_SUPPLY_VERIFIED : 0);
    }
    sunstone_crumb(SUNSTONE_CRUMB_NPU_POWER_REFUSED,s->off_refusal);
    STATE_FAIL(s,s->off_refusal);
    /* A refusal of the board policy, not a hardware fault: the block stays as it is, with no register access. */
    if(!s->contained)s->contained=A733_NPU_CONTAIN_REFUSAL;
    return fault(s);
}
enum a733_npu_platform_result a733_npu_startup_power_off(struct a733_npu_startup *s)
{return physical_off_refused(s);}
enum a733_npu_platform_result a733_npu_startup_power_restart(struct a733_npu_startup *s)
{return physical_off_refused(s);}
void a733_npu_startup_retain(struct a733_npu_startup *s)
{
    if(owner_task(s))(void)fault(s);
}
/* The vendor changes the NPU clock only while no NPU core is powered
 * (vipdrv_clkfreq_set, vip_drv_os_debug.c:411-461), between npu_clk_uninit
 * and npu_clk_init (vip_drv_device_platform.c:822-886). After local stop the
 * same rate change as the enable stage runs: output gate off, factors, lock
 * enable cleared and set, LOCK, output gate on (ccu_nm.c:250-344). */
/* Only a stopped-retune command uses this deadline. The original startup
 * and restart bound stays in config; retained tokens have no time expiry. */
struct retune_wait { struct a733_npu_startup *startup; uint64_t spin_until; };
static int retune_read(void *v,uint32_t *out)
{return rd(((struct retune_wait *)v)->startup,PLL,out);}
static int retune_now(void *v,uint64_t *out)
{
    struct retune_wait *w=v;
    *out=SS_STACK_CALL(npu_startup_ops.spin_us, w->startup->ops.spin_us)(w->startup->cookie);return *out<w->spin_until;
}
static int retune_apply(struct a733_npu_startup *s,const struct step *steps,unsigned count,uint64_t deadline)
{
    for(unsigned i=0;i<count;++i)
        if(!before(s,0,deadline) || !apply(s,steps+i,1))return 0;
    return 1;
}
static void retune_leave(struct a733_npu_startup *s)
{SS_STACK_CALL(npu_startup_ops.leave, s->ops.leave)(s->cookie);s->register_held=0;}
int a733_npu_startup_retune_until(struct a733_npu_startup *s,unsigned mhz,uint64_t deadline)
{
    if(!owner_task(s) || s->stage!=A733_NPU_STARTUP_STOPPED || (mhz!=492 && mhz!=852) ||
       !deadline || !before(s,0,deadline))return 0;
    if(atomic_load_explicit(&s->window_open,memory_order_acquire) ||
       s->row.domains!=s->providers.domains || s->row.rail!=&s->rail ||
       s->row.wake_context!=s || s->row.owner!=s->config.owner || s->row.domain!=4 ||
       a733_power_domain_state(&s->row)!=A733_POWER_ROW_ON){(void)fault(s);return -1;}
    enum a733_clock_result clock=a733_clock_token_status(s->providers.clocks,&s->clock);
    enum a733_rail_result rail=a733_rail_status(s->providers.rails,&s->rail);
    enum a733_gpu_resource_result pck=a733_gpu_resources_status(s->providers.pck,s->config.pck_client,&s->pck);
    if((clock!=A733_CLOCK_OK && clock!=A733_CLOCK_BUSY) ||
       (rail!=A733_RAIL_READY && rail!=A733_RAIL_BUSY) ||
       (pck!=A733_GPU_RESOURCE_OK && pck!=A733_GPU_RESOURCE_BUSY)){(void)fault(s);return -1;}
    if(clock==A733_CLOCK_BUSY || rail==A733_RAIL_BUSY || pck==A733_GPU_RESOURCE_BUSY)return 0;
    const uint32_t target=mhz==852 ? FACTORS_852 : FACTORS_492;
    uint32_t sid;
    if(target==FACTORS_852 && !(rd(s,SID_DVFS,&sid) && (bin_allows_852(sid) || (REGISTER_FAIL(s,SID_DVFS,sid),0))))return 0;
    if(!before(s,0,deadline))return 0;
    int held=SS_STACK_CALL(npu_startup_ops.enter, s->ops.enter)(s->cookie,deadline);
    if(held!=1){if(held)(void)fault(s);return held ? -1 : 0;}
    s->register_held=1;
    unsigned domain=0;
    if(!before(s,0,deadline)){retune_leave(s);return 0;}
    if(!domain_check(s,&domain) || !state_ok(s,domain==8,domain)){(void)fault(s);return -1;}
    if(!stopped(s)){retune_leave(s);return 0;}
    if(!before(s,0,deadline)){retune_leave(s);return 0;}
    if(target==s->pll_factors){retune_leave(s);return before(s,0,deadline) ? 1 : 0;}
    /* Read the raw clock first: translating the remaining command budget
     * onto it is conservative even if the validated clock read takes time.
     * Keep the established raw-counter PLL loop, without wrapped time reads
     * for each 3 us lock sample. */
    struct retune_wait wait={s,0};
    const uint64_t spin=SS_STACK_CALL(npu_startup_ops.spin_us, s->ops.spin_us)(s->cookie);uint64_t t;
    if(!before(s,&t,deadline) || !a733_deadline_after(spin,deadline-t,&wait.spin_until)){
        retune_leave(s);return 0;
    }
    struct step steps[STEPS(pll_retune)];
    for(unsigned i=0;i<STEPS(steps);++i)steps[i]=pll_retune[i];
    steps[PLL_RETUNE_FACTOR_STEP].value=target;
    s->pll_factors=target;s->pll_adopted=0;
    if(!apply(s,steps,1) || !retune_apply(s,steps+1,STEPS(steps)-1,deadline)){(void)fault(s);return -1;}
    retune_leave(s);
    if(!pll_wait(SS_STACK_BIND(npu_pll_wait.read, retune_read),
                 SS_STACK_BIND(npu_pll_wait.now, retune_now),&wait,pll_word(s)) || !before(s,0,deadline)){
        (void)fault(s);return -1;
    }
    held=SS_STACK_CALL(npu_startup_ops.enter, s->ops.enter)(s->cookie,deadline);
    if(held!=1){(void)fault(s);return -1;}
    s->register_held=1;
    if(!retune_apply(s,pll_open,STEPS(pll_open),deadline) || !stopped(s)){
        (void)fault(s);return -1;
    }
    retune_leave(s);
    if(!before(s,0,deadline)){(void)fault(s);return -1;}
    return 1;
}
int a733_npu_startup_retune(struct a733_npu_startup *s,unsigned mhz)
{return a733_npu_startup_retune_until(s,mhz,s ? s->config.deadline_us : 0);}
int a733_npu_startup_prepared(struct a733_npu_startup *s)
{
    if(!owner_task(s))return -1;
    if(s->stage<A733_NPU_STARTUP_READY)return 0;
    if(s->stage!=A733_NPU_STARTUP_READY ||
       atomic_load_explicit(&s->providers.counter->failed,memory_order_acquire) ||
       atomic_load_explicit(&s->providers.clocks->failed,memory_order_acquire) ||
       atomic_load_explicit(&s->providers.locks->retained,memory_order_acquire)) {
        (void)fault(s);return -1;
    }
    return 1;
}
uint32_t a733_npu_startup_wait_ticks(struct a733_npu_startup *s)
{
    uint64_t t;
    if(!owner_task(s) || !now(s,&t))return 1;
    if(s->stage==A733_NPU_STARTUP_SETTLE)
        return t>=s->wait_until ? 0 : (uint32_t)((s->wait_until-t)/TICK_US);
    if((s->stage==A733_NPU_STARTUP_SUPPLY || s->stage==A733_NPU_STARTUP_ROW ||
        s->stage==A733_NPU_STARTUP_POWER_OFF_WAIT || s->stage==A733_NPU_STARTUP_POWER_ON_WAIT) && s->ops.wake) {
        /* A notification ends the wait; the deadline bounds it. */
        if(t>=s->wait_until)return 0;
        const uint64_t ticks=(s->wait_until-t+TICK_US-1)/TICK_US;
        return ticks>UINT32_MAX-1 ? UINT32_MAX-1 : (uint32_t)ticks;
    }
    return 1;
}
int a733_npu_startup_rate(struct a733_npu_startup *s,unsigned mhz)
{
    if(!s || !s->initialized || s->task || (mhz!=492 && mhz!=852) || !privileged() ||
       !npu_constructing())return 0;
    s->pll_factors=mhz==852 ? FACTORS_852 : FACTORS_492;return 1;
}
int a733_npu_startup_init(struct a733_npu_startup *s,const struct a733_npu_startup_config *c,
    const struct a733_npu_startup_providers *p,const struct a733_npu_startup_ops *o,void *cookie)
{
    a733_clock_mask_t shared;
    if(!privileged() || !npu_constructing() || !s || s->initialized ||
       !c || !p || !c->owner || !c->deadline_us || !a733_gpu_resources_client(p->pck,c->pck_client) ||
       !a733_npu_platform_scopes(&c->fabric,&shared) ||
       !p->counter || !p->counter->initialized || !p->clocks || !p->clocks->initialized ||
       !p->locks || !p->locks->initialized || !p->pck || !p->rails || !p->domains ||
       p->domains->self!=p->domains || !p->domains->pmic ||
       (o && (!o->registers.read || !o->registers.write || !o->now || !o->spin_us || !o->enter ||
              !o->leave || !o->retain)) ||
       !a733_ranges_disjoint(s,sizeof(*s),c,sizeof(*c)) || !a733_ranges_disjoint(s,sizeof(*s),p,sizeof(*p)))return 0;
    const struct a733_npu_startup_ops native={
        {SS_STACK_BIND(npu_startup_registers.read, native_read), SS_STACK_BIND(npu_startup_registers.write, native_write)},
        SS_STACK_BIND(npu_startup_ops.now, native_now), SS_STACK_BIND(npu_startup_ops.spin_us, native_spin_us),
        SS_STACK_BIND(npu_startup_ops.enter, native_enter), SS_STACK_BIND(npu_startup_ops.leave, native_leave),
        SS_STACK_BIND(npu_startup_ops.retain, native_retain), SS_STACK_BIND(npu_startup_ops.wake, native_wake)
    };
    s->config=*c;s->providers=*p;s->ops=o ? *o : native;s->cookie=o ? cookie : s;s->shared=shared;
    s->pll_factors=0; /* The vendor's point for the speed bin, resolved by the register pass. */
    if(s->row.domains) {
        if(s->row.domains!=p->domains || s->row.owner!=c->owner || s->row.rail!=&s->rail || s->row.domain!=4)return 0;
    } else if(!a733_npu_startup_register(s,p->domains,c->owner))return 0;
    s->initialized=1;return 1;
}
int a733_npu_startup_register(struct a733_npu_startup *s,struct a733_power_domains *d,uint64_t owner)
{
    /* No NPU image makes a supply transition, so the owner verifies DCDC2 at
     * its first step instead of after the 5,160 us settle. */
    return s && !s->initialized && !s->row.domains && a733_power_domain_row_init(&s->row,d,4,owner,&s->rail) &&
        a733_power_domains_settled_supply(d);
}
int a733_npu_startup_bind_task(struct a733_npu_startup *s,TaskHandle_t task)
{
    if(!s || !s->initialized || s->failed || s->task || !task || !privileged() ||
       !npu_constructing())return 0;
    s->task=task;
    /* Before the service first runs, so its first answer already wakes. */
    s->row.wake=SS_STACK_BIND(a733_power_domain_row.wake, row_wake);s->row.wake_context=s;
    return 1;
}
