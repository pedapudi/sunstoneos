/* DI301 deinterlacer service (include/sunstone_deinterlace.h): the OS owner of the A733 deinterlacer at 0x05400000, an
 * optional service that starts on the first open.
 *
 * The owner task (apps/os/device-owner.h) does every register operation. The engine lies in PCK600 domain 1 (DE_SYS),
 * which the power-domain owner turns on for the open's row, as for the G2D. An open then takes the block from whatever
 * state it is in: its module gate closed and its bus gate closed with its reset asserted, the shared DE_SYS reset
 * released, then the vendor's di_clk_enable order (di_driver.c): DI reset released, the module clock set to
 * PERI0_600M / 2 = 300 MHz (the device tree's clock-frequency) with its gate closed, the bus gate, the module gate. The
 * finish interrupt is enabled from the open to the close, as the vendor driver does while a client is open.
 *
 * A run maps the job's planes for IOMMU master 9, cleans the inputs from the CPU caches and drops the output's lines,
 * clears a stale finish, writes the job's registers, then START; the finish interrupt (INTID 84) wakes the owner, which
 * checks the engine idle and the IOMMU clean, drops the output's lines again and unmaps the planes. The register
 * program is derived per job from the fields of DI301's registers (the vendor's di301_reg.h) and the values the vendor's
 * configuration code writes for its WEAVE and its 30 Hz motion-adaptive clients with the CPU algorithm off (di301.c
 * di_dev_apply_fixed_para and di_dev_apply_para with alg_en 0). drivers/deinterlace/a733_deinterlace.c generated the
 * same words from the pinned source at 640 x 480, and that WEAVE program ran on the board: one finish, busy clear, the
 * output equal to the input (docs/evidence/deinterlace-native.jsonl, 1796978924999642550-fbfc2f47).
 * checks/deinterlace-service.c compares this service's words with those. Every word is written in every run, the
 * other method's words as zero, so that no run depends on the one before it; the motion-confidence words 0x1004 to
 * 0x100c keep their reset values, which the vendor never writes either.
 *
 * MOTION keeps two motion-flag buffers of its own, which the engine reads (the previous run's) and writes (this run's)
 * in turn, as the vendor's md_buf.dir does; they are taken at the first MOTION run of an open and returned at the
 * close. */
#include "os.h"
#include "device-owner.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "sunstone_deadline.h"
#include "sunstone_deinterlace.h"
#include "a733_clock_reference.h"
#include "aarch64_device_memory.h"
#include "large-dma.h"
#include "iommu.h"
#include "owner-memory.h"
#include <stdatomic.h>
#include <string.h>

#define CCU UINT32_C(0x02002000)
#define DI_CLK (CCU+0xa20)
#define DI_BGR (CCU+0xa24)
#define DE_SYS_BGR (CCU+0xa74)
#define CLK_GATE (UINT32_C(1)<<31)
#define CLK_SOURCE_M UINT32_C(0x0700001f)
#define CLK_300M UINT32_C(1)          /* source 0 (PERI0_600M), M = FACTOR_M + 1 = 2: manual 4.1.6.106 */
#define BUS_GATE UINT32_C(1)
#define RESET (UINT32_C(1)<<16)       /* 1 releases the reset (manual 4.1.6.107) */
#define MODULE_HZ 300000000u          /* clock-frequency of deinterlace@5400000, sun60iw2p1.dtsi */
/* PERI0PLL2X (bit 27) and PERI0_600M (bit 25) running: PERI0PLL gate status, manual 4.1.6.258 (enable 4.1.6.249). */
#define PERI0_STATUS (CCU+0x1988)
#define PERI0_600M_RUNNING ((UINT32_C(1)<<27)|(UINT32_C(1)<<25))
#define DI UINT32_C(0x05400000)
#define DI_RESET (DI+0x000)           /* bit 31: the engine's own reset, which the vendor pulses after a lost finish */
#define DI_START (DI+0x010)
#define DI_INT (DI+0x014)
#define DI_STATUS (DI+0x018)
#define DI_VERSION (DI+0x01c)
#define FINISH UINT32_C(1)            /* status bit 0, write one to clear; int_ctl bit 0 enables its interrupt */
#define BUSY (UINT32_C(1)<<8)
#define INTID 84u                     /* GIC_SPI 52, level high (sun60iw2p1.dtsi) */
#define MASTER 9u                     /* iommus = <&mmu_aw 9 1> */
#define OWNER_ID UINT64_C(0x4449000000000001) /* "DI" */
#define PAGE UINT64_C(4096)
/* Manual 14.4: 32x32 to 2048x1280. di301.c refuses crop edges that are not multiples of 4, and every crop is the
 * whole picture. */
