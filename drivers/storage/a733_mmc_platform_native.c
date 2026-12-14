#include <sunstone_stack_callbacks.h>
#include "a733_mmc_platform_native.h"
#include "a733_storage_update.h"
#include "a733_platform_locks.h"
#include "a733_range.h"
#include "sunxi_smhc.h"
#ifdef A733_MMC_NATIVE_HOST_TEST
/* Host build for checks/a733-mmc-native-filter.c, which runs the register filter's own rules: the AArch64 task-state
 * test and the register accesses go through hooks the check supplies. Never defined for an image. */
#include <stdint.h>
uint32_t a733_native_host_load(uintptr_t address);
void a733_native_host_store(uintptr_t address, uint32_t value);
int a733_native_host_current(void *binding);
#define MMIO_LOAD(a) a733_native_host_load((uintptr_t)(a))
#define MMIO_STORE(a,v) a733_native_host_store((uintptr_t)(a),(v))
#define BARRIER() ((void)0)
#else
#include "task.h"
#if INCLUDE_xTaskGetSchedulerState != 1 || INCLUDE_xTaskGetCurrentTaskHandle != 1 || INCLUDE_xSemaphoreGetMutexHolder != 1
#error "MMC native binding requires scheduler-state, task and mutex-owner APIs"
#endif
#define MMIO_LOAD(a) (*(volatile const uint32_t *)(a))
#define MMIO_STORE(a,v) (*(volatile uint32_t *)(a)=(v))
#define BARRIER() __asm__ volatile("dsb sy" ::: "memory")
#endif
static int current(void *cookie)
{
    struct a733_mmc_platform_native *n=cookie;
    if(!n||!n->initialized||!a733_platform_lock_live(n->locks))return 0;
#ifdef A733_MMC_NATIVE_HOST_TEST
    return a733_native_host_current(cookie);
#else
    uint64_t el,flags,nesting,critical;
    __asm__ volatile("mrs %0, CurrentEL\n mrs %1, daif" : "=r"(el),"=r"(flags));
    if (!n || !n->initialized || el!=4 || (flags&0x80)) return 0;
    /* Read the port's task/interrupt state with the same short IRQ exclusion
     * used by the shared lock implementation. Never admit ISR or critical code. */
    __asm__ volatile("msr daifset, #2" ::: "memory");
#if configNUMBER_OF_CORES > 1
    uint64_t core;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(core));
    nesting=core<configNUMBER_OF_CORES ? xPortCoreStates[core].ullPortInterruptNesting : 1;
    critical=core<configNUMBER_OF_CORES ? xPortCoreStates[core].ullCriticalNesting : 1;
#else
    extern uint64_t ullPortInterruptNesting;
    extern volatile uint64_t ullCriticalNesting;
    nesting=ullPortInterruptNesting; critical=ullCriticalNesting;
#endif
    __asm__ volatile("msr daif, %0" :: "r"(flags) : "memory");
    return !nesting && !critical && xTaskGetSchedulerState()==taskSCHEDULER_RUNNING &&
        xTaskGetCurrentTaskHandle()==(TaskHandle_t)n->owner_task;
#endif
}

static int now(void *cookie,uint64_t *v)
{
    struct a733_mmc_platform_native *n=cookie;
    return a733_platform_lock_live(n->locks)&&SS_STACK_CALL(a733_platform_locks.now, n->locks->now)(n->locks->context,v);
}
static int admit(void *cookie,const struct a733_mmc_platform_config *c,const struct a733_clock_token *t)
{
    struct a733_mmc_platform_native *n=cookie;
    if(c->kind!=n->kind||c->emmc_host!=n->emmc_host||!current(n))return -1;
    int r=SS_STACK_CALL(a733_mmc_native.admit, n->admit)(n->admission_cookie,c,t);
    if(r==1){n->sd_profile=c->sd_profile;n->pf_switchable=c->pf_switchable;}
    return r;
}
/* A successful lock entry is cached until leave or retain, so each access
 * needs no kernel critical section to query the mutex holder. */
