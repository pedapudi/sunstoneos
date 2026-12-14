#include <sunstone_stack_callbacks.h>
#include "a733_mmc_platform.h"
#include "a733_clock_reference.h"
#include "a733_range.h"
#include "a733_storage_update.h"
/* A read-only core (SUNXI_MMC_READ_ONLY) links no storage-update service: no update
 * binding exists, and the write operation of command() is refused. */
#ifdef SUNXI_MMC_READ_ONLY
#define UPDATE_ALIVE(u) 0
#else
#define UPDATE_ALIVE(u) a733_storage_update_alive(u)
#endif
#include "sunxi_smhc.h"
#include "a733_mmc_read.h"
#define CCU UINT32_C(0x02002000)
#define PIO UINT32_C(0x02000000)
#define GIC UINT32_C(0x03400000)
#define BIT(n) (UINT32_C(1)<<(n))
/* Core steps sharing one admitted poll while a transfer advances. */
#define CORE_STEPS 8u
enum { CLOCK,RAIL,RAIL_WAIT,ADMIT,SUPPLIES,BASELINE,GIC_WAIT,PINS,PRESENCE,
       ENABLE,RESET_WAIT,RESET_RELEASE,ENTER_1V8,OPEN,IDENTIFY,READY,
       CLOSE_CLOCK,CLOSE_BANK,CLOSE_WAIT,CLOSE_PINS,CLOSE_RAIL,CLOSE_LEASE,CLOSED };
static const unsigned emmc_pins[]={0,1,5,6,8,9,10,11,13,14,15,16};
static const enum a733_rail supply[]={A733_RAIL_DCDC1,A733_RAIL_DC1SW2,A733_RAIL_CLDO5};
static const uint32_t fabric_off[]={0x500,0x580,0x588};
static const uint32_t fabric_mask[]={0x0300001f,0x8700001f,0x8700001f};
static const uint32_t parent_mhz[3][8]={
    {24,0,0,600,0,0,0,0},{24,0,800,600,480,0,0,0},{24,600,0,480,400,0,0,0}
};
static int outside(const struct a733_mmc_platform *p,const void *v,size_t n)
{
    return (!p->config.dma||a733_ranges_disjoint((const void *)p->config.dma,
        p->config.dma_slots*sizeof(*p->config.dma),v,n))&&a733_ranges_disjoint(p,sizeof(*p),v,n)&&a733_clock_storage_disjoint(p->clocks,v,n)&&
        a733_ranges_disjoint(p->pins,sizeof(*p->pins),v,n)&&a733_rail_storage_disjoint(p->rails,v,n)&&
        a733_ranges_disjoint(p->pmic,sizeof(*p->pmic),v,n)&&
        a733_gpu_resources_storage_disjoint(p->rails->binding.gpu,v,n)&&SS_STACK_CALL(a733_mmc_platform_ops.outside, p->ops.outside)(p->cookie,v,n)==1&&a733_pmic_outside(p->pmic,v,n)==1;
}
int a733_mmc_platform_scopes(const struct a733_mmc_platform_config *c,a733_clock_mask_t *out)
{
    if(!c||!out||!c->owner||!c->handoff||!c->topology||!c->deadline_us||
       c->lifetime_deadline_us<c->deadline_us||
       (c->kind!=SUNXI_MMC_SD&&c->kind!=SUNXI_MMC_EMMC)||
       (unsigned)c->emmc_host>A733_MMC_EMMC_SDC3||
       (c->kind==SUNXI_MMC_SD&&c->emmc_host!=A733_MMC_EMMC_SDC2)||
       (unsigned)c->sd_profile>SUNXI_MMC_SD_UHS_SDR104||(c->kind!=SUNXI_MMC_SD&&c->sd_profile)||
       !c->voltage_mask||(c->voltage_mask&~UINT32_C(0x00300000)))return 0;
    a733_clock_mask_t shared=A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC;
    for(unsigned i=0;i<3;++i) {
        unsigned mhz=parent_mhz[i][(c->fabric[i]>>24)&7],div=(c->fabric[i]&31)+1;
        if((c->fabric[i]&~fabric_mask[i])||(i&&!(c->fabric[i]&BIT(31)))||!mhz||
           (mhz*1000000u)%div||c->fabric_hz[i]!=mhz*1000000u/div)return 0;
        if(mhz!=24)shared|=A733_CLOCK_PERI0;
    }
    if(c->sd_profile)shared|=A733_CLOCK_PERI0;
    *out=shared;return 1;
}
static enum a733_mmc_platform_result fail_at(struct a733_mmc_platform *p,unsigned line)
{
    if(!p->fault_line)p->fault_line=(uint16_t)line;
    p->fault=1;
    if(p->held){SS_STACK_CALL(a733_mmc_platform_ops.retain, p->ops.retain)(p->cookie);p->held=0;}
    if(p->clock.id&&!p->clock_retained) {
        /* This controller's fault retains this controller's clock token, not the shared registry: the thermal service and every other
         * owner keep their tokens. The controller's pins, rail and the register lock are retained below as before. */
#ifdef A733_MMC_LOCAL_CLOCK_RETAIN
        enum a733_clock_result r=a733_clock_retain_token(p->clocks,&p->clock);   /* opt-in until the coordinator admits it to a board image */
#else
        enum a733_clock_result r=a733_clock_retain(p->clocks,&p->clock);
#endif
        if(r!=A733_CLOCK_BUSY)p->clock_retained=1;
    }
    if(p->rail.id&&!p->rail_retained) {
        enum a733_rail_result r=a733_rail_retain(p->rails,&p->rail);
        if(r!=A733_RAIL_BUSY)p->rail_retained=1;
    }
    return A733_MMC_RETAINED;
}
#define fail(p) fail_at((p),(unsigned)__LINE__)
static int timely_until(struct a733_mmc_platform *p,uint64_t deadline)
{
    uint64_t now;
    if((p->update&&!UPDATE_ALIVE(p->update))||SS_STACK_CALL(a733_mmc_platform_ops.now_us, p->ops.now_us)(p->cookie,&now)!=1||
       !a733_monotonic_advance(now,&p->last_now)){if(!p->fault_why)p->fault_why=3;return 0;}
    if(now>=p->config.lifetime_deadline_us){if(!p->fault_why)p->fault_why=2;return 0;}
    if(now>=deadline){if(!p->fault_why)p->fault_why=1;return 0;}
    return 1;
}
static int timely(struct a733_mmc_platform *p)
{return timely_until(p,p->deadline);}

/* An attempt can expire between any two platform calls. Record it as a core
 * fault while keeping its DMA buffer borrowed. Only a lower-level UHS restart
 * can reset an in-flight transfer, and it needs fresh caller time. */
static int attempt_timed_out(const struct a733_mmc_platform *p)
{
    return !p->fault && p->fault_why==1 && p->deadline<p->config.lifetime_deadline_us &&
        p->last_now<p->config.lifetime_deadline_us && p->stage==READY && !p->update &&
        p->config.sd_profile==SUNXI_MMC_SD_UHS_SDR104;
}
static int expire_attempt(struct a733_mmc_platform *p)
{
    (void)sunxi_mmc_expire_transfer(&p->core,p->last_now);
    return sunxi_mmc_recoverable(&p->core);
}
/* A core callback owns the shared register lock. It can mark the timeout,
 * and leaves ownership revalidation to the outer poll. */
static void core_failure(struct a733_mmc_platform *p)
{
    if(!attempt_timed_out(p)||!expire_attempt(p))(void)fail(p);
}

static enum a733_mmc_platform_result finish(struct a733_mmc_platform *p,enum a733_mmc_platform_result r)
{
    if(p->held){SS_STACK_CALL(a733_mmc_platform_ops.leave, p->ops.leave)(p->cookie);p->held=0;}
    atomic_store_explicit(&p->busy,0,memory_order_release);return r;
}
static int lock(struct a733_mmc_platform *p)
{
    if(!timely(p))return -1;
    int r=SS_STACK_CALL(a733_mmc_platform_ops.enter, p->ops.enter)(p->cookie,p->deadline);
    if(!r)return timely(p)?0:-1;
    if(r!=1)return -1;
    p->held=1;return timely(p)?1:-1;
}
static int rd(struct a733_mmc_platform *p,uintptr_t a,uint32_t *v)
{
    if(!timely(p))return 0;
    if(SS_STACK_CALL(a733_mmc_platform_ops.read, p->ops.read)(p->cookie,a,v)!=1){
        if(!p->refused)p->refused=a>=p->base&&a<=p->base+0x300?(uint16_t)(((a-p->base)>>2)+1):0xff;
        return 0;
    }
    return timely(p);
}
static int wr(struct a733_mmc_platform *p,uintptr_t a,uint32_t v)
{
    if(!timely(p))return 0;
    if(SS_STACK_CALL(a733_mmc_platform_ops.write, p->ops.write)(p->cookie,a,v)!=1){
        if(!p->refused)p->refused=a>=p->base&&a<=p->base+0x300?(uint16_t)(((a-p->base)>>2)+1):0xff;
        return 0;
    }
    return timely(p);
}
static int update(struct a733_mmc_platform *p,uintptr_t a,uint32_t mask,uint32_t expected,uint32_t bits)
{
    uint32_t old,got;
    if(!rd(p,a,&old)||(old&mask)!=expected)return 0;
    uint32_t v=(old&~mask)|bits;
    return v==old||(wr(p,a,v)&&rd(p,a,&got)&&got==v);
}
/* PERI0_300M is PERI0_2X/4 (ccu-sun60iw2.c pll_peri0_600m and 300m); its
 * auto gates are 0x1908 bits 11, 9, 5 and 4. 1 stable, 0 absent, -1 failure. */