#define MIN_SIZE 32u
#define MAX_WIDTH 2048u
#define MAX_HEIGHT 1280u
/* Motion flags: 2 bits a pixel, each row aligned to 32 bytes (di_client.c di_client_setup_md_buf). Both buffers are
 * sized for the largest picture so that a size change needs no new memory. */
#define FLAG_STRIDE(w) ((((w)*2u)+255u)/256u*32u)
#define FLAG_BYTES ((uint64_t)FLAG_STRIDE(MAX_WIDTH)*MAX_HEIGHT)
/* A plane of a job: up to 4 of each picture and 2 of the output. */
#define PLANES 10u

enum fault { F_NONE, F_DOMAIN, F_CLOCK, F_SOURCE, F_RESET, F_GIC, F_MEMORY, F_MAP, F_BUSY, F_TIMEOUT, F_FINISH,
             F_IOMMU, F_UNMAP, F_CLOSE };
/* The longest fixed call is the open (device-owner.h bound_us): the power domain, the leases of the parents and DE_SYS and
 * their return, and the register-lock updates of the clock and reset words. A run adds the engine's time (run_bound_us). */
#define DEINTERLACE_BOUND_US (OS_OWNER_POWER_US+4u*OS_OWNER_LEASE_US+10u*OS_OWNER_LOCK_US)
static struct os_owner owner={.bound_us=DEINTERLACE_BOUND_US};
static StaticTask_t owner_tcb;
SS_LINKED_TASKS(deinterlace, owner_tcb);
static const struct gicv3_spi line={UINT32_C(0x03400000),INTID};
struct region {
    struct os_large_hold hold;
    uint64_t first, end, iova;
    unsigned access;
    struct os_iommu_iova range;
};
static struct {
    struct os_owner_domain domain;
    struct a733_clock_token clock;
    unsigned de_sys, open, needs_reset, attached, faulted;
    uint32_t ip_version, fault, fault_detail;
    /* Motion history: the flag buffers, their device addresses, which one the next run reads, and the size it is for. */
    uint8_t *flags[2];
    uint64_t flag_iova[2];
    struct os_iommu_iova flag_range[2];
    unsigned flags_mapped, dir;
    uint32_t history_w, history_h;
    struct region regions[PLANES];
    unsigned nregions;
    struct ss_deinterlace_job written;
    atomic_uint armed, seen, stray;
    uint32_t irq_status;
    uint64_t irq_us;
} di;

static void note(unsigned step,uint32_t detail){if(!di.fault){di.fault=step;di.fault_detail=detail;}}
/* os_owner_open_for checks service availability before enqueue. An OPEN already admitted can reach
 * dispatch after a successful cleanup. Keep the fault latched across CLOSE, as services.c does. */
static void faulted(void){di.faulted=1;os_owner_fault(&owner,di.fault,di.fault_detail);}

/* INTID 84: acknowledge the finish (write one to clear, as di_dev_query_state_with_clear) and wake the owner if a run
 * is armed. A finish with no run armed (one the owner's timeout gave up on) is only counted. */
void os_deinterlace_irq(void)
{
    const uint32_t status=os_owner_rd(DI_STATUS);
    if(!(status&FINISH)){atomic_fetch_add_explicit(&di.stray,1,memory_order_relaxed);return;}
    os_owner_wr(DI_STATUS,FINISH);
    if(!atomic_load_explicit(&di.armed,memory_order_acquire)){atomic_fetch_add_explicit(&di.stray,1,memory_order_relaxed);return;}
    /* Written before the run is taken, so that an owner whose timeout loses the exchange below reads them. */
    di.irq_status=status;di.irq_us=os_owner_now_us();
    if(!atomic_exchange_explicit(&di.armed,0,memory_order_acq_rel)){
        atomic_fetch_add_explicit(&di.stray,1,memory_order_relaxed);return;}
    atomic_store_explicit(&di.seen,1,memory_order_release);
    os_owner_notify_from_isr(&owner);
}

/* --- open and close ---------------------------------------------------------------------------------------------- */
static int ccu(uintptr_t a,uint32_t mask,uint32_t value)
{
    if(os_owner_update(a,mask,value))return 1;
    note(F_RESET,os_owner_rd(a));return 0;
}
/* The block's module gate closed, then its bus gate closed and its reset asserted: from boot, before every open and at
 * the close (di_clk_disable's order). */