static int enter(void *cookie,uint64_t deadline)
{
    struct a733_mmc_platform_native *n=cookie;
    n->holding=current(n)&&a733_platform_lock_enter(n->locks,A733_PLATFORM_REGISTER_LOCK,deadline)==1;
    return (int)n->holding;
}
static void leave(void *cookie)
{
    struct a733_mmc_platform_native *n=cookie;
    n->holding=0;a733_platform_lock_leave(n->locks,A733_PLATFORM_REGISTER_LOCK);
}
static void retain(void *cookie)
{
    struct a733_mmc_platform_native *n=cookie;
    n->holding=0;configASSERT(a733_platform_lock_retain(n->locks,A733_PLATFORM_REGISTER_LOCK)==1);
}
static uintptr_t fifo_address(const struct a733_mmc_platform_native *n)
{return A733_MMC_BASE(a733_mmc_slot(n->kind,n->emmc_host))+SUNXI_SMHC_FIFO;}
static int allowed(struct a733_mmc_platform_native *n,uintptr_t a,unsigned writing)
{
    if(!current(n))return 0;
    int fifo=writing&&a==fifo_address(n)&&n->update;
    if(!fifo&&!a733_mmc_platform_native_address_selected(n->kind,n->emmc_host,a,writing))return 0;
    return n->holding&&!(atomic_load_explicit(&n->locks->retained,memory_order_acquire)&1u);
}
/* Device accesses to one peripheral stay ordered; barriers bracket the burst. */
static int load(struct a733_mmc_platform_native *n,uintptr_t a,uint32_t *v,unsigned count)
{
    if(!v||!count||count>SUNXI_MMC_FIFO_WORDS||!allowed(n,a,0))return 0;
    BARRIER();
    for(unsigned i=0;i<count;++i)v[i]=MMIO_LOAD(a);
    BARRIER();return 1;
}
static int store(uintptr_t a,const uint32_t *v,unsigned count)
{
    BARRIER();
    for(unsigned i=0;i<count;++i)MMIO_STORE(a,v[i]);
    BARRIER();return 1;
}
static int read32(void *cookie,uintptr_t a,uint32_t *v)
{return load(cookie,a,v,1);}
static int read_fifo(void *cookie,uintptr_t a,uint32_t *v,unsigned count)
{
    struct a733_mmc_platform_native *n=cookie;
    return n&&a==fifo_address(n)&&load(n,a,v,count);
}
static int write_fifo(void *cookie,uintptr_t a,const uint32_t *v,unsigned count)
{
    struct a733_mmc_platform_native *n=cookie;
    if(!n||!v||!count||count>SUNXI_MMC_FIFO_WORDS||a!=fifo_address(n)||!allowed(n,a,1)||
       !a733_mmc_platform_native_fifo_allowed(n->kind,n->emmc_host,n->update,a,count))return 0;
    return store(a,v,count);
}
/* The UHS-I profile's PF selector writes: 1.8 V once, and, after this binding stored that write, 3.3 V once at close with the
 * card clock off (the controller's CLKCR enable bits clear). The default aperture filter keeps the selector read-only. */
static int pf_select(struct a733_mmc_platform_native *n,uint32_t v)
{
    if(n->kind!=SUNXI_MMC_SD||n->sd_profile!=SUNXI_MMC_SD_UHS_SDR104||v>1||!current(n)||!n->holding||
       (atomic_load_explicit(&n->locks->retained,memory_order_acquire)&1u))return 0;
    if(v==0){if(n->bank_1v8)return 0;n->bank_1v8=1;return store(0x02000070,&v,1);}
    if(!n->bank_1v8||(MMIO_LOAD((uintptr_t)A733_MMC_BASE(a733_mmc_slot(n->kind,n->emmc_host))+SUNXI_SMHC_CLKCR)&(3u<<16)))return 0;
    n->bank_1v8=0;return store(0x02000070,&v,1);
}
/* The PF withstand field (GPIO_POW_MOD_SEL bits 11:10) on a board that declares the PF supply switchable: once from a fixed 3.3 V mode
 * (00 or 10) to adaptive (01), and, after this binding stored that write, back to the field it replaced. No other bit may change. */