static int peri300(struct a733_mmc_platform *p)
{
    uint32_t pll,gate,status,required=BIT(11)|BIT(9)|BIT(5)|BIT(4);
    if(!rd(p,CCU+0xa0,&pll)||!rd(p,CCU+0x1908,&gate)||!rd(p,CCU+0x1988,&status))return -1;
    unsigned n=((pll>>8)&255)+1,div=(((pll>>20)&7)+1)*4;
    return (pll&0xfe000002u)==0xfe000000u&&(gate&(required|(required<<16)))==(required|(required<<16))&&
        (status&(required<<16))==(required<<16)&&24u*n==300u*div;
}
static int profile(struct a733_mmc_platform *p)
{
    uint32_t osc,ref,pll,a,b,gate,status;
    if(!rd(p,UINT32_C(0x07090160),&osc)||(osc&(BIT(28)|BIT(1)))!=(BIT(28)|BIT(1))||
        !rd(p,CCU,&ref)||!a733_clock_ref24_valid(osc,ref))return 0;
    for(unsigned i=0;i<3;++i)
        if(!rd(p,CCU+fabric_off[i],&a)||(a&fabric_mask[i])!=p->config.fabric[i])return 0;
    if(!rd(p,CCU+0x5c0,&a)||(a&(BIT(29)|BIT(24)))!=BIT(24)||
        !rd(p,CCU+0x5e0,&a)||!(a&BIT(30))||
        !rd(p,CCU+0x59c,&a)||(a&0x30001u)!=0x30001u)return 0;
    if(!(p->shared&A733_CLOCK_PERI0))return 1;
    if(!rd(p,CCU+0xa0,&pll)||(pll&0xfe000000u)!=0xfe000000u||(pll&BIT(1))||
        !rd(p,CCU+0xa8,&a)||(a&BIT(31))||!rd(p,CCU+0xac,&b)||(b&BIT(27))||
        !rd(p,CCU+0x1908,&gate)||!rd(p,CCU+0x1988,&status))return 0;
    unsigned n=((pll>>8)&255)+1;if(n<53||n>105)return 0;
    if(p->config.sd_profile){
        uint32_t required=(BIT(11)|BIT(2)|BIT(1));
        unsigned n=((pll>>8)&255)+1,div=(((pll>>20)&7)+1)*3;
        if((gate&(required|(required<<16)))!=(required|(required<<16))||
           (status&(required<<16))!=(required<<16)||24u*n!=400u*div)return 0;
    }
    if(((p->running_module>>24)&7)==2&&peri300(p)!=1)return 0;
    for(unsigned i=0;i<3;++i) {
        unsigned mhz=parent_mhz[i][(p->config.fabric[i]>>24)&7],div,branches;
        switch(mhz) {
        case 24:continue;
        case 600:div=(((pll>>20)&7)+1)*2;branches=BIT(11)|BIT(9);break;
        case 400:div=(((pll>>20)&7)+1)*3;branches=BIT(11)|BIT(2)|BIT(1);break;
        case 800:div=((pll>>16)&7)+1;branches=BIT(10);break;
        case 480:div=((pll>>2)&7)+1;branches=BIT(8)|BIT(7);break;
        default:return 0;
        }
        uint32_t enabled=branches<<16,required=branches|enabled;
        if((gate&required)!=required||(status&enabled)!=enabled||24u*n!=mhz*div)return 0;
    }
    return 1;
}
static int voltage(struct a733_mmc_platform *p,unsigned initial)
{
    uint32_t mode,value,select;
    unsigned shift=p->config.kind==SUNXI_MMC_SD?10:4;
    if(!rd(p,PIO+0x40,&mode)||!rd(p,PIO+0x48,&value))return 0;
    if(initial&&!p->bank_seen&&p->config.kind==SUNXI_MMC_SD) {
        uint32_t raw_select;
        if(!rd(p,PIO+0x70,&raw_select))return 0;
        p->bank_raw[0]=mode;p->bank_raw[1]=value;p->bank_raw[2]=raw_select;p->bank_seen=1;
    }
    mode=(mode>>shift)&3;value=(value>>shift)&3;
    if(initial&&p->config.kind==SUNXI_MMC_SD&&p->config.pf_switchable&&p->config.sd_profile==SUNXI_MMC_SD_UHS_SDR104&&
       !p->signal&&!(p->pf_found&4)&&(mode==0||mode==2)&&value==2) {
        /* A switchable bank found with its withstand mode fixed at 3.3 V: adaptive mode, as boot0 leaves it and as the board kernel's
         * automatic PF switch assumes (docs/sd-card.md, the PF bank's withstand mode), read back; close restores the field found. */
        if(!update(p,PIO+0x40,3u<<shift,mode<<shift,1u<<shift))return 0;
        p->pf_found=(uint8_t)(4u|mode);mode=1;
    }
    if(p->config.kind==SUNXI_MMC_SD) {
        /* Manual 18.14.6.2-3: PF value 2 is 3.3 V and 3 is 1.8 V; selector bit
         * 0 chooses 3.3 V. Only the UHS-I switch clears it, once. */
        if(mode>2||!rd(p,PIO+0x70,&select))return 0;
        if(p->signal==3){if(!(select&1)||value<2)return 0;}          /* the restore is written: 1.8 V until the bank reports 3.3 V */
        else if(!p->signal?(value!=2||!(select&1)):((select&1)||value<2||(p->signal==2&&value!=3)))return 0;
    } else if(mode!=3||value!=0)return 0; /* PC status uses a different encoding. */
    if(initial)p->voltage_mode=mode;
    return mode==p->voltage_mode;
}
static uint32_t irq_bit(const struct a733_mmc_platform *p)
{return A733_MMC_GIC_BIT(a733_mmc_slot(p->config.kind,p->config.emmc_host));}
static int masked_pending(struct a733_mmc_platform *p,int tolerate_pending)
{
    uint32_t v,mask=irq_bit(p);
    if(!rd(p,GIC,&v))return -1;
    if(v&BIT(31))return 0;
    if(!rd(p,GIC+0x118,&v))return -1;
    if(v&mask)return 0;
    if(!rd(p,GIC+0x318,&v))return -1;
    if(v&mask)return 0;
    if(!rd(p,GIC+0x218,&v))return -1;
    return (v&mask)&&!tolerate_pending?-1:1; /* After the controller's reset a pending interrupt is unexplained. */
}
static int masked(struct a733_mmc_platform *p){return masked_pending(p,0);}
/* The controller's interrupt as the running checks want it: masked, or, once the owner completes by interrupt, enabled with the
 * distributor settled. */