static int hold_reset(void)
{
    di.needs_reset=!ccu(DI_CLK,CLK_GATE,0)||!ccu(DI_BGR,BUS_GATE|RESET,0);
    return !di.needs_reset;
}
/* The last DE_SYS user asserts the shared reset. Keep that use and the parents until both local gates
 * and reset are confirmed, including after an open that only reached part of the clock sequence. */
static int release_clocks(void)
{
    if(di.needs_reset&&!hold_reset())return 0;
    if(!os_de_sys_put(&di.de_sys)){note(F_CLOSE,2);return 0;}
    if(!os_owner_clock_release(&di.clock)){note(F_CLOSE,1);return 0;}
    return 1;
}
static int give_back(void)
{
    if(!release_clocks())faulted();
    return -1;
}
static int open_op(void *unused)
{
    (void)unused;
    if(di.faulted)return -1;
    if(di.open)return 1;
    uint32_t detail;
    /* The DI's own words through a use of DE_SYS, which the HDMI display and the G2D share (apps/os/de-sys.c), taken
     * before domain 1 so that a first use asserts the shared reset before the domain powers; then the parents, shared. */
    if(!os_de_sys_get(&di.de_sys)){note(F_CLOCK,1);return -1;}
    if(!os_owner_domain_on(&di.domain,os_pck_media_client(OS_PCK_DEINTERLACE),OS_NO_DEADLINE_US,&detail)){
        note(F_DOMAIN,detail);return give_back();}
    if(!di.clock.id&&!os_owner_clock(OWNER_ID,A733_CLOCK_OSC|A733_CLOCK_REF|A733_CLOCK_PERI0|A733_CLOCK_FABRIC,0,
                                     &di.clock)){note(F_CLOCK,0);return give_back();}
    const uint32_t peri0=os_owner_rd(CCU+0xa0),gates=os_owner_rd(PERI0_STATUS);
    if(!a733_clock_ref24_valid(os_owner_rd(0x07090160),os_owner_rd(CCU))||!a733_clock_peri0_valid(peri0)||
       (gates&PERI0_600M_RUNNING)!=PERI0_600M_RUNNING){note(F_SOURCE,peri0);return give_back();}
    if(!hold_reset()){faulted();return -1;}
    di.needs_reset=1;
    if(!ccu(DE_SYS_BGR,RESET,RESET)||!ccu(DI_BGR,RESET,RESET)||
       !ccu(DI_CLK,CLK_GATE|CLK_SOURCE_M,CLK_300M)||!ccu(DI_BGR,BUS_GATE,BUS_GATE)||!ccu(DI_CLK,CLK_GATE,CLK_GATE))
        return give_back();
    di.ip_version=os_owner_rd(DI_VERSION);
    atomic_store_explicit(&di.armed,0,memory_order_relaxed);
    os_owner_wr(DI_INT,FINISH);
    if(!os_owner_gic_enable(&line)){
        note(F_GIC,1);os_owner_wr(DI_INT,0);
        if(!os_owner_gic_disable(&line)){faulted();return -1;}
        return give_back();
    }
    di.history_w=di.history_h=0;
    di.open=1;
    return 1;
}
static int output_cache(enum aarch64_cache_op op,const struct ss_deinterlace_job *j);
static int handback(void)
{
    if(di.written.width&&!output_cache(AARCH64_CACHE_CLEAN_INVALIDATE,&di.written)){
        note(F_MEMORY,0x11);return 0;
    }
    di.written.width=0;
    return 1;
}
static int unmap(void);