static int pf_mode(struct a733_mmc_platform_native *n,uint32_t v)
{
    if(n->kind!=SUNXI_MMC_SD||n->sd_profile!=SUNXI_MMC_SD_UHS_SDR104||!n->pf_switchable||!current(n)||!n->holding||
       (atomic_load_explicit(&n->locks->retained,memory_order_acquire)&1u))return 0;
    uint32_t old=MMIO_LOAD(0x02000040),from=old>>10&3u,to=v>>10&3u;
    if((old^v)&~(3u<<10))return 0;
    if(!n->pf_mode_set&&(from==0||from==2)&&to==1){n->pf_mode_set=1;n->pf_mode_found=from;return store(0x02000040,&v,1);}
    if(n->pf_mode_set&&from==1&&to==n->pf_mode_found){n->pf_mode_set=0;return store(0x02000040,&v,1);}
    return 0;
}
static int write32(void *cookie,uintptr_t a,uint32_t v)
{
    struct a733_mmc_platform_native *n=cookie;
    if(a==0x02000070)return n&&pf_select(n,v);
    if(a==0x02000040)return n&&pf_mode(n,v);
    if(!allowed(n,a,1))return 0;
    unsigned slot=a733_mmc_slot(n->kind,n->emmc_host);
    uintptr_t base=A733_MMC_BASE(slot);
    uintptr_t module=A733_MMC_MODULE(slot);
    unsigned uhs=n->kind==SUNXI_MMC_SD&&n->sd_profile==SUNXI_MMC_SD_UHS_SDR104;
    if(a==base+SUNXI_SMHC_FIFO) {
        if(!a733_mmc_platform_native_transfer_allowed(n->kind,n->emmc_host,n->update,a,v))return 0;
    } else if(a==base+SUNXI_SMHC_THLD) {
#if !defined(SUNXI_MMC_READ_ONLY) && defined(A733_MMC_BOUNDED_WRITER)
        /* The SDR104 read threshold, or the write threshold of a verified bounded writer. */
        if(!uhs&&!(n->kind==SUNXI_MMC_SD&&a733_storage_bounds_threshold_ok(n->bounds)))return 0;
#else
        if(!uhs)return 0; /* The SDR104 read threshold; no other profile writes it. */
#endif
    } else if(a==0x03400198||a==0x03400298||a==0x03400398) {
        if(v!=A733_MMC_GIC_BIT(slot))return 0;   /* only this controller's interrupt */
    } else if(a==module||a==A733_MMC_BUS(slot)) {
        uint32_t mask=a==module?UINT32_C(0x87001f1f):UINT32_C(0x10001);
        BARRIER();
        uint32_t old=MMIO_LOAD(a);
        if(a==module){
            /* Arbitrary factors can never enable a running clock here; the terminal close restores the inherited factors only
             * after module and bus are off (the rule is shared with the host models). */
            if(!a733_mmc_platform_native_module_write_allowed(n->kind,n->sd_profile,old,v,MMIO_LOAD((uintptr_t)A733_MMC_BUS(slot))))return 0;
            /* Enabling the 400 MHz module requires PF at 1.8 V and the
             * controller's output clock stopped. Gating it off is safe. */
            if (SUNSTONE_A733_OS_SD_SDR104_200 && (v & mask) == UINT32_C(0x81000000) &&
                (!n->bank_1v8 || MMIO_LOAD(base + SUNXI_SMHC_CLKCR))) return 0;
        }else if((old^v)&~mask)return 0;
    } else if(a==base+SUNXI_SMHC_CMD) {
        if((v&SUNXI_SMHC_CMD_VOLTAGE_SWITCH)&&(!uhs||(!(v&SUNXI_SMHC_CMD_UPDATE_CLOCK)&&(v&SUNXI_SMHC_CMD_INDEX)!=11)))return 0;
        if((v&SUNXI_SMHC_CMD_WRITE)&&(v&SUNXI_SMHC_CMD_INDEX)!=25u) {   /* CMD25 has its own bounded rule below */
            if(!a733_mmc_platform_native_transfer_allowed(n->kind,n->emmc_host,n->update,a,v))return 0;
        }
        if((v&SUNXI_SMHC_CMD_INDEX)==25u) {
            /* Whatever its other bits (a clock-update word included), a command with index 25 must pass the bounded rule. */
#if !defined(SUNXI_MMC_READ_ONLY) && defined(A733_MMC_BOUNDED_WRITER)
            if(n->kind!=SUNXI_MMC_SD||!n->bounds||
               !a733_storage_bounds_cmd25_ok(n->bounds,v,MMIO_LOAD(base+SUNXI_SMHC_ARG),
                    MMIO_LOAD(base+SUNXI_SMHC_BLKSZ),MMIO_LOAD(base+SUNXI_SMHC_BCNT),n->write_dma_blocks))return 0;
#else
            return 0;          /* an image without the bounded writer (A733_MMC_BOUNDED_WRITER) never writes data through CMD25 */
#endif
        } else if(!(v&SUNXI_SMHC_CMD_UPDATE_CLOCK))switch(v&SUNXI_SMHC_CMD_INDEX) {
        case 0:case 1:case 2:case 3:case 7:case 8:case 9:case 13:
        case 16:case 17:case 18:case 41:case 55:break;
        case 11:case 19:
            /* UHS-I only: CMD11 with the voltage-switch flag and the CMD19
             * tuning read, each with a zero argument. */
            {uint32_t argument=MMIO_LOAD(base+SUNXI_SMHC_ARG);
             uint32_t flags=SUNXI_SMHC_CMD_START|SUNXI_SMHC_CMD_CRC|SUNXI_SMHC_CMD_RESP;
             if(!uhs||argument||v!=((v&SUNXI_SMHC_CMD_INDEX)==11?flags|SUNXI_SMHC_CMD_VOLTAGE_SWITCH|11u:
                flags|SUNXI_SMHC_CMD_WAIT|SUNXI_SMHC_CMD_DATA|19u))return 0;}
            break;
        case 6:case 51:
            if(n->kind!=SUNXI_MMC_SD||!n->sd_profile)return 0;
            /* New SD commands have fixed read-only protocol forms. No eMMC
             * SWITCH or write-direction command is admitted by this path. */
            {uint32_t argument=MMIO_LOAD(base+SUNXI_SMHC_ARG);
             uint32_t flags=SUNXI_SMHC_CMD_START|SUNXI_SMHC_CMD_WAIT|SUNXI_SMHC_CMD_CRC|SUNXI_SMHC_CMD_RESP;
             if((v&SUNXI_SMHC_CMD_INDEX)==51){if(v!=(flags|SUNXI_SMHC_CMD_DATA|51u)||argument)return 0;}
             else if(v==(flags|6u)){if(argument!=2)return 0;}
             else if(v==(flags|SUNXI_SMHC_CMD_DATA|6u)){if(n->sd_profile<SUNXI_MMC_SD_HIGH_SPEED4||
                 (argument!=0x00fffff1&&argument!=0x80fffff1&&(!uhs||(argument!=0x00fffff3&&argument!=0x80fffff3&&argument!=0x00fffff2&&argument!=0x80fffff2))))return 0;}
             else return 0;}
            break;
        case 24:if(!a733_mmc_platform_native_transfer_allowed(n->kind,n->emmc_host,n->update,a,v))return 0;break;
        default:return 0;
        }
    }
    return store(a,&v,1);
}
static int barrier(void *cookie)
{
    if(!current(cookie))return 0;
    BARRIER();return 1;
}
static int outside(void *cookie,const void *v,size_t bytes)
{
    struct a733_mmc_platform_native *n=cookie;
    return n&&a733_ranges_disjoint(n,sizeof(*n),v,bytes)&&a733_ranges_disjoint(n->locks,sizeof(*n->locks),v,bytes);
}
int a733_mmc_platform_native_init_selected(struct a733_mmc_platform_native *n,
    struct a733_platform_locks *locks,void *task,enum sunxi_mmc_kind kind,enum a733_mmc_emmc_host host,
    int (*admission)(void *,const struct a733_mmc_platform_config *,const struct a733_clock_token *),void *cookie)
{
    if(!n||n->initialized||!locks||!locks->initialized||!task||!admission||
       (kind!=SUNXI_MMC_SD&&kind!=SUNXI_MMC_EMMC)||(unsigned)host>A733_MMC_EMMC_SDC3||
       (kind==SUNXI_MMC_SD&&host))return 0;
    n->emmc_host=host;n->kind=kind;n->locks=locks;n->owner_task=task;n->admit=admission;n->admission_cookie=cookie;
    n->operations=(struct a733_mmc_platform_ops){
        .now_us = SS_STACK_BIND(a733_mmc_platform_ops.now_us, now),
        .current = SS_STACK_BIND(a733_mmc_platform_ops.current, current),
        .admit = SS_STACK_BIND(a733_mmc_platform_ops.admit, admit),
        .enter = SS_STACK_BIND(a733_mmc_platform_ops.enter, enter),
        .leave = SS_STACK_BIND(a733_mmc_platform_ops.leave, leave),
        .retain = SS_STACK_BIND(a733_mmc_platform_ops.retain, retain),
        .read = SS_STACK_BIND(a733_mmc_platform_ops.read, read32),
        .write = SS_STACK_BIND(a733_mmc_platform_ops.write, write32),
        .barrier = SS_STACK_BIND(a733_mmc_platform_ops.barrier, barrier),
        .outside = SS_STACK_BIND(a733_mmc_platform_ops.outside, outside),
        .read_fifo = SS_STACK_BIND(a733_mmc_platform_ops.read_fifo, read_fifo),
        .write_fifo = SS_STACK_BIND(a733_mmc_platform_ops.write_fifo, write_fifo),
    };
    n->update=NULL;n->bounds=NULL;n->holding=0;n->initialized=1;return 1;
}