static int gic_ok(struct a733_mmc_platform *p)
{
    /* A level interrupt stays pending in the distributor while the controller's status asserts it. After a fault in interrupt mode the owner has masked the line, but
     * the status that raised it is cleared only by the restart's own reset (restart_step), which runs after this check: until that reset has run the pending bit is
     * the fault's, not an unexplained inheritance. The third write session's restart failed here, before its first controller access. */
    if(!p->irq_mode)return masked_pending(p,p->core.restart!=0);
    uint32_t v;
    return rd(p,GIC,&v)&&!(v&BIT(31))?1:-1;
}
static int live_until(struct a733_mmc_platform *p,uint64_t deadline)
{
    enum a733_clock_result c=a733_clock_token_status(p->clocks,&p->clock);
    if(c==A733_CLOCK_BUSY)return 0;
    if(c!=A733_CLOCK_OK)return -1;
    if(p->rail.id) {
        enum a733_rail_result r=a733_rail_status(p->rails,&p->rail);
        if(r==A733_RAIL_BUSY||r==A733_RAIL_PENDING)return 0;
        if(r!=A733_RAIL_READY)return -1;
    }
    enum a733_pmic_status s=a733_pmic_live(p->pmic,&p->power);
    if(s==A733_PMIC_PENDING||s==A733_PMIC_BUSY)return 0;
    if(s!=A733_PMIC_READY)return -1;
    if(p->pin.id) {
        int held=0;
        enum a733_pins_result r=a733_pins_held_banked(p->pins,&p->pin,&held,deadline);
        if(r==A733_PINS_BUSY)return 0;
        if(r!=A733_PINS_OK||!held)return -1;
    }
    return timely_until(p,deadline)?1:-1;
}
static int live(struct a733_mmc_platform *p)
{return live_until(p,p->deadline);}
static enum a733_mmc_platform_result attempt_failure(struct a733_mmc_platform *p)
{
    if(!attempt_timed_out(p))return fail(p);
    /* Pin admission takes the same register lock as the core. Check all
     * providers under the caller lifetime before offering a restart.
     * The expired attempt remains closed to hardware access. */
    if(p->held){SS_STACK_CALL(a733_mmc_platform_ops.leave, p->ops.leave)(p->cookie);p->held=0;}
    int r=live_until(p,p->config.lifetime_deadline_us);
    if(!r)return A733_MMC_BUSY;
    return r>0&&expire_attempt(p)?A733_MMC_ERROR:fail(p);
}
static int presence(struct a733_mmc_platform *p)
{
    uint32_t v=0;unsigned sd=p->config.kind==SUNXI_MMC_SD;
    enum a733_pins_result r=a733_pins_read_inputs_banked(p->pins,&p->pin,
        sd?A733_PIN_F:A733_PIN_C,sd?BIT(6):BIT(1),&v,p->deadline);
    if(r==A733_PINS_BUSY)return 0;
    if(r!=A733_PINS_OK||(sd?v!=0:v!=BIT(1)))return -1;
    return timely(p)?1:-1;
}
static int supply_poll(struct a733_mmc_platform *p)
{
    if(p->rail_index==3)return 1;
    enum a733_rail rail=supply[p->rail_index];
    enum a733_pmic_status s;
    if(!p->request.id) {
        s=a733_pmic_submit(p->pmic,p->config.owner,&p->rail,rail,p->deadline,&p->request);
        if(s==A733_PMIC_BUSY)return 0;
        return s==A733_PMIC_PENDING&&p->request.id?0:-1;
    }
    struct a733_pmic_snapshot *v=&p->snapshots[p->rail_index];
    s=a733_pmic_result(p->pmic,&p->request,v);
    if(s==A733_PMIC_BUSY||s==A733_PMIC_PENDING)return 0;
    if(s!=A733_PMIC_COMPLETE||v->rail!=rail||v->page_before||v->page_after||
       v->chip!=3||v->revision||v->enabled!=1||v->decoded!=1||
       v->programmed_uv!=(rail==A733_RAIL_CLDO5?1800000u:3300000u))return -1;
    s=a733_pmic_reap(p->pmic,&p->request);
    if(s==A733_PMIC_BUSY)return 0;
    if(s!=A733_PMIC_COMPLETE)return -1;
    p->request=(struct a733_pmic_request){0};++p->rail_index;return p->rail_index==3?1:0;
}
/* Core callbacks execute only within one admitted, mutex-held poll. Pin and
 * shared-manager methods are never called recursively through these callbacks. */
static int core_guard(struct a733_mmc_platform *p)
{return p->core_call&&p->held&&!p->fault&&!atomic_load_explicit(&p->clocks->failed,memory_order_acquire)&&(!p->update||UPDATE_ALIVE(p->update))&&SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)==1&&timely(p);}
static int core_read(void *v,uint32_t off,uint32_t *out)
{struct a733_mmc_platform *p=v;int ok=core_guard(p)&&rd(p,p->base+off,out);if(!ok)core_failure(p);return ok;}
/* The IDMAC registers take only the values of a DMA read, and only with a
 * descriptor area: list base the area, interrupts off, IDMAC off, reset or on
 * (0x82). Before a data command with DMA enabled the platform refuses the
 * write direction and walks the chain the core built: every buffer inside the
 * read's borrowed buffer, the sizes summing to the byte count, the last
 * descriptor pointing at the zeroed spare slot. So IDMAC writes nowhere else. */
static int dma_chain(struct a733_mmc_platform *p,uint32_t command)
{
    uint32_t g,dlba,count;
    if(!rd(p,p->base+SUNXI_SMHC_GCTRL,&g))return 0;
    if(!(g&SUNXI_SMHC_GCTRL_DMA_ENABLE))return 1;
    /* A read-direction command needs a read in progress and a write-direction one the bounded DMA write (sunxi_mmc_write_dma) the core
     * has authenticated; its source is the borrowed buffer, and the chain is checked the same way. The first board write was refused here. */
#ifdef SUNXI_MMC_READ_ONLY
    const int write_in_progress=0;
#else
    const int write_in_progress=p->core.dma_write!=0;
#endif
    if(!p->config.dma||((command&SUNXI_SMHC_CMD_WRITE)!=0)!=write_in_progress||!p->core.borrowed||
       !rd(p,p->base+SUNXI_SMHC_DLBA,&dlba)||dlba!=(uint32_t)((uintptr_t)p->config.dma>>2)||
       !rd(p,p->base+SUNXI_SMHC_BCNT,&count))return 0;
    uint32_t segment=write_in_progress&&p->config.write_dma_segment?p->config.write_dma_segment:SUNXI_MMC_DMA_SEGMENT;
    return a733_mmc_dma_chain_segment(p->config.dma,p->config.dma_slots,p->core.borrowed,p->core.borrowed_bytes,count,segment);
}
static int core_write(void *v,uint32_t off,uint32_t value)
{
    struct a733_mmc_platform *p=v;
    int ok=core_guard(p)&&a733_mmc_dma_value((uintptr_t)p->config.dma,off,value)&&
        (off!=SUNXI_SMHC_CMD||!(value&SUNXI_SMHC_CMD_DATA)||dma_chain(p,value))&&wr(p,p->base+off,value);
    if(!ok)core_failure(p);return ok;
}
static int core_dma_sync(void *v,uint8_t *buffer,size_t bytes,unsigned phase)
{
    struct a733_mmc_platform *p=v;
    int ok=core_guard(p)&&p->config.dma&&buffer==p->core.borrowed&&bytes==p->core.borrowed_bytes&&
        (phase==SUNXI_MMC_DMA_BEFORE||phase==SUNXI_MMC_DMA_AFTER)&&
        SS_STACK_CALL(a733_mmc_platform_ops.dma_sync, p->ops.dma_sync)(p->cookie,buffer,bytes,phase)==1&&timely(p);
    if(!ok)core_failure(p);return ok;
}
static int core_barrier(void *v)
{struct a733_mmc_platform *p=v;int ok=core_guard(p)&&SS_STACK_CALL(a733_mmc_platform_ops.barrier, p->ops.barrier)(p->cookie)==1&&timely(p);if(!ok)core_failure(p);return ok;}
static int core_read_fifo(void *v,uint32_t *words,unsigned n)
{
    struct a733_mmc_platform *p=v;
    int ok=core_guard(p)&&n&&n<=SUNXI_MMC_FIFO_WORDS&&
        SS_STACK_CALL(a733_mmc_platform_ops.read_fifo, p->ops.read_fifo)(p->cookie,p->base+SUNXI_SMHC_FIFO,words,n)==1&&timely(p);
    if(!ok)core_failure(p);return ok;
}
static int core_write_fifo(void *v,const uint32_t *words,unsigned n)
{
    struct a733_mmc_platform *p=v;
    int ok=core_guard(p)&&n&&n<=SUNXI_MMC_FIFO_WORDS&&
        SS_STACK_CALL(a733_mmc_platform_ops.write_fifo, p->ops.write_fifo)(p->cookie,p->base+SUNXI_SMHC_FIFO,words,n)==1&&timely(p);
    if(!ok)core_failure(p);return ok;
}
static int core_now(void *v,uint64_t *out)
{struct a733_mmc_platform *p=v;if(!core_guard(p)){core_failure(p);return 0;}*out=p->last_now;return 1;}
static int core_retained(void *v,uintptr_t token)
{
    struct a733_mmc_platform *p=v;
    if(token!=(uintptr_t)p)return 0;
    if(core_guard(p))return 1;
    core_failure(p);
    return 0;
}
static int core_admit(void *v,uintptr_t token,enum sunxi_mmc_kind kind,uint32_t hz)
{struct a733_mmc_platform *p=v;return kind==p->config.kind&&hz==800000&&core_retained(v,token);}
/* The qualified SDR104 point uses PERI0_300M/1 for 150 MHz at the card.
 * The 200 MHz trial uses PERI0_400M/1 (A733 Datasheet V0.93 Table 5-16,
 * User Manual V1.00 section 4.1.6.128). The core stops the card clock before
 * each change, and profile() verifies the parent. */
static int core_sd_module(void *v,uintptr_t token,unsigned divisor)
{
    struct a733_mmc_platform *p=v;uint32_t ctrl,command,status,next=0;
    if(token!=(uintptr_t)p||p->config.kind!=SUNXI_MMC_SD||!p->config.sd_profile||
       !a733_mmc_module_setting(p->config.sd_profile,divisor,&next)||(((next>>24)&7)==2&&peri300(p)!=1)||
       (divisor==SUNXI_MMC_DIVISOR_SDR104_200&&(p->signal!=2||!p->core.card.signal_1v8||p->core.card.timing!=3))||
       !core_guard(p)||!profile(p)||!voltage(p,0)||masked(p)!=1||
       atomic_load_explicit(&p->clocks->failed,memory_order_acquire)||p->pins->failed||
       !rd(p,p->base+4,&ctrl)||ctrl||!rd(p,p->base+0x18,&command)||(command&BIT(31))||
       !rd(p,p->base+0x3c,&status)||(status&((1u<<10)|(1u<<9)|(15u<<4)))){fail(p);return 0;}
    /* No parent or shared gate write. The selected module is gated while its
     * source/divider changes, and every successful readback becomes live state. */
    uint32_t old=p->running_module;
    if(!update(p,p->module,0x87001f1f,old,old&~BIT(31))||
       !core_guard(p)||!update(p,p->module,0x87001f1f,old&~BIT(31),next&~BIT(31))||
       !core_guard(p)||!update(p,p->module,0x87001f1f,next&~BIT(31),next)||
       !core_guard(p)||!profile(p)||!voltage(p,0)||
       atomic_load_explicit(&p->clocks->failed,memory_order_acquire)){fail(p);return 0;}
    p->running_module=next;return 1;
}
/* UHS-I only. QUERY reports the 1.8 V switch only in the adaptive PF mode that
 * the board kernel's A733 path relies on (pinctrl-sunxi.c
 * sunxi_power_auto_switch_pf writes only GPIO_POW_VAL_SET_CTL), with CLDO5
 * programmed to 1.8 V for VCC18-PF. SET clears that selector once, with the
 * card clock stopped; POLL reads GPIO_POW_VAL until PF reports 1.8 V. */