static int release(void)
{
    const int accessible=di.open&&(os_owner_rd(DI_CLK)&CLK_GATE)&&
        (os_owner_rd(DI_BGR)&(BUS_GATE|RESET))==(BUS_GATE|RESET);
    /* Even if masking fails, another run must not enter a half-closed device. */
    di.open=0;
    if(accessible)os_owner_wr(DI_INT,0);
    /* Disable the core-0 interrupt line and wait for any active handler to finish before resetting or gating DI
     * clocks, because the owner runs on the elastic A55 pool and its handler accesses DI_STATUS. */
    if(!os_owner_gic_disable(&line)){note(F_GIC,2);return -1;}
    /* A pending START can reach the bus even before BUSY is visible. Hold
     * the block in reset before detaching if a run might still be active. */
    if(di.needs_reset&&(!accessible||di.faulted||(os_owner_rd(DI_STATUS)&BUSY)||os_owner_rd(DI_START))&&!hold_reset())
        return -1;
    if(di.attached){
        if(os_iommu_detach(1u<<MASTER)!=1){note(F_CLOSE,os_iommu_owner()->fault_step);return -1;}
        di.attached=0;di.flags_mapped=0;
    }
    if(!handback()||!unmap())return -1;
    for(unsigned i=0;i<2;++i){
        if(di.flag_range[i].masters&&os_iommu_release(&di.flag_range[i])!=1){note(F_CLOSE,10+i);return -1;}
        if(di.flags[i]&&!os_owner_private_memory_release(di.flags[i])){note(F_CLOSE,20+i);return -1;}
        di.flags[i]=NULL;
    }
    return release_clocks()?1:-1;
}
static int close_op(void *unused)
{
    (void)unused;
    const int r=release();
    if(r!=1)faulted();
    return r;
}

/* --- a run ------------------------------------------------------------------------------------------------------- */
/* The application region that holds a plane of rows rows of row_bytes, pitch apart, from address; the access the
 * engine needs is added to the region's. 0 when the plane is not inside one region the application holds. */
static struct region *plane(uint64_t address,uint32_t row_bytes,uint32_t pitch,uint32_t rows,unsigned write)
{
    const unsigned required=SS_ACCESS_READ|(write?SS_ACCESS_WRITE:0);
    const uint64_t end=address+(uint64_t)(rows-1u)*pitch+row_bytes;
    if(end<address)return NULL;
    struct region *r=di.regions;
    while(r<di.regions+di.nregions){
        const struct umem_buf *b=&r->hold.buffer;
        if(address>=b->base&&address-b->base<b->bytes)break;
        ++r;
    }
    if(r==di.regions+di.nregions){
        if(di.nregions==PLANES||!os_large_hold(address,required,&r->hold))return NULL;
        ++di.nregions;
        r->first=address;r->end=end;r->access=0;
    }
    if((r->hold.access&required)!=required||end-r->hold.buffer.base>r->hold.buffer.bytes)return NULL;
    if(address<r->first)r->first=address;
    if(end>r->end)r->end=end;
    r->access|=A733_IOMMU_READ|(write?A733_IOMMU_WRITE:0);
    return r;
}
static uint32_t iova(uint64_t address)
{
    for(const struct region *r=di.regions;r<di.regions+di.nregions;++r)
        if(address>=r->first&&address<r->end)return (uint32_t)(r->iova+(address-(r->first&~(PAGE-1))));
    return 0;
}
static int picture_planes(const struct ss_deinterlace_picture *p,uint32_t w,uint32_t h)
{
    return p->pitch>=w&&p->pitch<65536u&&p->chroma_pitch>=w&&p->chroma_pitch<65536u&&
        plane(p->top_y,w,p->pitch,h/2u,0)&&plane(p->bottom_y,w,p->pitch,h/2u,0)&&
        plane(p->top_uv,w,p->chroma_pitch,h/4u,0)&&plane(p->bottom_uv,w,p->chroma_pitch,h/4u,0);
}
/* Map each region's page span for master 9 at a fresh device address, with the flag buffers at the first MOTION run;
 * the first map of an open attaches the master. */