int a733_mmc_platform_native_init(struct a733_mmc_platform_native *n,
    struct a733_platform_locks *locks,void *task,enum sunxi_mmc_kind kind,
    int (*admission)(void *,const struct a733_mmc_platform_config *,const struct a733_clock_token *),void *cookie)
{return a733_mmc_platform_native_init_selected(n,locks,task,kind,A733_MMC_EMMC_SDC2,admission,cookie);}

#if !defined(SUNXI_MMC_READ_ONLY) && defined(A733_MMC_BOUNDED_WRITER)
int a733_mmc_platform_native_bind_bounds(struct a733_mmc_platform_native *n,const struct a733_mmc_platform *p,
                                         const struct a733_storage_bounds *b)
{
    /* The card test is made here, from the platform's own identified card, so no caller can skip or misstate it:
     * an SD card addressed by sector, behind this very binding, with a verified bounds object. */
    if(!n||!n->initialized||n->bounds||n->kind!=SUNXI_MMC_SD||!b||b->state!=A733_BOUNDS_VERIFIED||!current(n)||
       !p||p->cookie!=n||p->config.kind!=n->kind||!p->core.card.sectors||!p->config.dma||!sunxi_mmc_dma_write_blocks(p->config.dma_slots,p->config.write_dma_segment)||
       !a733_storage_bounds_card_ok(b,p->config.kind==SUNXI_MMC_SD,p->core.card.sector_addressed,p->core.card.cid))return 0;
    n->write_dma_blocks=sunxi_mmc_dma_write_blocks(p->config.dma_slots,p->config.write_dma_segment);
    n->bounds=b;return 1;
}
#endif
#ifndef SUNXI_MMC_READ_ONLY
int a733_mmc_platform_native_bind_update(struct a733_mmc_platform_native *n,struct a733_storage_update *u)
{
    if(!n||!n->initialized||n->update||!u||!current(n)||!a733_storage_update_owned(u,u->platform)||
       u->platform->update!=u||u->platform->cookie!=n||u->platform->ops.write!=write32||
       u->platform->ops.write_fifo!=write_fifo||
       u->platform->config.kind!=n->kind||u->platform->config.emmc_host!=n->emmc_host)return 0;
    n->update=u;return 1;
}
#endif