static int core_sd_signal(void *v,uintptr_t token,unsigned operation,unsigned *state)
{
    struct a733_mmc_platform *p=v;uint32_t ctrl,value,select;
    if(token!=(uintptr_t)p||p->config.kind!=SUNXI_MMC_SD||p->config.sd_profile!=SUNXI_MMC_SD_UHS_SDR104||
       !state||!core_guard(p)||!profile(p)||!voltage(p,0))goto fault;
    if(operation==SUNXI_MMC_SIGNAL_QUERY) {
        int fast=peri300(p);
        if(fast<0||!core_guard(p))goto fault;
        *state=(!p->signal&&p->voltage_mode==1&&p->snapshots[2].programmed_uv==1800000u?SUNXI_MMC_SIGNAL_1V8:0u)|
            (fast?SUNXI_MMC_SIGNAL_300M:0u);
        if (fast && SUNSTONE_A733_OS_SD_SDR104_200) *state |= SUNXI_MMC_SIGNAL_SDR104_200;
        return 1;
    }
    if(operation==SUNXI_MMC_SIGNAL_SET) {
        if(p->signal||p->voltage_mode!=1||!rd(p,p->base+4,&ctrl)||ctrl||masked(p)!=1||
           !update(p,PIO+0x70,1,1,0))goto fault;
        p->signal=1;*state=0;
        if(!core_guard(p)||!voltage(p,0))goto fault;
        return 1;
    }
    if(operation==SUNXI_MMC_SIGNAL_POLL) {
        if(!p->signal||!rd(p,PIO+0x48,&value)||!rd(p,PIO+0x70,&select)||(select&1))goto fault;
        value=(value>>10)&3;if(value==3)p->signal=2;
        *state=value==3;
        if(!core_guard(p)||!voltage(p,0))goto fault;
        return 1;
    }
fault:fail(p);return 0;
}
#define INIT_REFUSAL(reason) (((uint64_t)(reason) << 32) | __LINE__)
uint64_t a733_mmc_platform_init_report(struct a733_mmc_platform *p,const struct a733_mmc_platform_config *c,
    const struct a733_mmc_platform_ops *o,void *cookie,struct a733_clock_leases *clocks,
    struct a733_pins *pins,struct a733_rail_leases *rails,struct a733_pmic *pmic)
{
    a733_clock_mask_t shared;
    if(!p||p->initialized||!a733_mmc_platform_scopes(c,&shared))return INIT_REFUSAL(A733_MMC_INIT_ARGUMENT);
    if(!o||!o->now_us||!o->current||
       !o->admit||!o->enter||!o->leave||!o->retain||!o->read||!o->write||!o->barrier||!o->outside||
       !o->read_fifo||!o->write_fifo)return INIT_REFUSAL(A733_MMC_INIT_OPS);
    if(!clocks||!clocks->initialized||!pins||!pins->initialized||!rails||rails->self!=rails||
       rails->binding.clocks!=clocks||!rails->binding.gpu||!pmic||pmic->clocks!=clocks||
       pmic->rails!=rails||pmic->pins!=pins)return INIT_REFUSAL(A733_MMC_INIT_PROVIDERS);
    if(a733_pmic_outside(pmic,p,sizeof(*p))!=1||!a733_ranges_disjoint(p,sizeof(*p),c,sizeof(*c))||
       !a733_ranges_disjoint(p,sizeof(*p),o,sizeof(*o))||!a733_clock_storage_disjoint(clocks,p,sizeof(*p))||
       !a733_ranges_disjoint(p,sizeof(*p),pins,sizeof(*pins))||!a733_rail_storage_disjoint(rails,p,sizeof(*p))||
       !a733_ranges_disjoint(p,sizeof(*p),pmic,sizeof(*pmic))||
       !a733_gpu_resources_storage_disjoint(rails->binding.gpu,p,sizeof(*p))||SS_STACK_CALL(a733_mmc_platform_ops.outside, o->outside)(cookie,p,sizeof(*p))!=1)
        return INIT_REFUSAL(A733_MMC_INIT_ALIAS);
    if(c->dma) {
        uintptr_t a=(uintptr_t)c->dma;
        if(!o->dma_sync||!sunxi_mmc_dma_span(a,c->dma_slots))return INIT_REFUSAL(A733_MMC_INIT_DMA_ADDRESS);
        size_t n=c->dma_slots*sizeof(*c->dma);
        if(!a733_ranges_disjoint((const void *)a,n,(const void *)(uintptr_t)UINT32_C(0x42000000),0x4000)||
           !a733_ranges_disjoint(p,sizeof(*p),(const void *)a,n)||
           !a733_clock_storage_disjoint(clocks,(const void *)a,n)||
           !a733_ranges_disjoint(pins,sizeof(*pins),(const void *)a,n)||
           !a733_rail_storage_disjoint(rails,(const void *)a,n)||
           !a733_ranges_disjoint(pmic,sizeof(*pmic),(const void *)a,n)||
           !a733_gpu_resources_storage_disjoint(rails->binding.gpu,(const void *)a,n)||
           a733_pmic_outside(pmic,(const void *)a,n)!=1||SS_STACK_CALL(a733_mmc_platform_ops.outside, o->outside)(cookie,(const void *)a,n)!=1)
            return INIT_REFUSAL(A733_MMC_INIT_DMA_ALIAS);
    }else if(c->dma_slots)return INIT_REFUSAL(A733_MMC_INIT_DMA_ADDRESS);
    unsigned sd=c->kind==SUNXI_MMC_SD,count=sd?7:12,bank=sd?A733_PIN_F:A733_PIN_C;
    /* SD0's pins are taken from whatever the ROM, boot0 or the runner left in them: the pin manager replaces a state no
     * lease holds (drivers/pinctrl/a733_pins.c), so the found route is not classified. */
    for(unsigned i=0;i<count;++i) {
        unsigned pin=sd?i:emmc_pins[i],fn=sd?((c->sd_profile?pin<6:pin>=1&&pin<=3)?2:0):((pin==5||pin==6||pin==10)?3+(unsigned)c->emmc_host:0);
        if(!sd&&((c->expected[i].function!=0&&c->expected[i].function!=15)||
           !a733_pin_config_valid_banked(bank,pin,c->expected[i])))return INIT_REFUSAL(A733_MMC_INIT_EXPECTED_PIN|(pin<<8));
        if(c->desired[i].function!=fn||!a733_pin_config_valid_banked(bank,pin,c->desired[i]))
            return INIT_REFUSAL(A733_MMC_INIT_DESIRED_PIN|(pin<<8));
        if((sd&&pin!=2)||(!sd&&pin!=0&&pin!=5))if(c->desired[i].pull!=1)return INIT_REFUSAL(A733_MMC_INIT_PULL|(pin<<8));
    }
    struct a733_pmic_lifetime identity;
    enum a733_pmic_status status=a733_pmic_identity(pmic,&identity);
    if(status!=A733_PMIC_READY)return INIT_REFUSAL(A733_MMC_INIT_IDENTITY|((unsigned)status<<8));
    unsigned slot=a733_mmc_slot(c->kind,c->emmc_host);
    *p=(struct a733_mmc_platform){.config=*c,.ops=*o,.cookie=cookie,.clocks=clocks,.pins=pins,
        .rails=rails,.pmic=pmic,.power=identity,.shared=shared,.deadline=c->deadline_us,
        .base=A733_MMC_BASE(slot),.module=A733_MMC_MODULE(slot),.bus=A733_MMC_BUS(slot),.running_module=0x8000001d};
    struct sunxi_mmc_config cfg={{
        SS_STACK_BIND(sunxi_mmc_ops.read32, core_read), SS_STACK_BIND(sunxi_mmc_ops.write32, core_write),
        SS_STACK_BIND(sunxi_mmc_ops.barrier, core_barrier), SS_STACK_BIND(sunxi_mmc_ops.now_us, core_now),
        SS_STACK_BIND(sunxi_mmc_ops.admit, core_admit), SS_STACK_BIND(sunxi_mmc_ops.retained, core_retained),
        SS_STACK_BIND(sunxi_mmc_ops.sd_module, core_sd_module), SS_STACK_BIND(sunxi_mmc_ops.read_fifo, core_read_fifo),
        SS_STACK_BIND(sunxi_mmc_ops.write_fifo, core_write_fifo),
        c->sd_profile==SUNXI_MMC_SD_UHS_SDR104?SS_STACK_BIND(sunxi_mmc_ops.sd_signal, core_sd_signal):NULL,
        c->dma?SS_STACK_BIND(sunxi_mmc_ops.dma_sync, core_dma_sync):NULL},
        p,(uintptr_t)p,c->kind,800000,c->voltage_mask,c->sd_profile,c->dma,c->dma_slots,
#ifndef SUNXI_MMC_READ_ONLY
        p->update_snapshot,sizeof p->update_snapshot,
#else
        NULL,0,
#endif
        c->write_dma_segment
    };
    if(!sunxi_mmc_init(&p->core,&cfg))return INIT_REFUSAL(A733_MMC_INIT_CORE);
    if(c->observe_s18&&!sunxi_mmc_observe_s18(&p->core))return INIT_REFUSAL(A733_MMC_INIT_PROFILE);
    if(c->sdr25_only&&!sunxi_mmc_sdr25_only(&p->core))return INIT_REFUSAL(A733_MMC_INIT_PROFILE);
    if(c->start_1v8&&!sunxi_mmc_reenter(&p->core))return INIT_REFUSAL(A733_MMC_INIT_PROFILE);
    atomic_init(&p->busy,0);p->initialized=1;return 0;
}
#undef INIT_REFUSAL
unsigned a733_mmc_platform_init_reason(struct a733_mmc_platform *p,const struct a733_mmc_platform_config *c,
    const struct a733_mmc_platform_ops *o,void *cookie,struct a733_clock_leases *clocks,
    struct a733_pins *pins,struct a733_rail_leases *rails,struct a733_pmic *pmic)
{
    return (unsigned)(a733_mmc_platform_init_report(p,c,o,cookie,clocks,pins,rails,pmic)>>32);
}
unsigned a733_mmc_platform_init_detail(struct a733_mmc_platform *p,const struct a733_mmc_platform_config *c,
    const struct a733_mmc_platform_ops *o,void *cookie,struct a733_clock_leases *clocks,
    struct a733_pins *pins,struct a733_rail_leases *rails,struct a733_pmic *pmic)
{
    return (unsigned)a733_mmc_platform_init_report(p,c,o,cookie,clocks,pins,rails,pmic);
}
int a733_mmc_platform_init(struct a733_mmc_platform *p,const struct a733_mmc_platform_config *c,
    const struct a733_mmc_platform_ops *o,void *cookie,struct a733_clock_leases *clocks,
    struct a733_pins *pins,struct a733_rail_leases *rails,struct a733_pmic *pmic)
{
    return a733_mmc_platform_init_report(p,c,o,cookie,clocks,pins,rails,pmic)==0;
}
static enum a733_mmc_platform_result metadata(struct a733_mmc_platform *p)
{
    if(p->stage==CLOCK) {
        enum a733_clock_result r=a733_clock_acquire(p->clocks,p->config.owner,p->shared,
            p->config.kind==SUNXI_MMC_SD?A733_CLOCK_SDC0:(A733_CLOCK_SDC2|A733_CLOCK_SDC3),p->deadline,&p->clock);
        if(r==A733_CLOCK_BUSY)return A733_MMC_BUSY;
        if(r!=A733_CLOCK_OK||!timely(p))return fail(p);
        p->stage=RAIL;return A733_MMC_PENDING;
    }
    if(p->stage==RAIL) {
        a733_rail_mask_t mask=A733_RAIL_BIT(A733_RAIL_DCDC1)|A733_RAIL_BIT(A733_RAIL_DC1SW2)|A733_RAIL_BIT(A733_RAIL_CLDO5);
        enum a733_rail_result r=a733_rail_acquire(p->rails,p->config.owner,mask,0,p->deadline,&p->rail);
        if(r==A733_RAIL_BUSY)return A733_MMC_BUSY;
        if(r!=A733_RAIL_PENDING||!p->rail.id||!timely(p))return fail(p);
        p->stage=RAIL_WAIT;return A733_MMC_PENDING;
    }
    if(p->stage==RAIL_WAIT) {
        enum a733_rail_result r=a733_rail_poll(p->rails,&p->rail);
        if(!timely(p))return fail(p);
        if(r==A733_RAIL_BUSY)return A733_MMC_BUSY;
        if(r==A733_RAIL_PENDING)return A733_MMC_PENDING;
        if(r!=A733_RAIL_READY)return fail(p);
        p->stage=ADMIT;return A733_MMC_PENDING;
    }
    if(p->stage==ADMIT) {
        int r=SS_STACK_CALL(a733_mmc_platform_ops.admit, p->ops.admit)(p->cookie,&p->config,&p->clock);
        if((r!=0&&r!=1)||!timely(p))return fail(p);
        if(r==1)p->stage=SUPPLIES;
        return A733_MMC_PENDING;
    }
    if(p->stage==SUPPLIES) {
        int r=supply_poll(p);
        if(r<0||!timely(p))return fail(p);
        if(r==1)p->stage=BASELINE;
        return A733_MMC_PENDING;
    }
    if(p->stage==PINS) {
        unsigned sd=p->config.kind==SUNXI_MMC_SD,count=sd?7:12;
        struct a733_pin_request_banked requests[12];
        for(unsigned i=0;i<count;++i)requests[i]=(struct a733_pin_request_banked){
            sd?A733_PIN_F:A733_PIN_C,sd?i:emmc_pins[i],p->config.expected[i],p->config.desired[i],0,0,0};
        enum a733_pins_result r=a733_pins_acquire_banked(p->pins,p->config.owner,requests,count,&p->pin,p->deadline);
        if(!timely(p))return fail(p);
        if(r==A733_PINS_BUSY||r==A733_PINS_CONFLICT)return A733_MMC_BUSY;
        if(r!=A733_PINS_OK)return fail(p);
        p->stage=PRESENCE;return A733_MMC_PENDING;
    }
    if(p->stage==PRESENCE) {
        int r=presence(p);
        if(r<0)return fail(p);
        if(!r)return A733_MMC_BUSY;
        p->stage=ENABLE;return A733_MMC_PENDING;
    }
    return fail(p);
}
static int running(struct a733_mmc_platform *p)
{
    uint32_t module,bus,ndma;
    if(p->pins->failed||!profile(p)||!voltage(p,0)||gic_ok(p)!=1||
       !rd(p,p->module,&module)||(module&0x87001f1fu)!=p->running_module||
       !rd(p,p->bus,&bus)||(bus&0x10001u)!=0x10001u)return 0;
    return p->config.kind!=SUNXI_MMC_EMMC||p->config.emmc_host!=A733_MMC_EMMC_SDC3||
        (rd(p,p->base+0x7c,&ndma)&&!(ndma&3));
}
static enum a733_mmc_platform_result registers(struct a733_mmc_platform *p)
{
    int r=lock(p);if(r<0)return fail(p);if(!r)return A733_MMC_BUSY;
    if((p->pin.id&&p->pins->failed)||!profile(p)||!voltage(p,p->stage==BASELINE))return fail(p);
    int ok=1;
    if(p->stage==BASELINE) {
        /* Whatever an earlier stage left: ENABLE gates the module clock, then puts the controller through its reset
         * from the bus state found here. The interrupt is disabled and its pending and active states cleared at the
         * distributor (GICD_ICENABLER, ICPENDR, ICACTIVER), so nothing left from before reaches the owner. */
        /* A module clock left running is gated first, before the pins change under a clocked controller (which could
         * put a partial command on the card's lines); the close then restores the gated identification setting. */
        ok=rd(p,p->module,&p->initial_module)&&
            (!(p->initial_module&BIT(31))||
             (update(p,p->module,0x87001f1f,p->initial_module&0x87001f1f,29)&&rd(p,p->module,&p->initial_module)))&&
            rd(p,p->bus,&p->initial_bus)&&
            wr(p,GIC+0x198,irq_bit(p))&&wr(p,GIC+0x298,irq_bit(p))&&wr(p,GIC+0x398,irq_bit(p));
        if(ok)p->stage=GIC_WAIT;
    } else if(p->stage==GIC_WAIT) {
        /* Until ENABLE's reset a controller left asserting its level interrupt makes it pending again. */
        r=masked_pending(p,1);ok=r>=0;if(r==1)p->stage=PINS;
    } else if(p->stage==ENABLE) {
        ok=masked_pending(p,1)==1&&update(p,p->module,0x87001f1f,p->initial_module&0x87001f1f,29)&&
            update(p,p->bus,0x10001,p->initial_bus&0x10001,1)&&update(p,p->module,0x87001f1f,29,0x8000001d);
        if(ok){p->reset_since=p->last_now;p->stage=RESET_WAIT;}
    } else if(p->stage==RESET_WAIT) {
        uint32_t v;ok=rd(p,p->bus,&v)&&(v&0x10001u)==1;
        /* The controller is in reset and its interrupt line low: clear what it left pending. */
        if(ok&&p->last_now-p->reset_since>10){ok=wr(p,GIC+0x298,irq_bit(p));p->stage=RESET_RELEASE;}
    } else if(p->stage==RESET_RELEASE) {
        ok=masked(p)==1&&update(p,p->bus,0x10001,1,0x10001);
        if(ok)p->stage=p->config.start_1v8?ENTER_1V8:OPEN;
    } else if(p->stage==ENTER_1V8) {
        /* The card already signals 1.8 V: write the selector once with the card clock stopped, wait for the bank to report 1.8 V
         * (as the core's own switch does, within 10 ms), then keep the clock stopped 10 ms before the core opens. */
        uint32_t ctrl,value;
        if(!p->signal) {
            unsigned profile=p->config.sd_profile==SUNXI_MMC_SD_UHS_SDR104,mode=p->voltage_mode==1,supply=p->snapshots[2].programmed_uv==1800000u;
            unsigned stopped=rd(p,p->base+4,&ctrl)&&!ctrl;
            p->enter_obs=(uint8_t)(profile|mode<<1|supply<<2|stopped<<3);
            ok=profile&&mode&&supply&&stopped&&masked(p)==1&&update(p,PIO+0x70,1,1,0);
            if(ok){p->signal=1;p->signal_since=p->last_now;p->enter_obs|=1u<<4;}
        } else if(p->signal==1) {
            ok=rd(p,PIO+0x48,&value);
            if(ok&&((value>>10)&3)==3){p->signal=2;p->signal_since=p->last_now;p->enter_obs|=1u<<5;}
            else if(ok&&p->last_now-p->signal_since>=10000){ok=0;p->enter_obs|=1u<<6;}
        } else if(p->last_now-p->signal_since>=10000)p->stage=OPEN;
        if(ok&&!voltage(p,0)){ok=0;p->enter_obs|=1u<<7;}
    } else ok=0;
    return ok&&timely(p)?A733_MMC_PENDING:fail(p);
}
static enum a733_mmc_platform_result controller(struct a733_mmc_platform *p)
{
    int r=presence(p);if(r<0)return attempt_failure(p);if(!r)return A733_MMC_BUSY;
    r=lock(p);if(r<0)return attempt_failure(p);if(!r)return A733_MMC_BUSY;
    if(!running(p))return attempt_failure(p);
    p->core_call=1;
    if(p->stage==OPEN) {
        if(!sunxi_mmc_open(&p->core,p->deadline)){p->core_call=0;return fail(p);}
        p->stage=IDENTIFY;
    } else for(unsigned i=0;i<CORE_STEPS;++i) {
        /* The clock, voltage and interrupt checks above cover a few further
         * core steps only while a transfer advances without a timed wait. Each
         * step still checks owner, shared-clock failure, service and deadline. */
        sunxi_mmc_poll(&p->core);
#ifdef SUNXI_MMC_READ_ONLY
        /* The read-only owner blocks on this hint before another status pass. */
        if(sunxi_mmc_wait_hint(&p->core,NULL)!=SUNXI_MMC_WAIT_NONE)break;
#endif
        if(p->fault||(p->core.state!=SUNXI_MMC_READING&&p->core.state!=SUNXI_MMC_WRITING&&
           !(p->core.state==SUNXI_MMC_IDENTIFY&&p->core.tuning))||p->core.last_us<p->core.retry_us)break;
    }
    p->core_call=0;
    if(!p->fault && p->stage==READY && !p->update && sunxi_mmc_recoverable(&p->core)) {
        if(timely(p))return A733_MMC_ERROR;
        return attempt_failure(p);
    }
    if(p->fault||p->core.state==SUNXI_MMC_FAULT||!timely(p))return attempt_failure(p);
    if(p->core.state==SUNXI_MMC_READY){p->stage=READY;return A733_MMC_READY;}
    if(p->core.state==SUNXI_MMC_DONE)return A733_MMC_COMPLETE;
    return A733_MMC_PENDING;
}
static int enter_api(struct a733_mmc_platform *p)
{
    unsigned zero=0;
    return p&&p->initialized&&atomic_compare_exchange_strong_explicit(&p->busy,&zero,1,memory_order_acquire,memory_order_relaxed);
}
static enum a733_mmc_platform_result poll_owned(struct a733_mmc_platform *p,struct a733_storage_update *owner)
{
    if(!p||!p->initialized||p->update!=owner)return A733_MMC_INVALID;
    if(!enter_api(p))return A733_MMC_BUSY;
    if(p->fault)return finish(p,fail(p));
    if(SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)!=1)return finish(p,A733_MMC_INVALID);
    if(p->stage>READY)return finish(p,A733_MMC_INVALID);
    if(p->stage==READY&&p->core.state==SUNXI_MMC_READY)return finish(p,A733_MMC_READY);
    if(p->stage==READY&&p->core.state==SUNXI_MMC_DONE)return finish(p,A733_MMC_COMPLETE);
    if(!timely(p))return finish(p,attempt_failure(p));
    if(p->stage>CLOCK) {
        /* The opening rail reservation must be advanced before live() can
         * require an ACTIVE token. Other stages require the complete graph. */
        int r;
        if(p->stage<=RAIL_WAIT) {
            enum a733_clock_result c=a733_clock_token_status(p->clocks,&p->clock);
            r=c==A733_CLOCK_OK?1:c==A733_CLOCK_BUSY?0:-1;
        } else r=live(p);
        if(r<0)return finish(p,fail(p));
        if(!r)return finish(p,A733_MMC_BUSY);
    }
    enum a733_mmc_platform_result result;
    if(p->stage<=SUPPLIES||p->stage==PINS||p->stage==PRESENCE)result=metadata(p);
    else if(p->stage<OPEN)result=registers(p);
    else result=controller(p);
    return finish(p,result);
}
static enum a733_mmc_platform_result command(struct a733_mmc_platform *p,unsigned operation,
    uint64_t first,uint32_t blocks,void *out,size_t bytes,uint64_t deadline,struct a733_storage_update *owner,
    const struct sunxi_mmc_write_authority *write_authority,uintptr_t write_token)
{
#ifdef SUNXI_MMC_READ_ONLY
    (void)write_authority;(void)write_token;
#endif
    if(!p||!p->initialized||p->update!=owner||!out||!outside(p,out,bytes)||!deadline||deadline>p->config.lifetime_deadline_us)return A733_MMC_INVALID;
    if(!enter_api(p))return A733_MMC_BUSY;
    if(p->fault)return finish(p,fail(p));
    if(SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)!=1||p->stage!=READY||
       (operation==1?p->core.state!=SUNXI_MMC_DONE:p->core.state!=SUNXI_MMC_READY)||
       (p->core.borrowed&&!a733_ranges_disjoint(out,bytes,p->core.borrowed,p->core.borrowed_bytes)))return finish(p,A733_MMC_INVALID);
    if(operation==0||operation==3||operation==5) {
        const struct sunxi_mmc_card *c=&p->core.card;
        uint32_t limit=SUNXI_MMC_COMMAND_BLOCKS;
        if(operation==5)limit=sunxi_mmc_dma_write_blocks(p->config.dma_slots,p->config.write_dma_segment);
        else if(operation==0&&p->config.dma)limit=sunxi_mmc_dma_blocks(p->config.dma_slots);
        if(!blocks||blocks>limit||
           bytes!=(size_t)blocks*512||
           first>=c->sectors||blocks>c->sectors-first)
            return finish(p,A733_MMC_INVALID);
        uint64_t last=first+blocks-1;
        if((c->sector_addressed&&last>UINT32_MAX)||(!c->sector_addressed&&last>UINT32_MAX/512u))
            return finish(p,A733_MMC_INVALID);
    }
    if(operation==4&&bytes!=SUNXI_MMC_SD_STATUS_BYTES)return finish(p,A733_MMC_INVALID);
    p->deadline=deadline;
    int r=live(p);if(r<0)return finish(p,fail(p));if(!r)return finish(p,A733_MMC_BUSY);
    r=presence(p);if(r<0)return finish(p,fail(p));if(!r)return finish(p,A733_MMC_BUSY);
    r=lock(p);if(r<0)return finish(p,fail(p));if(!r)return finish(p,A733_MMC_BUSY);
    if(!running(p)||!timely(p))return finish(p,fail(p));
    p->core_call=1;
    if(operation==0||operation==3) {
        int ok;
#ifdef SUNXI_MMC_READ_ONLY
        if(operation==3){p->core_call=0;return finish(p,A733_MMC_INVALID);}
        ok=sunxi_mmc_read(&p->core,first,blocks,out,bytes,deadline);
#else
        if(operation==3) {
            const struct sunxi_mmc_write_authority authority={owner,a733_storage_update_authorize};
            ok=owner&&a733_storage_update_owned(owner,p)&&
                sunxi_mmc_write(&p->core,&owner->request,&authority);
        }else ok=sunxi_mmc_read(&p->core,first,blocks,out,bytes,deadline);
#endif
        p->core_call=0;
        if(p->fault||p->core.state==SUNXI_MMC_FAULT)return finish(p,fail(p));
        return finish(p,ok?A733_MMC_PENDING:A733_MMC_INVALID);
    }