static int map(unsigned motion)
{
    struct a733_iommu_span span[PLANES+2];
    unsigned n=0;
    for(struct region *r=di.regions;r<di.regions+di.nregions;++r){
        const uint64_t first=r->first&~(PAGE-1),bytes=((r->end+PAGE-1)&~(PAGE-1))-first;
        if(os_iommu_iova(bytes,PAGE,&r->iova,&r->range,1u<<MASTER,0)!=1)return 0;
        span[n++]=(struct a733_iommu_span){r->iova,first,bytes,r->access};
    }
    if(motion&&!di.flags_mapped)
        for(unsigned i=0;i<2;++i)
            span[n++]=(struct a733_iommu_span){di.flag_iova[i],(uint64_t)(uintptr_t)di.flags[i],FLAG_BYTES,
                                               A733_IOMMU_READ|A733_IOMMU_WRITE};
    const int r=di.attached?os_iommu_map(span,n,1u<<MASTER):os_iommu_attach(1u<<MASTER,span,n);
    if(r==OS_IOMMU_ATTACH_RETAINED)di.attached=1;
    if(r!=1)return r==OS_IOMMU_ATTACH_RETAINED?-1:0;
    di.attached=1;
    if(motion)di.flags_mapped=1;
    return 1;
}
/* Return the regions' device addresses once the engine has stopped reading and writing them. */
static int unmap(void)
{
    int ok=1;
    for(struct region *r=di.regions;r<di.regions+di.nregions;++r){
        if(r->range.masters&&os_iommu_release(&r->range)!=1)ok=0;
        else if(!os_large_drop(&r->hold))ok=0;
    }
    if(ok)di.nregions=0;
    else note(F_UNMAP,0);
    return ok;
}
static int cache(enum aarch64_cache_op op,uint64_t address,uint32_t row_bytes,uint32_t pitch,uint32_t rows)
{return aarch64_device_cache_rect(op,(uintptr_t)address,row_bytes,pitch,rows);}
static int picture_cache(const struct ss_deinterlace_picture *p,uint32_t w,uint32_t h)
{
    return cache(AARCH64_CACHE_CLEAN,p->top_y,w,p->pitch,h/2u)&&cache(AARCH64_CACHE_CLEAN,p->bottom_y,w,p->pitch,h/2u)&&
        cache(AARCH64_CACHE_CLEAN,p->top_uv,w,p->chroma_pitch,h/4u)&&
        cache(AARCH64_CACHE_CLEAN,p->bottom_uv,w,p->chroma_pitch,h/4u);
}
static int output_cache(enum aarch64_cache_op op,const struct ss_deinterlace_job *j)
{
    return cache(op,j->out_y,j->width,j->out_stride,j->height)&&
        cache(op,j->out_uv,j->width,j->out_chroma_stride,j->height/2u);
}

/* The register program of a job: offset, the writable bits of the register's named fields (di301_reg.h), value. */
struct word { uint32_t offset, mask, value; };
#define WORDS 52u
/* DIT fields (di301_reg.h dit_setting_reg): one-frame output (bit 24), the three demo windows over the whole picture
 * (bits 10:8) and diagonal interpolation (bit 5); MOTION adds motion-adaptive luma (bit 0) and chroma (bit 16) and luma
 * motion blending (bit 4). */
#define DIT_WEAVE UINT32_C(0x01000720)
#define DIT_MOTION UINT32_C(0x01010731)
/* The vendor's fixed DIT parameters, the same for both methods: chroma motion detection (spatial 0x80, difference 5,
 * static 3), font protection (threshold 0x30, factor 4), edge-based intra interpolation (ELA on, a 4, c 10, cmax 0x40,
 * max ratio 2, angle limit 20, constant 5) and the inter-field current-frame factors (2). */
static const uint32_t dit_parameters[4]={0x30058000,0x04300000,0x514240ac,0x22000000};
/* The vendor's fixed motion-detection parameters (md_para_reg): luma thresholds 4 and 12, average shift 6, static 3,
 * threshold shift 1, non-edge factor 2. */