#ifndef SUNXI_MMC_READ_ONLY
    if(operation==5) {
        /* A bounded descriptor-DMA write: the caller's authority (a733_storage_bounds_authority) decides each request. The
         * register filter of the native adapter applies the same rule again at the command register. */
        const struct sunxi_mmc_write_request request={write_token,first,blocks,out,bytes,deadline};
        int ok=write_authority&&write_authority->admit&&p->config.dma&&sunxi_mmc_write_dma(&p->core,&request,write_authority);
        p->core_call=0;
        if(p->fault||p->core.state==SUNXI_MMC_FAULT)return finish(p,fail(p));
        return finish(p,ok?A733_MMC_PENDING:A733_MMC_INVALID);
    }
#endif
    if(operation==4) {
        int ok=sunxi_mmc_sd_status(&p->core,out,deadline);
        p->core_call=0;
        if(p->fault||p->core.state==SUNXI_MMC_FAULT)return finish(p,fail(p));
        return finish(p,ok?A733_MMC_PENDING:A733_MMC_INVALID);
    }
    p->core_call=0;
    /* Successful take is the final metadata operation: no fallible callback
     * observes time or hardware after releasing the borrowed buffer. */
    if(operation==1){int taken=sunxi_mmc_take(&p->core,out);if(taken)p->recover_errors=0;return finish(p,taken?A733_MMC_READY:A733_MMC_INVALID);}
    *(struct sunxi_mmc_card *)out=p->core.card;return finish(p,A733_MMC_READY);
}
enum a733_mmc_platform_result a733_mmc_platform_read(struct a733_mmc_platform *p,
    uint64_t first,uint32_t blocks,uint8_t *buffer,size_t bytes,uint64_t deadline)
{return command(p,0,first,blocks,buffer,bytes,deadline,NULL,NULL,0);}
enum a733_mmc_platform_result a733_mmc_platform_take(struct a733_mmc_platform *p,
    struct sunxi_mmc_result *out,uint64_t deadline)
{return command(p,1,0,0,out,sizeof(*out),deadline,NULL,NULL,0);}
enum a733_mmc_platform_result a733_mmc_platform_card(struct a733_mmc_platform *p,
    struct sunxi_mmc_card *out,uint64_t deadline)
{return command(p,2,0,0,out,sizeof(*out),deadline,NULL,NULL,0);}

#ifndef SUNXI_MMC_READ_ONLY
enum a733_mmc_platform_result a733_mmc_platform_write_dma(struct a733_mmc_platform *p,
    const struct sunxi_mmc_write_authority *authority,uintptr_t token,uint64_t first,uint32_t blocks,
    const uint8_t *source,uint64_t deadline)
{return command(p,5,first,blocks,(void *)source,(size_t)blocks*512u,deadline,NULL,authority,token);}
#endif
/* ACMD13: the 64-byte SD Status of the identified card; complete with poll and take as for a read. */
enum a733_mmc_platform_result a733_mmc_platform_sd_status(struct a733_mmc_platform *p,
    uint8_t *buffer,uint64_t deadline)
{return command(p,4,0,0,buffer,SUNXI_MMC_SD_STATUS_BYTES,deadline,NULL,NULL,0);}

enum a733_mmc_platform_result a733_mmc_platform_poll(struct a733_mmc_platform *p)
{return poll_owned(p,NULL);}
#ifndef SUNXI_MMC_READ_ONLY
int a733_mmc_platform_update_bind(struct a733_mmc_platform *p,struct a733_storage_update *u)
{
    if(!p||!p->initialized||!u||!outside(p,u,sizeof(*u))||!a733_storage_update_owned(u,p)||!enter_api(p))return 0;
    int dma_ok=!p->config.dma||(p->config.kind==SUNXI_MMC_SD&&
        p->config.sd_profile==SUNXI_MMC_SD_HIGH_SPEED4&&!((uintptr_t)u->readback&63u)&&
        (uint64_t)(uintptr_t)u->readback<=(UINT64_C(1)<<34)-sizeof(u->readback));
    int ok=!p->update&&dma_ok&&!p->fault&&p->stage==READY&&p->core.state==SUNXI_MMC_READY&&SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)==1;
    if(ok)p->update=u;
    atomic_store_explicit(&p->busy,0,memory_order_release);return ok;
}
enum a733_mmc_platform_result a733_mmc_platform_update_poll(struct a733_mmc_platform *p,struct a733_storage_update *u)
{return u&&a733_storage_update_owned(u,p)?poll_owned(p,u):A733_MMC_INVALID;}
enum a733_mmc_platform_result a733_mmc_platform_update_io(struct a733_mmc_platform *p,struct a733_storage_update *u,
    unsigned op,uint64_t first,uint32_t blocks,void *buffer,size_t bytes,uint64_t deadline)
{
    if(!u||!a733_storage_update_owned(u,p)||(op!=0&&op!=1&&op!=3))return A733_MMC_INVALID;
    if(op==0) {
        uint64_t offset=u->state==A733_STORAGE_READ_START?u->read_blocks:u->written_blocks;
        if((u->state!=A733_STORAGE_READ_START&&u->state!=A733_STORAGE_VERIFY_START)||
           buffer!=u->readback||bytes!=u->chunk_bytes||blocks!=bytes/512||
           first!=u->grant.first+offset||deadline!=u->operation_deadline)return A733_MMC_INVALID;
    }
    if(op==1&&(buffer!=&u->result||bytes!=sizeof(u->result)||deadline!=u->operation_deadline||
       (u->state!=A733_STORAGE_READ_WAIT&&u->state!=A733_STORAGE_WRITE_WAIT&&u->state!=A733_STORAGE_VERIFY_WAIT)))return A733_MMC_INVALID;
    if(op==3&&(buffer!=u->request.source||bytes!=u->request.bytes||first!=u->request.first_sector||
       blocks!=u->request.blocks||deadline!=u->request.deadline_us))return A733_MMC_INVALID;
    return command(p,op,first,blocks,buffer,bytes,deadline,u,NULL,0);
}
void a733_mmc_platform_update_retain(struct a733_mmc_platform *p,struct a733_storage_update *u)
{if(p&&p->update==u&&enter_api(p))finish(p,fail(p));}