#define MD_PARA UINT32_C(0x21360c04)
static unsigned put(struct word *w,unsigned n,uint32_t offset,uint32_t mask,uint32_t value)
{w[n]=(struct word){offset,mask,value};return n+1;}
static unsigned fields(struct word *w,unsigned n,uint32_t at,const struct ss_deinterlace_picture *p,unsigned used)
{
    const uint32_t a[8]={used?iova(p->top_y):0,used?iova(p->top_uv):0,0,0,used?iova(p->bottom_y):0,
                         used?iova(p->bottom_uv):0,0,0};
    static const uint32_t masks[4]={UINT32_MAX,UINT32_MAX,UINT32_MAX,0x00ffffffu};
    for(unsigned i=0;i<8;++i)n=put(w,n,at+4u*i,masks[i%4u],a[i]);
    return n;
}
static unsigned program(struct word *w,const struct ss_deinterlace_job *j)
{
    const unsigned motion=j->method==SS_DEINTERLACE_MOTION;
    const uint32_t size=(j->height-1u)<<16|(j->width-1u),crop_h=(j->width-1u)<<16,crop_v=(j->height-1u)<<16;
    const uint32_t m=motion?UINT32_MAX:0;
    unsigned n=0;
    /* func_en: DIT, and MD for MOTION. dma_ctl: the module clock gate (31), the DIT output 1 writer (20) and the
     * frame-1 reader (4); MOTION adds the motion-flag writer (28) and reader (12) and the frame-2 reader (0). */
    n=put(w,n,0x020,0x0000000f,motion?3u:1u);
    n=put(w,n,0x024,0x91111111,UINT32_C(0x80100010)|(m&UINT32_C(0x10001001)));
    n=put(w,n,0x028,UINT32_MAX,0);n=put(w,n,0x02c,UINT32_MAX,0);
    n=put(w,n,0x030,0x07ff07ff,size);
    /* fmt: frame 1 and the DIT output are UV-combined 4:2:0 (code 1); MOTION's frame 2 too; uvseq 0 is U first. */
    n=put(w,n,0x034,0x10033333,UINT32_C(0x00010010)|(m&UINT32_C(0x100)));
    n=put(w,n,0x038,0x00000001,(j->flags&SS_DEINTERLACE_BOTTOM_FIRST)?1u:0u);
    /* Field pitches of frame 1 (the upper half of in_f01_pitch, fields 2 and 3) for Y, U and V; the vendor gives V the
     * chroma pitch too. Then frame 2's, then the output's. */
    n=put(w,n,0x040,UINT32_MAX,j->picture.pitch<<16);
    n=put(w,n,0x044,UINT32_MAX,j->picture.chroma_pitch<<16);
    n=put(w,n,0x048,UINT32_MAX,j->picture.chroma_pitch<<16);
    n=put(w,n,0x050,0x0000ffff,m&j->next.pitch);
    n=put(w,n,0x054,0x0000ffff,m&j->next.chroma_pitch);
    n=put(w,n,0x058,0x0000ffff,m&j->next.chroma_pitch);
    n=put(w,n,0x070,0x0000ffff,j->out_stride);
    n=put(w,n,0x074,0x0000ffff,j->out_chroma_stride);
    n=put(w,n,0x078,0x0000ffff,j->out_chroma_stride);
    n=put(w,n,0x080,0x0000ffff,m&FLAG_STRIDE(j->width));
    /* Frame 1 (in_f1, 0xb0) and frame 2 (in_f2, 0xd0): top then bottom field, each Y, U, V and the high address byte;
     * every device address is below 4 GiB (A733_IOMMU_IOVA_LIMIT), so the high bytes are 0. */
    n=fields(w,n,0x0b0,&j->picture,1);
    n=fields(w,n,0x0d0,&j->next,motion);
    const uint32_t out[4]={iova(j->out_y),iova(j->out_uv),0,0};
    for(unsigned i=0;i<4;++i)n=put(w,n,0x110+4u*i,i==3?0x00ffffffu:UINT32_MAX,out[i]);
    n=put(w,n,0x120,UINT32_MAX,m&(uint32_t)di.flag_iova[di.dir]);
    n=put(w,n,0x124,UINT32_MAX,m&(uint32_t)di.flag_iova[di.dir^1u]);
    n=put(w,n,0x128,0x0000ffff,0);
    n=put(w,n,0x1000,0x7f3fffff,m&MD_PARA);
    n=put(w,n,0x1024,0x07ff07ff,m&crop_h);
    n=put(w,n,0x1028,0x07ff07ff,m&crop_v);
    n=put(w,n,0x2000,0x01110731,motion?DIT_MOTION:DIT_WEAVE);
    static const uint32_t dit_masks[4]={0x30ffff00,0x1fff010f,0x71f3ffff,0x33373337};
    for(unsigned i=0;i<4;++i)n=put(w,n,0x2004+4u*i,dit_masks[i],dit_parameters[i]);
    /* The DIT crop and demo windows: the whole picture (left and top 0, right and bottom inclusive). */
    n=put(w,n,0x2014,0x07ff07ff,crop_h);n=put(w,n,0x2018,0x07ff07ff,crop_v);
    n=put(w,n,0x201c,0x07ff07ff,crop_h);n=put(w,n,0x2020,0x07ff07ff,crop_v);
    return n;
}
static int finished(void *unused){(void)unused;return (int)atomic_load_explicit(&di.seen,memory_order_acquire);}
/* The bound on a run exists to detect an engine that never finishes (a lost interrupt, a hung engine): a run that
 * outlives it resets the engine. Too short a bound fails runs that would have finished; too long a one only delays
 * the report of a hang. It is not a performance limit.
 * Derived: manual 14.4 rates the engine at 500 MHz for 1080p at 60 Hz with every function on, 500e6 / (1920 * 1080 *
 * 60) = 4.02 module cycles a pixel, so at the programmed 300 MHz a w x h run is rated at w*h*4.02/300 us (4.1 ms at
 * 640 x 480; 35 ms at 2048 x 1280). Measured: the board's one WEAVE run at 640 x 480 took 1.71 ms, 0.42 of the rated
 * time, with the rest of the system idle.
 * Not derived: how much slower the engine runs when other masters load the memory, which no source states and no run
 * has measured. The factor 10 on the rated time is chosen to cover that. Confidence that no load this OS produces
 * slows the engine tenfold: about 80%; what a GPU or NPU at full bandwidth does is unknown. The 1 ms added is
 * chosen to cover the interrupt's delivery and the owner's wake, which matter only for small pictures (the rated time
 * of 32 x 32 is 14 us). done.engine_us reports every run, so runs under load can replace the factor with a measured
 * one. */
static uint64_t run_bound_us(const struct ss_deinterlace_job *j)
{return (uint64_t)j->width*j->height*402u/30000u*10u+1000u;}

struct run_args { const struct ss_deinterlace_job *job; struct ss_deinterlace_done *done; };
static int run_op(void *p)
{
    const struct run_args *a=p;
    const uint64_t called=os_owner_now_us();
    struct ss_deinterlace_done done={0};
    const struct ss_deinterlace_job j=*a->job;
    const unsigned motion=j.method==SS_DEINTERLACE_MOTION;
    const uint32_t w=j.width,h=j.height;
    if(!di.open||di.faulted||(j.method!=SS_DEINTERLACE_WEAVE&&!motion)||
       (j.flags&~(uint32_t)(SS_DEINTERLACE_BOTTOM_FIRST|SS_DEINTERLACE_RESTART))||
       w<MIN_SIZE||w>MAX_WIDTH||h<MIN_SIZE||h>MAX_HEIGHT||(w|h)%4u||
       j.out_stride<w||j.out_stride>=65536u||j.out_chroma_stride<w||j.out_chroma_stride>=65536u)return -1;
    if(!picture_planes(&j.picture,w,h)||(motion&&!picture_planes(&j.next,w,h))||
       !plane(j.out_y,w,j.out_stride,h,1)||!plane(j.out_uv,w,j.out_chroma_stride,h/2u,1)){if(!unmap())faulted();return -1;}
    for(unsigned i=0;motion&&i<2;++i){
        if(!di.flags[i]&&!(di.flags[i]=os_owner_memory(FLAG_BYTES,PAGE,OS_MEMORY_DEVICE))){
            note(F_MEMORY,i);if(!unmap())faulted();return -1;}
        if(!di.flag_range[i].masters&&os_iommu_iova(FLAG_BYTES,PAGE,&di.flag_iova[i],&di.flag_range[i],1u<<MASTER,0)!=1){
            note(F_MAP,0xf0u+i);if(!unmap())faulted();return -1;}
    }
    /* The history restarts from zeros: the flags are non-cacheable, so the stores reach memory before the barrier
     * that orders them before START. */
    if(motion&&((j.flags&SS_DEINTERLACE_RESTART)||di.history_w!=w||di.history_h!=h)){
        memset(di.flags[0],0,(size_t)FLAG_BYTES);memset(di.flags[1],0,(size_t)FLAG_BYTES);
        di.dir=0;di.history_w=w;di.history_h=h;
    }
    const int mapped=map(motion);
    if(mapped!=1){
        note(F_MAP,os_iommu_owner()->fault_step);
        if(mapped<0||!unmap())faulted();
        return -1;
    }
    if(!picture_cache(&j.picture,w,h)||(motion&&!picture_cache(&j.next,w,h))||
       !output_cache(AARCH64_CACHE_CLEAN_INVALIDATE,&j)){note(F_MEMORY,0x10);if(!unmap())faulted();return -1;}
    /* The engine idle: no START pending and not busy; then a stale finish cleared before the program. */
    const uint32_t entry=os_owner_rd(DI_STATUS);
    if((entry&BUSY)||os_owner_rd(DI_START)){note(F_BUSY,entry);faulted();return -1;}
    os_owner_wr(DI_STATUS,FINISH);
    struct word words[WORDS];
    const unsigned n=program(words,&j);
    for(unsigned i=0;i<n;++i){
        const uintptr_t r=DI+words[i].offset;
        os_owner_wr(r,(os_owner_rd(r)&~words[i].mask)|(words[i].value&words[i].mask));
    }
    atomic_store_explicit(&di.seen,0,memory_order_relaxed);
    atomic_store_explicit(&di.armed,1,memory_order_release);
    const uint64_t started=os_owner_now_us();
    done.prepare_us=(uint32_t)(started-called);
    di.written=j;
    os_owner_wr(DI_START,1);
    if(!os_owner_wait(finished,NULL,started+run_bound_us(&j))&&
       atomic_exchange_explicit(&di.armed,0,memory_order_acq_rel)){
        /* No finish: the vendor's recovery (di_drv_wait4finish) pulses the engine's own reset and clears the finish.
         * The planes are unmapped only once the engine reads idle; otherwise they stay mapped until the close, which
         * holds the block in reset before it detaches the master. */
        note(F_TIMEOUT,os_owner_rd(DI_STATUS));
        os_owner_wr(DI_RESET,UINT32_C(1)<<31);os_owner_wr(DI_RESET,0);os_owner_wr(DI_STATUS,FINISH);
        done.engine_us=(uint32_t)(os_owner_now_us()-started);
        done.status=os_owner_rd(DI_STATUS);
        if(a->done)*a->done=done;
        if((done.status&BUSY)||os_owner_rd(DI_START)||!handback()||!unmap())faulted();
        return -1;
    }
    done.status=di.irq_status;
    done.engine_us=(uint32_t)(di.irq_us-started);
    int ok=1;
    const uint32_t after=os_owner_rd(DI_STATUS);
    if((done.status&(FINISH|BUSY))!=FINISH||(after&BUSY)||os_owner_rd(DI_START)){
        note(F_FINISH,done.status<<16|(after&0xffffu));faulted();ok=0;}
    struct a733_iommu_owner_fault fault;
    if(ok&&os_iommu_scan(MASTER,&fault)!=1){note(F_IOMMU,fault.micro_status);faulted();ok=0;}
    /* Lines the CPU may have fetched during the run are dropped before the application reads the output. */
    if(ok&&!handback()){faulted();ok=0;}
    if(!di.faulted&&!unmap()){note(F_UNMAP,0);faulted();ok=0;}
    if(ok&&motion)di.dir^=1u;
    done.finish_us=(uint32_t)(os_owner_now_us()-started)-done.engine_us;
    if(a->done)*a->done=done;
    return ok?1:-1;
}