#endif
int a733_mmc_platform_storage(struct a733_mmc_platform *p,const void *v,size_t n)
{return p&&p->initialized&&outside(p,v,n);}

enum a733_mmc_platform_result a733_mmc_platform_retain(struct a733_mmc_platform *p)
{
    if(!p||!p->initialized)return A733_MMC_INVALID;
    if(!enter_api(p))return A733_MMC_BUSY;
    if(p->update||SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)!=1)return finish(p,A733_MMC_INVALID);
    (void)fail(p);
    enum a733_mmc_platform_result r=
        ((p->clock.id&&!p->clock_retained)||(p->rail.id&&!p->rail_retained))?
        A733_MMC_BUSY:A733_MMC_RETAINED;
    return finish(p,r);
}

/* DONE/take already proved DMA completion and returned the buffer. These
 * observations confirm that proof still holds; no reset can manufacture it. */
static int close_idle(struct a733_mmc_platform *p)
{
    uint32_t v;
    return rd(p,p->base+SUNXI_SMHC_GCTRL,&v)&&!(v&(7u|SUNXI_SMHC_GCTRL_DMA_ENABLE))&&
        rd(p,p->base+SUNXI_SMHC_DMAC,&v)&&!(v&(SUNXI_SMHC_DMAC_RESET|SUNXI_SMHC_DMAC_ON))&&
        rd(p,p->base+SUNXI_SMHC_IDST,&v)&&!SUNXI_SMHC_IDST_STATE(v)&&!(v&SUNXI_SMHC_IDST_ERRORS)&&
        rd(p,p->base+SUNXI_SMHC_CMD,&v)&&!(v&SUNXI_SMHC_CMD_START)&&
        rd(p,p->base+SUNXI_SMHC_STATUS,&v)&&!(v&SUNXI_SMHC_STATUS_BUSY)&&
        rd(p,p->base+SUNXI_SMHC_RINT,&v)&&!(v&SUNXI_SMHC_MMC_ERRORS);
}
int a733_mmc_platform_irq(struct a733_mmc_platform *p,int enable)
{
    /* Leaving interrupt mode is always allowed: a failed transfer (a core in FAULT, a borrowed buffer) must be able to give the mode up before its restart, which
     * refuses while the mode is on (the third write session on 3-3 stopped there: its owner could not clear the mode with the core faulted). */
    if(p&&p->initialized&&!enable){p->irq_mode=0;return 1;}
    if(!p||!p->initialized||p->update||p->config.kind!=SUNXI_MMC_SD||p->stage!=READY||p->fault||
       p->core.state!=SUNXI_MMC_READY||p->core.borrowed||SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)!=1)return 0;
    p->irq_mode=enable?1u:0u;return 1;
}
enum a733_mmc_platform_result a733_mmc_platform_restart(struct a733_mmc_platform *p,uint64_t deadline,unsigned ceiling,enum sunxi_mmc_mode_reason why)
{
    if(!p||!p->initialized||p->update||p->config.kind!=SUNXI_MMC_SD||p->config.sd_profile!=SUNXI_MMC_SD_UHS_SDR104||!deadline||
       deadline>p->config.lifetime_deadline_us)return A733_MMC_INVALID;
    if(!enter_api(p))return A733_MMC_BUSY;
    if(p->fault)return finish(p,fail(p));
    if(p->irq_mode||SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)!=1||p->stage!=READY||p->signal==1||p->signal==3||(p->core.borrowed&&p->core.state!=SUNXI_MMC_FAULT)||
       (p->core.state!=SUNXI_MMC_READY&&!sunxi_mmc_recoverable(&p->core)))return finish(p,A733_MMC_INVALID);
    p->deadline=deadline;
    p->core_call=1;int ok=sunxi_mmc_restart(&p->core,ceiling,why,deadline);p->core_call=0;
    if(!ok)return finish(p,A733_MMC_INVALID);
    p->fault_why=0;p->stage=IDENTIFY;
    return finish(p,A733_MMC_PENDING);
}
enum a733_mmc_platform_result a733_mmc_platform_recover(struct a733_mmc_platform *p,uint64_t deadline)
{
    if(!p||!p->initialized)return A733_MMC_INVALID;
    unsigned timing=p->core.card.timing,ceiling=timing;
    unsigned errors=p->recover_errors+1;
    enum sunxi_mmc_mode_reason why=SUNXI_MMC_MODE_RETUNE;
    if(errors>=2){
        if(!timing)return A733_MMC_INVALID; /* The second error at the lowest mode is final. */
        ceiling=timing-1;why=SUNXI_MMC_MODE_ERRORS;errors=0;
    }
    enum a733_mmc_platform_result r=a733_mmc_platform_restart(p,deadline,ceiling,why);
    if(r==A733_MMC_PENDING)p->recover_errors=errors;
    return r;
}
/* The core is idle and its last operation finished and was collected: a read that delivered its bytes, or, in a write-capable build, a bounded DMA write
 * that the card confirmed (CMD13 READY and TRAN after every block it submitted). A write that started and was not confirmed is not a state to close from. */