/* The application's calls, by a direct call on their kind: the owner task is in every image, so an indirect call
 * there would have no linked target in an image whose application makes none (apps/os/device-owner.h). */
enum { CALL_OPEN, CALL_RUN, CALL_CLOSE };
static int dispatch(unsigned call,void *arg)
{
    switch(call){
    case CALL_OPEN:return open_op(arg);
    case CALL_RUN:return run_op(arg);
    case CALL_CLOSE:return close_op(arg);
    }
    return -1;
}
static void deinterlace_task(void *unused)
{
    (void)unused;
    OS_OWNER_SERVE(&owner,dispatch,close_op(NULL));
}
int os_deinterlace_task_privileged(void (*entry)(void *),void *context){return !context&&entry==deinterlace_task;}
/* A memory-to-memory engine: no pins. */
int os_deinterlace_pins(struct a733_pin_handoff *pins){(void)pins;return 1;}
int os_deinterlace_start(void)
{
    /* The row is registered before the power service first runs; the owner's first open requests it. */
    if(!os_owner_domain_register(&di.domain,&owner,1,OWNER_ID))return 0;
    if(!os_owner_register(&owner,OS_QUIESCE_DEINTERLACE,OS_SERVICE_DEINTERLACE))return 0;
    owner.priority=OS_PRIORITY_DEINTERLACE;
    owner.task=os_guarded_task_create_affinity(deinterlace_task,"os-deinterlace",4096,NULL,owner.priority,&owner_tcb,os_elastic_affinity());
    os_elastic_track(owner.task);
    return owner.task!=NULL;
}

int ss_deinterlace_open(void)
{
    return os_owner_open(&owner,CALL_OPEN,NULL);
}
int ss_deinterlace_run(const struct ss_deinterlace_job *job,struct ss_deinterlace_done *done)
{
    if(!job)return -1;
    struct run_args a={job,done};
    return os_owner_call_for(&owner,CALL_RUN,&a,run_bound_us(job));
}
int ss_deinterlace_info(struct ss_deinterlace_info *info)
{
    if(!info)return -1;
    *info=(struct ss_deinterlace_info){di.ip_version,di.open?MODULE_HZ:0,di.fault,di.fault_detail};
    return 1;
}
int ss_deinterlace_close(void)
{
    return os_owner_call(&owner,CALL_CLOSE,NULL);
}