static int close_ready(const struct a733_mmc_platform *p)
{
    if(p->core.state!=SUNXI_MMC_READY||p->core.borrowed||p->core.result.error!=SUNXI_MMC_OK)return 0;
    if(!p->core.result.write_started)return p->core.result.received!=0;
#ifdef SUNXI_MMC_READ_ONLY
    return 0;
#else
    /* The core records the bytes it submitted; the card must have confirmed every block of them, not only some. */
    return p->core.result.confirmed_blocks!=0&&(uint64_t)p->core.result.confirmed_blocks*SUNXI_MMC_BLOCK_BYTES==p->core.result.submitted;
#endif
}
enum a733_mmc_platform_result a733_mmc_platform_close(struct a733_mmc_platform *p,uint64_t deadline)
{
    if(!p||!p->initialized||p->update||p->config.kind!=SUNXI_MMC_SD||
       (p->config.sd_profile!=SUNXI_MMC_SD_HIGH_SPEED4&&p->config.sd_profile!=SUNXI_MMC_SD_UHS_SDR104)||!deadline||
       deadline>p->config.lifetime_deadline_us)return A733_MMC_INVALID;
    if(!enter_api(p))return A733_MMC_BUSY;
    if(p->fault)return finish(p,fail(p));
    if(p->irq_mode)return finish(p,A733_MMC_INVALID);          /* the owner masks the interrupt and clears irq mode first */
    /* A UHS-I lifetime closes with the bank put back at 3.3 V (stage CLOSE_WAIT, after the card clock is off); the card stays at 1.8 V. */
    if(SS_STACK_CALL(a733_mmc_platform_ops.current, p->ops.current)(p->cookie)!=1||p->signal==1||p->stage<READY||p->stage==CLOSED||
       !close_ready(p)||(p->stage>READY&&p->deadline!=deadline))return finish(p,A733_MMC_INVALID);
    if(p->stage==READY){p->deadline=deadline;p->stage=CLOSE_CLOCK;}
    if(!timely(p))return finish(p,fail(p));
    /* Once released, an owner cannot be revalidated or retained. Every
     * partial-release failure retains the owners that remain. */
    if(p->stage<=CLOSE_PINS){
        int r=live(p);if(r<0)return finish(p,fail(p));if(!r)return finish(p,A733_MMC_BUSY);
    }
    if(p->stage==CLOSE_PINS){
        enum a733_pins_result r=a733_pins_release_banked(p->pins,&p->pin,1,deadline);
        if(r==A733_PINS_BUSY)return finish(p,A733_MMC_BUSY);
        if(r!=A733_PINS_OK)return finish(p,fail(p));
        p->stage=CLOSE_RAIL;
    }else if(p->stage==CLOSE_RAIL){
        enum a733_rail_result r=a733_rail_release(p->rails,&p->rail,deadline);
        if(r==A733_RAIL_BUSY)return finish(p,A733_MMC_BUSY);
        if(r!=A733_RAIL_READY)return finish(p,fail(p));
        p->rail=(struct a733_rail_token){0};p->stage=CLOSE_LEASE;
    }else if(p->stage==CLOSE_LEASE){
        enum a733_clock_result r=a733_clock_release(p->clocks,&p->clock,deadline);
        if(r==A733_CLOCK_BUSY)return finish(p,A733_MMC_BUSY);
        if(r!=A733_CLOCK_OK)return finish(p,fail(p));
        p->clock=(struct a733_clock_token){0};p->stage=CLOSED;
        return finish(p,A733_MMC_CLOSED);
    }else{
        int r=lock(p);if(r<0)return finish(p,fail(p));if(!r)return finish(p,A733_MMC_BUSY);
        if(!running(p))return finish(p,fail(p));
        uint32_t v;
        if(p->stage==CLOSE_CLOCK){
            if(!close_idle(p)||!rd(p,p->base+SUNXI_SMHC_CLKCR,&v)||
               !wr(p,p->base+SUNXI_SMHC_CLKCR,(v&~(BIT(16)|BIT(17)))|BIT(31))||
               !wr(p,p->base+SUNXI_SMHC_CMD,SUNXI_SMHC_UPDATE))return finish(p,fail(p));
            p->stage=p->signal?CLOSE_BANK:CLOSE_WAIT;
        }else if(p->stage==CLOSE_BANK){
            /* The card clock is off (the update has finished) and nothing is in flight. A UHS-I lifetime writes the selector
             * back to 3.3 V once, then waits for the bank to report it, within 10 ms, one poll at a time. The card stays at
             * 1.8 V. The module and bus are released only after that. */
            if(!rd(p,p->base+SUNXI_SMHC_CMD,&v))return finish(p,fail(p));
            if(v&SUNXI_SMHC_CMD_START)return finish(p,A733_MMC_PENDING);
            if(p->signal==2){
                if(!close_idle(p)||!update(p,PIO+0x70,1,0,1))return finish(p,fail(p));
                p->signal=3;p->signal_since=p->last_now;
            }else if(p->signal==3){
                if(!rd(p,PIO+0x48,&v))return finish(p,fail(p));
                v=(v>>10)&3;
                if(v==2)p->signal=0;
                else if(v!=3||p->last_now-p->signal_since>=10000)return finish(p,fail(p));
            }
            if(p->signal&&!voltage(p,0))return finish(p,fail(p));
            if(!p->signal)p->stage=CLOSE_WAIT;
            return finish(p,timely(p)?A733_MMC_PENDING:fail(p));
        }else{
            if(!rd(p,p->base+SUNXI_SMHC_CMD,&v))return finish(p,fail(p));
            if(v&SUNXI_SMHC_CMD_START)return finish(p,A733_MMC_PENDING);
            if(!close_idle(p)||!rd(p,p->base+SUNXI_SMHC_RINT,&v)||
               (v&SUNXI_SMHC_MMC_ERRORS)||!wr(p,p->base+SUNXI_SMHC_RINT,v&~SUNXI_SMHC_INT_SDIO)||
               !update(p,p->base+SUNXI_SMHC_CLKCR,BIT(31)|BIT(17)|BIT(16),BIT(31),0)||
               !close_idle(p))return finish(p,fail(p));
            /* BSP disable order: module, bus, reset. No controller aperture
             * access after gating its bus. Restore only the leased fields. */
            if(!update(p,p->module,0x87001f1f,p->running_module,p->running_module&~BIT(31))||
               !update(p,p->bus,0x10001,0x10001,0x10000)||
               !update(p,p->bus,0x10001,0x10000,p->initial_bus&0x10001)||
               !update(p,p->module,0x87001f1f,p->running_module&~BIT(31),p->initial_module&0x87001f1f))
                return finish(p,fail(p));
            if(p->pf_found&4){
                /* The bank is back at 3.3 V: the withstand field returns to the fixed mode this open found. */
                unsigned found=p->pf_found&3u;
                if(!update(p,PIO+0x40,3u<<10,1u<<10,found<<10))return finish(p,fail(p));
                p->pf_found=(uint8_t)found;p->voltage_mode=found;
            }
            p->stage=CLOSE_PINS;
        }
    }
    return finish(p,A733_MMC_PENDING);
}
