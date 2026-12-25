/* Exercise the real PCIe service (apps/os/pcie.c) against a model of the root port, its COMB1 PHY, the clocks, resets and
 * PERST# pin it drives, and a device behind it: the bring-up order from whatever state (PERST# low while the PHY starts
 * and for 100 ms after its PLL locks, training only after PERST# rises), the SERDES clock set under an exclusive lease
 * after a FEL boot, no configuration request before 100 ms after training, readiness retries until 1 s after PERST#
 * release, the identity and link reported, a board with nothing attached, and close. The slot's power enable (PD23)
 * rises before the PHY starts and at least 100 ms before PERST#, and falls after PERST# at close; the PD bank's supply
 * (DC1SW2, 3.3 V) is read back first and a wrong or disabled setpoint refuses the open.
 *
 * Behind the port, an NVMe controller model exercises the NVMe service (apps/os/nvme.c): BAR placement, the
 * controller's disable and enable, Identify, the I/O queue pair, reads and writes split at MDTS with PRP1, PRP2 and
 * PRP lists, every completion's wake coming from the drive's INTx through the port's SII interrupt, command errors, a
 * drive that stops answering, and the close order (queues deleted, shutdown, bus mastering off, PERST#, then the memory
 * returned). The owner's calls run in line here; the queue itself is apps/os/device-owner.c. */
#include <assert.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#define SUNSTONE_OS_H
#define vTaskSuspend(t) abort()
#include "../apps/os/os-services.h"
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
#include "../apps/os/pcie.c"
#include "../apps/os/nvme.c"

void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
int sunstone_deadline_register(void){return 1;}
TaskHandle_t os_guarded_task_create_runtime(TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StaticTask_t *task,UBaseType_t affinity,StackType_t **stack)
{
    assert(words==4096&&stack);
    assert(entry==pcie_task&&!strcmp(name,"os-pcie")&&!arg&&priority==4&&affinity==1&&task==&owner_tcb);
    return task;
}

/* --- the model ------------------------------------------------------------------------------------------------------ */
static uint64_t now_us;
/* Words outside the port that the service reads or writes: the CCU, the RTC, the PPU and the SERDES subsystem. */
static struct {uintptr_t a;uint32_t v;} words[64];static unsigned nwords;
static uint32_t *word(uintptr_t a)
{
    for(unsigned i=0;i<nwords;++i)if(words[i].a==a)return &words[i].v;
    assert(nwords<64);words[nwords].a=a;words[nwords].v=0;return &words[nwords++].v;
}
static int known(uintptr_t a){for(unsigned i=0;i<nwords;++i)if(words[i].a==a)return 1;return 0;}
static void parents_on(void)
{
    *word(DCXO)=0x10000002u;*word(CCU)=0xf8000000u|95u<<16|95u<<8;*word(PERI0_PLL)=0xfe106300u;
    *word(PERI0_GATE)=PERI0_400_600|PERI0_400_600<<16;*word(PERI0_STATUS)=PERI0_400_600<<16;
    *word(SERDES_AHB)=B(8);*word(SERDES_MBUS)=B(28);*word(S_PPU_BGR)=1;*word(PCK7)=8;*word(PCK7+8)=8;*word(CM_PCIE0)=0x20000;
    *word(SERDES_CFG)=0;*word(SERDES_RESET)=0;*word(ITS_BGR)=0;*word(PCIE_AUX)=0;*word(PCIE_AXI)=0;*word(PCIE_BGR)=0;
    *word(DCXO_SERDES)=0;*word(SUBSYS_PCIE)=0;*word(SUBSYS_DBG)=0;
}
/* The clock registry: SERDES writes need SERDES_COMMON exclusive. */
static a733_clock_mask_t held_shared,held_exclusive;static int clock_held,serdes_exclusive_seen;
/* PD22. */
static int perst_leased,perst_high,pwren_high;static uint64_t perst_low_at,perst_high_at,powered_at;
/* DC1SW2 as the PMIC reports it, and its lease. */
static unsigned rail_enabled=1;static uint32_t rail_uv=3300000;static int rail_held;
/* The port. */
enum { ATTACHED, ABSENT };
static int device=ATTACHED;
static uint64_t ready_after_us;   /* the device answers CRS until this long after PERST# release */
static int lock_fails;
static uint32_t dbi[0x400],atu_regs[2][8],app_ltssm,phy_written,top0,top100,comb1_pipe;
static uint64_t lock_at,training_at,link_at,speed_at;
static int link_speed,speed_target;
static unsigned config_reads,reset_pulses,crs_answers;
static uint64_t first_config_at;
static uint32_t sii_mask,sii_status;
static int controller_live(void)
{return (*word(PCIE_BGR)&PCIE_RESETS)==PCIE_RESETS&&(*word(PCIE_AXI)&B(31))&&(*word(PCIE_AUX)&B(31));}
static int comb1_live(void){return (*word(SUBSYS_PCIE)&(7u<<16))==(7u<<16)&&(*word(DCXO_SERDES)&B(5));}
static void controller_reset(void)
{
    memset(dbi,0,sizeof dbi);memset(atu_regs,0,sizeof atu_regs);app_ltssm=0;sii_mask=sii_status=0;
    dbi[0x34/4]=0x40;dbi[0x40/4]=0x7001;dbi[0x70/4]=0x00420010;dbi[0x7c/4]=0x00000013;dbi[0xa0/4]=0;
    dbi[0x710/4]=0x00070000;dbi[0x80c/4]=0x00000400;dbi[0x8/4]=0x01020300;
    link_at=speed_at=training_at=0;link_speed=0;
}
static void phy_reset(void){phy_written=0;top0=top100=0;lock_at=0;}
static int link_up(void)
{
    if(device!=ATTACHED||!pwren_high||!perst_high||!(app_ltssm&1)||!training_at)return 0;
    if(!link_at&&now_us>=training_at+40000){link_at=training_at+40000;link_speed=1;}
    return link_at!=0;
}
static uint32_t link_status(void)
{
    if(link_up()&&speed_at&&now_us>=speed_at){link_speed=speed_target;speed_at=0;dbi[0x80c/4]&=~B(17);}
    return link_up()?(uint32_t)(link_speed|1u<<4):0;
}
/* --- the NVMe controller ------------------------------------------------------------------------------------------- */
static uint32_t class_revision=0x01080200u,bar_lo,bar_hi;
static uint16_t ep_command;
static unsigned master_requests;
static enum { MATCH, WRONG_SQ, WRONG_CID } completion;
static enum { COMMAND_OK, REFUSE_DECODE, REFUSE_MASTER, LOST_READBACK } command_error;
#define BAR_BYTES 0x4000u
struct mq { uint64_t base; uint32_t size, head, tail, phase, cqid, ien; int live; };
static struct { uint32_t mdts, dstrd, flbas, rtd3e, mqes, stall, to, version, crwmt, ready_delay, no_shutdown;
    uint64_t fail_lba; unsigned fail_flush; } nv={.mqes=63,.fail_lba=UINT64_MAX,.to=20,.version=0x00010400u,.ready_delay=20000};
static struct {
    uint32_t cc, aqa; uint64_t asq, acq, ready_at, shutdown_at;
    struct mq sq[2], cq[2];
    int intx;
} ctl;
static uint64_t enabled_at;
static unsigned commands, io_reads, io_writes, interrupts, shutdowns, bme_off_after_shutdown;
static uint8_t disk[4u<<20];
static int gic_on, notified;
static struct { uint8_t *base; size_t bytes; } allocations[4];
static unsigned live_allocations;
static void nvme_reset(void){memset(&ctl,0,sizeof ctl);ep_command=0;bar_lo=bar_hi=0;}
/* Every address the controller reaches lies in memory the service took, with bus mastering on. */
static void *dma(uint64_t address,size_t bytes)
{
    assert(ep_command&B(2));
    for(unsigned i=0;i<4;++i){
        const uintptr_t b=(uintptr_t)allocations[i].base;
        if(b&&address>=b&&address+bytes<=b+allocations[i].bytes)return (void *)(uintptr_t)address;
    }
    fprintf(stderr,"DMA outside the service's memory %#llx\n",(unsigned long long)address);abort();
}
static unsigned lba_shift(void){return nv.flbas==2?12u:9u;}
/* Level INTx: asserted while an interrupting completion queue holds entries the host has not consumed. The root port
 * latches the Assert_INTA message in the SII status, which interrupts when unmasked and the GIC line is on. */
static void intx_update(void)
{
    int level=0;
    for(unsigned y=0;y<2;++y)if(ctl.cq[y].live&&ctl.cq[y].ien&&ctl.cq[y].head!=ctl.cq[y].tail)level=1;
    if(ep_command&B(10))level=0;
    if(level&&!ctl.intx){sii_status|=B(5);++interrupts;if(gic_on&&(sii_mask&sii_status))os_pcie_irq();}
    ctl.intx=level;
}
static void post(unsigned y,unsigned sqid,uint32_t cid,uint32_t status)
{
    struct mq *q=&ctl.cq[y];
    assert(q->live&&(q->tail+1u)%q->size!=q->head);
    uint32_t *e=dma(q->base+16u*q->tail,16);
    e[0]=e[1]=0;e[2]=ctl.sq[sqid].head|sqid<<16;e[3]=cid|q->phase<<16|status<<17;
    if(completion==WRONG_SQ)e[2]^=1u<<16;
    if(completion==WRONG_CID)e[3]^=1u;
    if(++q->tail==q->size){q->tail=0;q->phase^=1u;}
}
static void identify(uint32_t cns,uint32_t nsid,uint8_t *page)
{
    memset(page,0,4096);
    if(cns==1){
        const uint16_t vid=0x144d;memcpy(page,&vid,2);
        memcpy(page+4,"S123456789          ",20);memcpy(page+24,"Model 1                                 ",40);
        memcpy(page+64,"FW1.0   ",8);page[77]=(uint8_t)nv.mdts;memcpy(page+88,&nv.rtd3e,4);
        const uint32_t nn=1;memcpy(page+516,&nn,4);
        return;
    }
    assert(cns==0&&nsid==1);
    const uint64_t nsze=sizeof disk>>lba_shift();memcpy(page,&nsze,8);
    page[25]=2;page[26]=(uint8_t)nv.flbas;
    const uint32_t lbaf[3]={9u<<16,9u<<16|8u,12u<<16};memcpy(page+128,lbaf,sizeof lbaf);
}
/* Move bytes between the disk and the pages PRP1 and PRP2 describe (NVMe Base 4.3.1), PRP1 page aligned as the service
 * gives it. */
static void transfer(uint64_t prp1,uint64_t prp2,uint8_t *at,size_t bytes,int write)
{
    const size_t pages=(bytes+4095)/4096;
    assert(!(prp1&4095));
    const uint64_t *list=pages>2?dma(prp2,8*(pages-1)):NULL;
    assert(pages<=513&&(pages<=2||!(prp2&4095)));
    for(size_t i=0;i<pages;++i){
        const uint64_t page=i==0?prp1:pages==2?prp2:list[i-1];
        const size_t n=bytes-4096*i<4096?bytes-4096*i:4096;
        uint8_t *m=dma(page,n);
        if(write)memcpy(at+4096*i,m,n);else memcpy(m,at+4096*i,n);
    }
}
static unsigned flushes;
static void execute(unsigned y,const uint32_t *c)
{
    const uint32_t op=c[0]&0xffu,cid=c[0]>>16;
    const uint64_t prp1=c[6]|(uint64_t)c[7]<<32,prp2=c[8]|(uint64_t)c[9]<<32;
    uint32_t status=0;
    ++commands;
    if(y==0)switch(op){
    case 0x06:identify(c[10]&0xffu,c[1],dma(prp1,4096));break;
    case 0x09:assert((c[10]&0xffu)==7&&c[11]==0);break;
    case 0x05:assert((c[10]&0xffffu)==1&&(c[10]>>16)<=nv.mqes&&(c[11]&1u)&&!(prp1&4095));
        ctl.cq[1]=(struct mq){prp1,(c[10]>>16)+1u,0,0,1,0,c[11]>>1&1u,1};(void)dma(prp1,16u*ctl.cq[1].size);break;
    case 0x01:assert((c[10]&0xffffu)==1&&(c[10]>>16)<=nv.mqes&&(c[11]&1u)&&c[11]>>16==1&&ctl.cq[1].live&&!(prp1&4095));
        ctl.sq[1]=(struct mq){prp1,(c[10]>>16)+1u,0,0,0,1,0,1};(void)dma(prp1,64u*ctl.sq[1].size);break;
    case 0x00:assert(c[10]==1&&ctl.sq[1].live);ctl.sq[1].live=0;break;
    case 0x04:assert(c[10]==1&&ctl.cq[1].live&&!ctl.sq[1].live);ctl.cq[1].live=0;break;   /* its SQ deleted first */
    default:abort();
    }else if(op==0x00){assert(c[1]==1);++flushes;if(nv.fail_flush)status=0x6;
    }else{
        assert((op==0x01||op==0x02)&&c[1]==1);
        const uint64_t slba=c[10]|(uint64_t)c[11]<<32;const uint32_t nlb=(c[12]&0xffffu)+1u;
        const size_t bytes=(size_t)nlb<<lba_shift();
        assert(slba+nlb<=sizeof disk>>lba_shift()&&(!nv.mdts||bytes<=(size_t)4096<<nv.mdts));
        if(nv.fail_lba>=slba&&nv.fail_lba<slba+nlb)status=0x281;          /* unrecovered read error */
        else transfer(prp1,prp2,disk+(slba<<lba_shift()),bytes,op==0x01);
        if(op==0x01)++io_writes;else ++io_reads;
    }
    post(y==0?0:ctl.sq[y].cqid,y,cid,status);
}
static uint32_t controller_rd(unsigned r)
{
    const uint64_t cap=nv.mqes|1u<<16|nv.to<<24|(uint64_t)nv.dstrd<<32|(uint64_t)1<<37;
    switch(r){
    case 0x00:return (uint32_t)cap;
    case 0x04:return (uint32_t)(cap>>32);
    case 0x08:return nv.version;
    case 0x68:assert(nv.version>=0x00020000u);return nv.crwmt;
    case 0x14:return ctl.cc;
    case 0x1c:return ((ctl.cc&1u)&&now_us>=ctl.ready_at)|(ctl.shutdown_at?(now_us>=ctl.shutdown_at?2u:1u)<<2:0u);
    default:abort();
    }
}
static void controller_wr(unsigned r,uint32_t v)
{
    if(r>=0x24&&r<=0x34)assert(ep_command==B(1));  /* All admin queue registers precede bus mastering. */
    if(r>=0x1000){
        const unsigned stride=4u<<nv.dstrd,i=(r-0x1000u)/stride,y=i/2;
        assert(!((r-0x1000u)%stride)&&y<2);
        if(i&1){struct mq *q=&ctl.cq[y];assert(q->live&&v<q->size);q->head=v;}
        else{
            struct mq *q=&ctl.sq[y];assert(q->live&&v<q->size);q->tail=v;
            while(!nv.stall&&q->head!=q->tail){
                const uint32_t *c=dma(q->base+64u*q->head,64);
                q->head=(q->head+1u)%q->size;
                execute(y,c);
            }
        }
        intx_update();return;
    }
    switch(r){
    case 0x14:
        if((v&1u)&&!(ctl.cc&1u)){
            /* Enable: from RDY clear, with the admin queues set and the entry sizes and page size the service uses. */
            assert(!(controller_rd(0x1c)&1u)&&(v&0x00ff0000u)==0x00460000u&&!(v&0x3f80u)&&ctl.asq&&ctl.acq);
            ctl.sq[0]=(struct mq){ctl.asq,(ctl.aqa&0xfffu)+1u,0,0,0,0,0,1};
            ctl.cq[0]=(struct mq){ctl.acq,(ctl.aqa>>16&0xfffu)+1u,0,0,1,0,1,1};
            (void)dma(ctl.asq,64u*ctl.sq[0].size);(void)dma(ctl.acq,16u*ctl.cq[0].size);
            enabled_at=now_us;ctl.ready_at=now_us+nv.ready_delay;
        }
        if(!(v&1u)){const uint32_t aqa=ctl.aqa;const uint64_t asq=ctl.asq,acq=ctl.acq;memset(&ctl,0,sizeof ctl);
            ctl.aqa=aqa;ctl.asq=asq;ctl.acq=acq;}
        if((v>>14&3u)==1u&&!ctl.shutdown_at){
            assert(ctl.cc&1u);assert(!ctl.sq[1].live||nv.stall||completion!=MATCH);
            ctl.shutdown_at=nv.no_shutdown?UINT64_MAX:now_us+3000;++shutdowns;
        }
        ctl.cc=v;return;
    case 0x24:assert(!(ctl.cc&1u));ctl.aqa=v;return;
    case 0x28:assert(!(ctl.cc&1u)&&!(v&4095));ctl.asq=v;return;
    case 0x2c:assert(!v);return;
    case 0x30:assert(!(ctl.cc&1u)&&!(v&4095));ctl.acq=v;return;
    case 0x34:assert(!v);return;
    default:abort();
    }
}
static int in_bar(uintptr_t a)
{
    if(a<MEM||a>=MEM+MEM_BYTES)return 0;
    assert(command_error!=LOST_READBACK||!(ep_command&B(2)));
    assert(atu_regs[1][1]&ATU_ENABLE);
    assert(device==ATTACHED&&perst_high&&(ep_command&B(1))&&!bar_hi&&a>=(bar_lo&~15u)&&a<(bar_lo&~15u)+BAR_BYTES);
    return 1;
}
static void config_wr(unsigned offset,uint32_t v)
{
    assert(device==ATTACHED&&perst_high&&(atu_regs[0][5]==BUS1));
    if(offset==0x10||offset==0x14)assert(!(ep_command&B(1)));         /* BARs change with decode off */
    if(offset==0x10)bar_lo=v;else if(offset==0x14)bar_hi=v;else abort();
}
static uint32_t endpoint(unsigned function,unsigned offset)
{
    assert(device==ATTACHED&&link_up()&&perst_high);
    assert(atu_regs[0][1]&ATU_ENABLE);assert(atu_regs[0][0]==ATU_CFG0&&atu_regs[0][2]==CFG&&atu_regs[0][4]==CFG+4095);
    assert(atu_regs[0][5]==(BUS1|function<<16));
    /* PCIe Base 6.6.1: 100 ms after training (the speed change included) before the first request. */
    assert(now_us>=link_at+100000&&!speed_at);
    if(!config_reads++)first_config_at=now_us;
    if(now_us<perst_high_at+ready_after_us){++crs_answers;return offset?0:0xffff0001u;}
    switch(offset){
    case 0x00:return 0xa808144du;
    case 0x04:
        if(command_error==LOST_READBACK&&(ep_command&B(2)))return UINT32_MAX;
        return B(20)|ep_command;   /* Status advertises a capabilities list. */
    case 0x08:return class_revision;
    case 0x10:return (bar_lo&~(BAR_BYTES-1u))|4u;     /* 64-bit memory BAR, not prefetchable */
    case 0x14:return bar_hi;
    case 0x3c:return 0x100u;                           /* INTA */
    case 0x0c:return 0x00000010u;
    case 0x34:return 0x40u;
    case 0x40:return 0x00020010u;
    case 0x44:return 0x10008fc0u;
    default:return 0;
    }
}
uint32_t os_owner_rd(uintptr_t a)
{
    if(a>=DBI&&a<DBI+sizeof dbi){
        assert(controller_live());
        if(a==DBI+0x70+0x10)return link_status()<<16|(dbi[0x80/4]&0xffff);
        if(a==DBI+0x80c){(void)link_status();return dbi[0x80c/4];}
        return dbi[(a-DBI)/4];
    }
    if(a>=ATU&&a<ATU+0x400){assert(controller_live());return atu_regs[(a-ATU)/0x200][((a-ATU)%0x200)/4];}
    if(a==LTSSM){assert(controller_live());return app_ltssm;}
    if(a==LINK){assert(controller_live());return link_up()?3u:0u;}
    if(a==SII_STATUS){assert(controller_live());return sii_status;}
    if(a==SII_MASK){assert(controller_live());return sii_mask;}
    if(in_bar(a))return controller_rd((unsigned)(a-(bar_lo&~15u)));
    if(a==A733_PCIE_PHY_LOCK){
        assert(comb1_live());
        return lock_at&&now_us>=lock_at;
    }
    if(a==COMB1_TOP){assert(comb1_live());return top0;}
    if(a==COMB1_TOP+0x100){assert(comb1_live());return top100;}
    if(a>=0x06c02000&&a<0x06cc0000){assert(comb1_live());return 0;}
    if(a>=CFG&&a<CFG+4096)return endpoint((atu_regs[0][5]>>16)&7,(unsigned)(a-CFG));
    assert(known(a));
    return *word(a);
}
static unsigned table_index;
void os_owner_wr(uintptr_t a,uint32_t v)
{
    if(a>=DBI&&a<DBI+sizeof dbi){
        assert(controller_live());
        const unsigned i=(unsigned)(a-DBI)/4;
        /* Read-only words take a write only with DBI_RO_WR_EN. */
        if(a==DBI+0x70+0x0c)assert(dbi[0x8bc/4]&1);
        if(a==DBI+0x80c&&(v&B(17))&&!(dbi[i]&B(17))&&link_up()){speed_at=now_us+5000;speed_target=(int)(dbi[0xa0/4]&15);}
        dbi[i]=v;return;
    }
    if(a>=ATU&&a<ATU+0x400){
        assert(controller_live());
        const unsigned r=(unsigned)(a-ATU)/0x200,i=((unsigned)(a-ATU)%0x200)/4;
        if(i!=1)assert(!(atu_regs[r][1]&ATU_ENABLE));    /* a region changes only while disabled */
        atu_regs[r][i]=v;return;
    }
    if(a==LTSSM){
        assert(controller_live());
        if(v&1&&!(app_ltssm&1)){assert(perst_high);assert((v&0xf0)==0x40);training_at=now_us;}
        app_ltssm=v;return;
    }
    if(a==COMB1_PIPE){assert(comb1_live());comb1_pipe=v;return;}
    if(a==SII_STATUS){assert(controller_live());sii_status&=~v;return;}
    if(a==SII_MASK){assert(controller_live());sii_mask=v;return;}
    if(in_bar(a)){controller_wr((unsigned)(a-(bar_lo&~15u)),v);return;}
    if(a>=CFG&&a<CFG+4096){config_wr((unsigned)(a-CFG),v);return;}
    if(a>=0x06c02000&&a<0x06cc0000){
        assert(comb1_live()&&!perst_high&&controller_live());
        if(a==COMB1_TOP)top0=v;
        if(a==COMB1_TOP+0x100)top100=v;
        /* A stop puts the PHY back in reset: its two reset bits cleared, outside the table. */
        if((a==COMB1_TOP||a==COMB1_TOP+0x100)&&!(v&1)&&table_index>=a733_pcie_phy_sequence_count){lock_at=0;return;}
        /* The table in order: every entry of the sequence, then (after the lock) the finishing ones. */
        if(table_index<a733_pcie_phy_sequence_count){
            assert(a==a733_pcie_phy_sequence[table_index].address&&a733_pcie_phy_sequence[table_index].width==4);
            assert(comb1_pipe==1);
            /* The lock as the board measured it (0.3 to 0.75 ms; apps/os/pcie.c). */
            if(++table_index==a733_pcie_phy_sequence_count&&!lock_fails)lock_at=now_us+600;
        }else{
            assert(lock_at&&now_us>=lock_at);
            assert(a==a733_pcie_phy_finish[table_index-a733_pcie_phy_sequence_count].address);
            ++table_index;
        }
        ++phy_written;return;
    }
    fprintf(stderr,"write %#lx\n",(unsigned long)a);abort();
}
uint16_t os_owner_rd16(uintptr_t a)
{
    if(a>=DBI&&a<DBI+sizeof dbi){assert(controller_live());return (uint16_t)(dbi[(a-DBI)/4]>>(8*(a&2)));}
    assert(a>=0x06ca0000&&a<0x06cc0000&&comb1_live());
    return 0;
}
void os_owner_wr16(uintptr_t a,uint16_t v)
{
    if(a==CFG+4){
        assert(device==ATTACHED&&perst_high&&atu_regs[0][5]==BUS1);
        if(v&B(2)){
            assert(ep_command==B(1)&&!ctl.cc&&ctl.aqa==0x10001u&&ctl.asq&&ctl.acq);
            ++master_requests;
            if(command_error==REFUSE_MASTER)return;
        }
        if(v==B(1)&&command_error==REFUSE_DECODE)return;
        /* Bus mastering ends only after the controller has shut down (or its shutdown wait passed), or when it is not ready. */
        if((ep_command&B(2))&&!(v&B(2))){assert(!(controller_rd(0x1c)&1u)||(ctl.shutdown_at&&(now_us>=ctl.shutdown_at||nv.no_shutdown)));
            bme_off_after_shutdown+=ctl.shutdown_at!=0;}
        ep_command=v;intx_update();return;
    }
    if(a>=DBI&&a<DBI+sizeof dbi){
        assert(controller_live());
        if(a==DBI+0x0a)assert(dbi[0x8bc/4]&1);
        uint32_t *w=&dbi[(a-DBI)/4];const unsigned s=8*(unsigned)(a&2);
        *w=(*w&~(UINT32_C(0xffff)<<s))|(uint32_t)v<<s;return;
    }
    assert(a>=0x06ca0000&&a<0x06cc0000&&comb1_live()&&!perst_high);
    if(table_index<a733_pcie_phy_sequence_count){
        assert(a==a733_pcie_phy_sequence[table_index].address&&a733_pcie_phy_sequence[table_index].width==2);
        ++table_index;
    }else{
        assert(lock_at&&now_us>=lock_at&&a==a733_pcie_phy_finish[table_index-a733_pcie_phy_sequence_count].address);
        ++table_index;
    }
    ++phy_written;
}
/* A one-shot failure exposes any retry within the same close or on a later call. */
enum stop_error { NO_ERROR, DISABLE_IRQ, ASSERT_PERST, RESET_PORT, RELEASE_PINS, RELEASE_CLOCK, RELEASE_RAIL };
static enum stop_error pending;
static int inject(enum stop_error error)
{
    if(pending!=error)return 0;
    pending=NO_ERROR;
    return 1;
}
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    assert(known(a));
    uint32_t *w=word(a);const uint32_t next=(*w&~mask)|(value&mask);
    if(a==SERDES_CFG||a==SERDES_RESET){
        assert(held_exclusive&A733_CLOCK_SERDES_COMMON);serdes_exclusive_seen=1;
        if(a==SERDES_CFG&&(next&B(31)))assert((*word(SERDES_RESET)&B(16))&&(next&SERDES_MASK)==SERDES_100M);
    }
    if(a==PCIE_BGR){
        if(!value&&inject(RESET_PORT))return 0;
        if((*w&PCIE_RESETS)==PCIE_RESETS&&(next&PCIE_RESETS)!=PCIE_RESETS){++reset_pulses;controller_reset();}
        if(!(*w&B(17))&&(next&B(17)))assert(!(*w&B(16)));     /* PCIE0 first, then PWRUP */
    }
    if((a==PCIE_AUX||a==PCIE_AXI)&&(next&B(31)))assert((*word(PCIE_BGR)&PCIE_RESETS)==PCIE_RESETS);
    if(a==PCIE_AXI&&(next&B(31)))assert((next&0x0700001fu)==0x02000000u);
    if(a==SUBSYS_PCIE&&!(next&(7u<<16))){phy_reset();table_index=0;}
    if(a==SUBSYS_PCIE&&(next&(7u<<16)))assert(*word(DCXO_SERDES)&B(5));
    *w=next;return 1;
}
uint64_t os_owner_now_us(void){return now_us;}
void os_owner_sleep_us(uint64_t us){now_us+=us;}
static int disconnect_on_wait,stop_on_wait;
/* Only the NVMe completions wait here: each must have been woken by the port's interrupt. */
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{
    if(stop_on_wait){
        stop_on_wait=0;
        struct os_quiesce *q=&os_pcie_owner.quiesce;
        q->requested=1;
        assert(q->step(q)==OS_QUIESCE_PENDING);
    }
    if(ready(context)){assert(notified);notified=0;return 1;}
    if(disconnect_on_wait)device=ABSENT;
    now_us=until;return ready(context);
}
void os_owner_notify_from_isr(const struct os_owner *o){assert(o==&os_pcie_owner);notified=1;}
void *os_owner_memory_below(uint64_t bytes,uint64_t align,unsigned attributes,uint64_t limit)
{
    assert(align==4096&&attributes==OS_MEMORY_DEVICE&&limit==UINT64_C(1)<<32&&!(bytes&4095));
    void *m=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);
    assert(m!=MAP_FAILED&&(uintptr_t)m+bytes<=limit);
    for(unsigned i=0;i<4;++i)if(!allocations[i].base){allocations[i].base=m;allocations[i].bytes=bytes;++live_allocations;return m;}
    abort();
}
static int data_release_fails;
int os_owner_private_memory_release(void *m)
{
    assert(!perst_high);                               /* the drive is in reset: no DMA can reach it */
    if(data_release_fails&&m==drive.data)return 0;
    for(unsigned i=0;i<4;++i)if(allocations[i].base==m){
        munmap(m,allocations[i].bytes);allocations[i].base=NULL;--live_allocations;return 1;}
    abort();
}
int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    assert(id==OWNER_ID&&!clock_held&&(exclusive&A733_CLOCK_PCIE0)&&(exclusive&A733_CLOCK_COMB1));
    assert(((shared|exclusive)&A733_CLOCK_SERDES_COMMON)&&(shared&A733_CLOCK_USB_PCIE_DOMAIN)&&(shared&A733_CLOCK_PERI0));
    held_shared=shared;held_exclusive=exclusive;clock_held=1;t->id=1;return 1;
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    if(!t->id)return 1;
    assert(clock_held&&!perst_leased&&rail_held);
    if(inject(RELEASE_CLOCK))return 0;
    clock_held=0;held_shared=held_exclusive=0;t->id=0;return 1;
}
int os_owner_pins(uint64_t id,const struct a733_pin_request_banked *r,unsigned n,struct a733_pin_lease_banked *l,int *retained)
{
    assert(id==OWNER_ID&&n==2&&!perst_leased&&clock_held&&rail_held);
    for(unsigned i=0;i<2;++i)
        assert(r[i].bank==A733_PIN_D&&r[i].pin==22u+i&&r[i].desired.function==1&&r[i].output_value==0);
    *retained=0;perst_leased=1;perst_high=pwren_high=0;perst_low_at=now_us;l->id=7;return 1;
}
int os_owner_pins_release(struct a733_pin_lease_banked *l)
{
    if(!l->id)return 1;
    assert(perst_leased&&!perst_high&&!pwren_high&&clock_held&&rail_held);
    if(inject(RELEASE_PINS))return 0;
    perst_leased=0;l->id=0;return 1;
}
int os_owner_pins_write(const struct a733_pin_lease_banked *l,unsigned bank,uint32_t mask,uint32_t levels,uint64_t until)
{
    assert(until==OS_NO_DEADLINE_US);
    assert(l->id==7&&perst_leased&&bank==A733_PIN_D&&(mask==B(22)||mask==B(23))&&!(levels&~mask));
    if(mask==B(23)){
        if(levels){assert(!perst_high&&!pwren_high);pwren_high=1;powered_at=now_us;}
        else{assert(!perst_high);pwren_high=0;}                     /* PERST# first, then the power */
        return 1;
    }
    if(levels){
        /* PCIe CEM T_PVPERL: 100 ms of slot power before PERST# rises. */
        assert(pwren_high&&now_us>=powered_at+100000);
        /* PERST# rises 100 ms after the PLL locked, with the PHY and the root port set up and training still off. */
        assert(!perst_high&&lock_at&&now_us>=lock_at+100000&&table_index==a733_pcie_phy_sequence_count+a733_pcie_phy_finish_count);
        assert(!(app_ltssm&1)&&(dbi[0x18/4]&0xffffff)==0x010100);
        perst_high=1;perst_high_at=now_us;
    }else{
        if(perst_high&&inject(ASSERT_PERST))return 0;
        if(perst_high){assert(!ep_command||port.info.fault==F_LINK);perst_low_at=now_us;}
        perst_high=0;training_at=link_at=0;nvme_reset();
    }
    return 1;
}
int os_owner_rail(uint64_t id,unsigned rail,struct a733_rail_token *lease,unsigned *enabled,uint32_t *uv)
{
    assert(id==OWNER_ID&&rail==A733_RAIL_DC1SW2&&!lease->id&&!rail_held&&!clock_held&&!perst_leased);
    rail_held=1;lease->id=3;*enabled=rail_enabled;*uv=rail_uv;return 1;
}
int os_owner_rail_release(struct a733_rail_token *lease)
{
    if(!lease->id)return 1;
    assert(rail_held&&!perst_leased&&!clock_held);
    if(inject(RELEASE_RAIL))return 0;
    rail_held=0;lease->id=0;return 1;
}
int os_owner_gic_enable(const struct gicv3_spi *g){assert(g->intid==184&&g->distributor==0x03400000);gic_on=1;return 1;}
int os_owner_gic_disable(const struct gicv3_spi *g){assert(g->intid==184);if(inject(DISABLE_IRQ))return 0;gic_on=0;return 1;}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&os_pcie_owner&&o->task);return dispatch(op,arg);}
#include "inline-owner.h"
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;++faults;fault_step=step;}
int os_quiesce_requested(const struct os_quiesce *q){return q->requested;}
static enum os_quiesce_result pending_step(struct os_quiesce *q){assert(q->requested);return OS_QUIESCE_PENDING;}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&os_pcie_owner&&who==OS_QUIESCE_PCIE&&service==OS_SERVICE_PCIE);o->quiesce.step=pending_step;return 1;}

/* Everything back in reset with the leases returned. */
static void assert_closed(void)
{
    assert(!clock_held&&!perst_leased&&!perst_high&&!pwren_high&&!rail_held);
    assert(!(*word(PCIE_BGR)&PCIE_RESETS)&&!(*word(PCIE_AUX)&B(31))&&!(*word(PCIE_AXI)&B(31)));
    assert(!(*word(ITS_BGR)&(B(1)|B(16)))&&!(*word(SUBSYS_PCIE)&(7u<<16))&&!(*word(DCXO_SERDES)&B(5)));
}
static void assert_up(const struct ss_pcie_info *i)
{
    assert(i->attached==1&&i->vendor==0x144d&&i->device==0xa808&&i->class_revision==0x01080200u&&i->header_type==0);
    assert(i->speed==3&&i->width==1&&i->target_speed==3&&!i->fault);
    /* The waits check at doubling intervals: each ends within twice the time its condition took (plus the first step). */
    assert(i->link_up_us>=40000&&i->link_up_us<=80100&&i->pll_lock_us>=600&&i->pll_lock_us<=1300);
    /* The root port: bus 1 below it, memory and bus mastering, a PCI bridge, one lane, the memory window. */
    assert((dbi[0x18/4]&0xffffff)==0x010100&&(dbi[1]&0xffff)==0x0106&&(dbi[2]>>16)==0x0604);
    assert((dbi[0x710/4]&0x3f0000)==0x10000&&(dbi[0x80c/4]&0x1ff00)==0x100&&(dbi[0x7c/4]&15)==3&&(dbi[0xa0/4]&15)==3);
    assert(dbi[0x20/4]==0x27f02200u&&!(dbi[0x8bc/4]&1));
    assert(atu_regs[1][0]==ATU_MEM&&atu_regs[1][2]==MEM&&atu_regs[1][4]==MEM+MEM_BYTES-1&&atu_regs[1][5]==MEM&&
        (atu_regs[1][1]&ATU_ENABLE));
    /* The slot powered before the PHY started, and held 100 ms after both before PERST# rose. */
    assert(pwren_high&&rail_held&&powered_at<lock_at&&perst_high_at>=lock_at+100000);
    assert(clock_held&&perst_high&&(*word(SERDES_CFG)&SERDES_MASK)==SERDES_100M&&(*word(SUBSYS_DBG)&B(29))&&comb1_pipe==1);
}

static void nvme_closed(void){assert_closed();assert(!live_allocations&&!gic_on&&!drive.open);}
static void pattern(uint8_t *b,size_t n,unsigned seed){for(size_t i=0;i<n;++i)b[i]=(uint8_t)(i*7u+seed+(i>>9));}
static void nvme_checks(void)
{
    static uint8_t in[5000*512],out[5000*512];
    struct ss_nvme_info ni;
    uint32_t done;

    /* No MDTS limit, 512-byte blocks: a 2 MiB bounce buffer, PRP lists of up to 511 entries. */
    const unsigned before=interrupts;
    assert(ss_nvme_open(1)==1);
    assert(ss_nvme_info(&ni)==1&&!ni.fault&&ni.blocks==8192&&ni.block_bytes==512&&ni.max_blocks==4104&&ni.namespace_id==1);
    assert(ni.queue_entries==2&&ni.vendor==0x144d&&ni.version==0x00010400u&&!memcmp(ni.serial,"S123456789",10));
    assert(!memcmp(ni.model,"Model 1",7)&&!memcmp(ni.firmware,"FW1.0",5));
    assert((bar_lo&~15u)==MEM&&ep_command==0x0006&&gic_on&&(sii_mask&B(5))&&live_allocations==2);
    assert(commands==5&&interrupts-before==5);                 /* identify x2, queues, I/O CQ, I/O SQ: each woke */
    pattern(in,sizeof in,1);
    assert(ss_nvme_write(100,5000,in,&done)==1&&done==5000&&io_writes==2&&!memcmp(disk+100*512,in,sizeof in));
    assert(ss_nvme_read(100,5000,out,&done)==1&&done==5000&&io_reads==2&&!memcmp(out,in,sizeof out));
    assert(ss_nvme_read(101,16,out,&done)==1&&done==16&&!memcmp(out,in+512,16*512));       /* PRP2 a page */
    assert(ss_nvme_read(102,3,out,&done)==1&&done==3&&!memcmp(out,in+1024,3*512));         /* PRP1 alone */
    assert(ss_nvme_read(8191,2,out,&done)==-1&&done==0);
    assert(ss_nvme_read(8192,1,out,&done)==-1&&done==0);
    assert(ss_nvme_read(0,0,out,&done)==-1&&done==0);
    assert(ss_nvme_write(100,1,in,NULL)==-1);
    done=1;
    assert(ss_nvme_write(100,1,NULL,&done)==-1&&done==0);
    nv.fail_lba=7;
    assert(ss_nvme_read(0,8,out,&done)==-1&&done==0&&ss_nvme_info(&ni)==1&&ni.status==0x281&&ni.fault==N_COMMAND);
    nv.fail_lba=UINT64_MAX;
    assert(ss_nvme_read(100,1,out,&done)==1&&done==1&&!memcmp(out,in,512)&&last_extra==IO_US+drive.shutdown_us);
    assert(ss_pcie_open()==-1);                                   /* the port is the drive's while it is open */
    assert(commands==io_reads+io_writes+5&&interrupts-before==commands);
    assert(ss_nvme_flush()==1&&flushes==1);
    nv.fail_flush=1;assert(ss_nvme_flush()==-1&&flushes==2&&ss_nvme_info(&ni)==1&&ni.status==6);nv.fail_flush=0;
    unsigned s=shutdowns,b=bme_off_after_shutdown;
    assert(ss_nvme_close()==1&&shutdowns==s+1&&bme_off_after_shutdown==b+1);nvme_closed();
    assert(ss_nvme_read(0,1,out,&done)==-1&&done==0&&ss_nvme_flush()==-1&&ss_nvme_close()==1);

    /* MDTS 1 (8 KiB), 4 KiB blocks, doorbell stride 8, no RTD3E: five blocks in three commands. Opening an open drive
     * shuts it down first; ss_pcie_close closes the drive with the port. */
    nv.mdts=1;nv.dstrd=1;nv.flbas=2;
    assert(ss_nvme_open(1)==1&&ss_nvme_info(&ni)==1&&ni.block_bytes==4096&&ni.max_blocks==2&&ni.blocks==1024);
    io_reads=0;
    assert(ss_nvme_read(3,5,out,&done)==1&&done==5&&io_reads==3&&!memcmp(out,disk+3*4096,5*4096));
    assert(last_extra==3u*IO_US+drive.shutdown_us);
    assert(ss_nvme_read(0,UINT32_MAX,out,&done)==-1&&!done);
    assert(last_extra==(UINT64_C(1)<<31)*IO_US+drive.shutdown_us);
    /* Commands cover LBAs 3–4, 5–6 and 7. Fail the middle command. */
    nv.fail_lba=5;
    unsigned cmd=commands,irq=interrupts;
    assert(ss_nvme_write(3,5,in,&done)==-1&&done==2);
    assert(commands-cmd==2&&interrupts-irq==2&&!memcmp(disk+3*4096,in,2*4096));
    printf("write: %u commands, %u interrupts, request %zu bytes, %u blocks confirmed\n",
           commands-cmd,interrupts-irq,sizeof(struct request),done);
    memset(out,0xa5,5*4096);
    cmd=commands;irq=interrupts;
    done=0;
    assert(ss_nvme_read(3,5,out,&done)==-1&&done==2);
    assert(commands-cmd==2&&interrupts-irq==2&&!memcmp(out,in,2*4096));
    for(unsigned i=2*4096;i<5*4096;++i)assert(out[i]==0xa5);
    printf("read: %u commands, %u interrupts, request %zu bytes, %u blocks confirmed\n",
           commands-cmd,interrupts-irq,sizeof(struct request),done);
    nv.fail_lba=UINT64_MAX;
    struct request stale={.generation=active.generation,.blocks=1,.write=1,.data=in};
    s=shutdowns;
    assert(ss_nvme_open(1)==1&&shutdowns==s+1&&live_allocations==2);
    assert(last_extra==2ull*ADMIN_US+drive.shutdown_us+255000000u+5u*ADMIN_US+UINT32_MAX);
    cmd=commands;
    assert(dispatch(OS_NVME_IO,&stale)==-1&&!stale.done&&commands==cmd);
    assert(ss_pcie_close()==1&&shutdowns==s+2);nvme_closed();
    nv.mdts=0;nv.dstrd=0;nv.flbas=0;

    /* Refusals, each leaving the port in reset and the memory returned. */
    class_revision=0x02000000u;
    assert(ss_nvme_open(1)==-1&&ss_nvme_info(&ni)==1&&ni.fault==N_CLASS);nvme_closed();
    class_revision=0x01080200u;
    nv.flbas=1;
    assert(ss_nvme_open(1)==-1&&ss_nvme_info(&ni)==1&&ni.fault==N_FORMAT);nvme_closed();
    nv.flbas=0;
    nv.rtd3e=UINT32_MAX;nv.no_shutdown=1;
    const uint64_t failed_start=now_us;
    assert(ss_nvme_open(2)==-1&&ss_nvme_info(&ni)==1&&ni.fault==N_NAMESPACE);nvme_closed();
    assert(now_us-failed_start>=UINT32_MAX&&now_us-failed_start<=last_extra+PCIE_BOUND_US);
    nv.rtd3e=0;nv.no_shutdown=0;
    nv.mqes=0;
    assert(ss_nvme_open(1)==-1&&ss_nvme_info(&ni)==1&&ni.fault==N_CAP);nvme_closed();
    nv.mqes=63;
    device=ABSENT;
    assert(ss_nvme_open(1)==0);nvme_closed();
    device=ATTACHED;

    /* A different command completed. Neither copy data nor submit another command until reset. */
    for(unsigned error=WRONG_SQ;error<=WRONG_CID;++error){
        assert(ss_nvme_open(1)==1);
        completion=error;
        memset(out,0xa5,512);
        cmd=commands;
        assert(ss_nvme_read(0,1,out,&done)==-1&&done==0&&commands==cmd+1);
        assert(ss_nvme_info(&ni)==1&&ni.fault==N_COMPLETION);
        for(unsigned i=0;i<512;++i)assert(out[i]==0xa5);
        nvme_closed();
        completion=MATCH;
    }

    /* A lost link stays unusable even if the device reappears with stale queues. */
    assert(ss_nvme_open(1)==1);
    device=ABSENT;
    uint32_t value;
    assert(ss_pcie_config_read(0,0,&value)==-1);
    device=ATTACHED;
    cmd=commands;
    assert(ss_nvme_read(0,1,out,&done)==-1&&done==0&&commands==cmd);
    assert(port.info.fault==F_LINK&&!port.info.attached&&drive.info.fault==N_PORT);
    nvme_closed();

    /* A drive that stops answering: the command's bound passes, the drive is shut down and the port reset. */
    assert(ss_nvme_open(1)==1);
    nv.no_shutdown=1;nv.stall=1;const uint64_t t=now_us;
    assert(ss_nvme_read(0,1,out,&done)==-1&&done==0&&now_us-t>=IO_US&&ss_nvme_info(&ni)==1&&ni.fault==N_TIMEOUT);nvme_closed();
    assert(last_extra==IO_US+SHUTDOWN_UNREPORTED_US&&now_us-t==last_extra);
    nv.no_shutdown=0;nv.stall=0;
    /* An admin command that never completes: 10 s, then the open is refused. */
    nv.stall=1;const uint64_t a=now_us;
    assert(ss_nvme_open(1)==-1&&now_us-a>=ADMIN_US&&ss_nvme_info(&ni)==1&&ni.fault==N_TIMEOUT);nvme_closed();
    nv.stall=0;

    /* A revision 2.0 controller ready after 1.5 s: CAP.TO says 0.5 s, CRTO.CRWMT 2 s, and the enable waits for CRWMT. A
     * revision 1.4 controller with the same CAP.TO is refused at 0.5 s. */
    nv.to=1;nv.ready_delay=1500000;nv.version=0x00020000u;nv.crwmt=4u|1u<<16;
    assert(ss_nvme_open(1)==1&&ss_nvme_close()==1);nvme_closed();
    nv.version=0x00010400u;
    assert(ss_nvme_open(1)==-1&&ss_nvme_info(&ni)==1&&ni.fault==N_ENABLE);nvme_closed();
    /* CRWMT can extend the enable beyond CAP.TO up to the owner's 127.5 s limit.
     * Ready at the deadline succeeds. A drive ready one microsecond later times out. */
    nv.version=0x00020000u;nv.to=1;nv.crwmt=255;nv.ready_delay=127500000u;
    assert(ss_nvme_open(1)==1&&now_us-enabled_at==127500000u);
    assert(last_extra==2ull*127500000u+5u*ADMIN_US+UINT32_MAX);
    assert(ss_nvme_close()==1);nvme_closed();
    ++nv.ready_delay;
    assert(ss_nvme_open(1)==-1&&now_us-enabled_at==127500000u);
    assert(ss_nvme_info(&ni)==1&&ni.fault==N_ENABLE);nvme_closed();

    /* Refuse the first unsupported interval and the largest (which overflows 32-bit microseconds)
     * before enabling even a controller that would report ready immediately. */
    nv.to=255;nv.ready_delay=0;
    const unsigned submitted=commands,requests=master_requests;
    const uint32_t unsupported[]={256,65535};
    for(unsigned i=0;i<sizeof unsupported/sizeof unsupported[0];++i){
        nv.crwmt=unsupported[i];enabled_at=0;
        assert(ss_nvme_open(1)==-1&&!enabled_at&&commands==submitted&&master_requests==requests);
        assert(ss_nvme_info(&ni)==1&&ni.fault==N_CAP&&ni.fault_detail==nv.crwmt);nvme_closed();
    }
    nv.version=0x00010400u;nv.to=20;nv.ready_delay=20000;nv.crwmt=0;

    /* A refused command or missing readback must stop before CC.EN. The next open can reuse the port. */
    const uint16_t readback[]={0,B(1),UINT16_MAX};
    for(command_error=REFUSE_DECODE;command_error<=LOST_READBACK;++command_error){
        const unsigned before_master=master_requests;
        assert(ss_nvme_open(1)==-1&&!enabled_at&&commands==submitted);
        assert(master_requests==before_master+(command_error!=REFUSE_DECODE));
        assert(ss_nvme_info(&ni)==1&&ni.fault==N_PCI_COMMAND&&ni.fault_detail==readback[command_error-REFUSE_DECODE]);
        nvme_closed();
    }
    command_error=COMMAND_OK;

    /* A shutdown that never completes: RTD3E, or 1 s when the drive reports none (NVMe Base 2.0e 3.6); the port is put
     * in reset and the memory returned all the same. */
    for(unsigned r=0;r<2;++r){
        nv.rtd3e=r?2000000u:0u;
        assert(ss_nvme_open(1)==1);
        nv.no_shutdown=1;const uint64_t s0=now_us;
        assert(ss_nvme_close()==-1&&now_us-s0>=(r?2000000u:1000000u)&&ss_nvme_info(&ni)==1&&ni.fault==N_SHUTDOWN);
        nvme_closed();nv.no_shutdown=0;
    }
    nv.rtd3e=0;
    assert(ss_nvme_open(1)==1&&ss_nvme_read(100,1,out,&done)==1&&done==1&&!memcmp(out,in,512)&&ss_nvme_close()==1);nvme_closed();
}

/* Each terminal fault starts with the same closed service. A child keeps its
 * leases and mappings until exit, just as the owner keeps them until reboot. */
enum session { PORT_ONLY, DRIVE, EMPTY_SLOT, LOST_DRIVE };
static void failed_stop(enum session session,enum stop_error error,unsigned step,uint32_t detail)
{
    const pid_t child=fork();
    assert(child>=0);
    if(child){
        int status;
        assert(waitpid(child,&status,0)==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0);
        return;
    }
    nvme_closed();
    assert(!faults&&!pending);
    const int has_drive=session==DRIVE||session==LOST_DRIVE;
    if(session==EMPTY_SLOT)device=ABSENT;
    else if(has_drive)assert(ss_nvme_open(1)==1);
    else assert(ss_pcie_open()==1);
    uint8_t *control=drive.control,*data=drive.data;
    pending=error;
    if(session==LOST_DRIVE){
        /* The link drops with a read outstanding. PERST# fails while bus mastering remains enabled. */
        uint8_t out[512];uint32_t done;
        nv.stall=disconnect_on_wait=1;
        assert(ss_nvme_read(0,1,out,&done)==-1&&done==0);
        assert(device==ABSENT&&drive.info.fault==N_TIMEOUT&&drive.retained&&ep_command==6);
        assert(ctl.sq[1].head!=ctl.sq[1].tail);
    }else assert((session==EMPTY_SLOT?ss_pcie_open():ss_pcie_close())==-1);
    assert(!pending&&faults==1&&fault_step==step&&port.info.fault_detail==detail);
    assert(!port.open&&!drive.open);
    assert(perst_high==(error==DISABLE_IRQ||error==ASSERT_PERST));
    assert(pwren_high==perst_high);
    if(session==DRIVE){
        assert(drive.info.fault==N_PORT&&drive.retained&&control&&data);
        assert(!ep_command&&gic_on==(error==DISABLE_IRQ));
        assert(atomic_load(&port.live)==(unsigned)gic_on&&!!(sii_mask&B(5))==gic_on);
    }

    /* Both opens may have passed owner admission before the fault. */
    uint32_t value;
    struct request queued={.generation=active.generation,.nsid=1};
    assert(dispatch(CALL_OPEN,NULL)==-1&&dispatch(OS_NVME_OPEN,&queued)==-1);
    assert(ss_pcie_open()==-1&&ss_nvme_open(1)==-1&&ss_pcie_config_read(0,0,&value)==-1);
    assert(ss_pcie_close()==-1&&ss_nvme_close()==-1&&close_op(NULL)==-1);
    assert(faults==1&&rail_held&&port.rail.id);
    assert(clock_held==(error!=RELEASE_RAIL)&&!!port.clock.id==clock_held);
    assert(perst_leased==(error!=RELEASE_CLOCK&&error!=RELEASE_RAIL)&&!!port.perst.id==perst_leased);
    assert(live_allocations==(has_drive?2u:0u)&&drive.control==control&&drive.data==data);
    _exit(0);
}

int main(void)
{
    assert(os_pcie_start()==1&&os_pcie_owner.bound_us>=2u*READY_US+2u*PERST_HOLD_US);
    assert(!os_pcie_owner.task&&os_pcie_launch()==1&&os_pcie_owner.task==&owner_tcb);
    struct a733_pin_handoff handoff={0};
    assert(os_pcie_pins(&handoff)==1&&handoff.authorized[A733_PIN_D]==(B(22)|B(23)));
    parents_on();controller_reset();
    struct ss_pcie_info info;

    /* An open that fails starts the service and does not make it ready; a refusal is no fault. */
    lock_fails=1;
    assert(ss_pcie_open()==-1&&owner_starts&&!readied&&!faults);assert_closed();
    lock_fails=0;
    /* A FEL boot: SERDES unset, the port in reset. The open sets SERDES under the exclusive lease and finds the device. */
    assert(ss_pcie_open()==1&&owner_starts&&readied&&serdes_exclusive_seen);
    assert(ss_pcie_info(&info)==1);assert_up(&info);
    assert(held_shared&A733_CLOCK_SERDES_COMMON);           /* shared again after setting it */
    assert(first_config_at>=link_at+100000&&config_reads&&info.ready_us>=info.link_up_us+100000);
    uint32_t v=0;
    assert(ss_pcie_config_read(0,0,&v)==1&&v==0xa808144du);
    assert(ss_pcie_config_read(0,0x40,&v)==1&&v==0x00020010u);
    assert(ss_pcie_config_read(1,0,&v)==-1&&ss_pcie_config_read(0,2,&v)==-1&&ss_pcie_config_read(0,4096,&v)==-1);
    assert(ss_pcie_close()==1);assert_closed();
    assert(ss_pcie_config_read(0,0,&v)==-1&&ss_pcie_close()==1);

    /* Boot (or an earlier open) left the port running: the open resets it and starts again, SERDES adopted shared. */
    assert(ss_pcie_open()==1);
    const unsigned pulses=reset_pulses;serdes_exclusive_seen=0;
    assert(ss_pcie_open()==1&&reset_pulses==pulses+1&&!serdes_exclusive_seen);
    assert(ss_pcie_info(&info)==1);assert_up(&info);
    assert(ss_pcie_close()==1);assert_closed();

    /* A device that answers Configuration Request Retry Status for 300 ms after PERST# release. */
    ready_after_us=300000;crs_answers=0;
    assert(ss_pcie_open()==1&&crs_answers>0);
    assert(ss_pcie_info(&info)==1&&info.ready_us>=300000&&info.ready_us<600000);assert_up(&info);
    /* One that never becomes ready: refused at 1 s after release, with the port back in reset. */
    ready_after_us=2000000;
    assert(ss_pcie_open()==-1);assert_closed();
    assert(ss_pcie_info(&info)==1&&info.fault==F_READY&&!info.attached);
    ready_after_us=0;

    /* Nothing on the connector: 0 after 1 s without a link, no configuration request, everything back in reset. */
    device=ABSENT;config_reads=0;
    const uint64_t before=now_us;
    assert(ss_pcie_open()==0);assert_closed();
    assert(ss_pcie_info(&info)==1&&!info.attached&&!info.fault&&!config_reads);
    assert(now_us-perst_high_at>=1000000&&now_us-before<1300000);
    assert(ss_pcie_config_read(0,0,&v)==-1);
    device=ATTACHED;

    /* A PHY whose PLL never locks: refused, back in reset. */
    lock_fails=1;
    assert(ss_pcie_open()==-1);assert_closed();
    assert(ss_pcie_info(&info)==1&&info.fault==F_PHY);
    lock_fails=0;

    /* Power domain 7 off: refused before any lease or write. */
    *word(PCK7+8)=0;
    assert(ss_pcie_open()==-1&&!clock_held);
    assert(ss_pcie_info(&info)==1&&info.fault==F_PARENT&&info.fault_detail==PCK7);
    *word(PCK7+8)=8;
    assert(ss_pcie_open()==1&&ss_pcie_close()==1);

    /* DC1SW2 off, or at another setpoint than the PD bank's measured 3.3 V: refused before the slot is driven. */
    rail_enabled=0;
    assert(ss_pcie_open()==-1&&ss_pcie_info(&info)==1&&info.fault==F_RAIL&&info.fault_detail==1);assert_closed();
    rail_enabled=1;rail_uv=1800000;
    assert(ss_pcie_open()==-1&&ss_pcie_info(&info)==1&&info.fault==F_RAIL&&info.fault_detail==1800000);assert_closed();
    rail_uv=3300000;

    nvme_checks();
    /* Retry only the allocation that failed to return after a successful port close. */
    assert(ss_nvme_open(1)==1);
    data_release_fails=1;
    assert(ss_nvme_close()==-1&&live_allocations==1&&drive.data&&!drive.control);
    data_release_fails=0;
    assert(ss_nvme_close()==1);nvme_closed();
    failed_stop(PORT_ONLY,DISABLE_IRQ,F_GIC,0);
    failed_stop(DRIVE,DISABLE_IRQ,F_GIC,0);
    failed_stop(DRIVE,ASSERT_PERST,F_PINS,1);
    failed_stop(LOST_DRIVE,ASSERT_PERST,F_LINK,0);
    failed_stop(DRIVE,RESET_PORT,F_RESET,PCIE_BGR);
    failed_stop(DRIVE,RELEASE_PINS,F_CLOSE,1);
    failed_stop(DRIVE,RELEASE_CLOCK,F_CLOSE,2);
    failed_stop(DRIVE,RELEASE_RAIL,F_CLOSE,3);
    failed_stop(EMPTY_SLOT,ASSERT_PERST,F_PINS,1);
    /* Stop during the first of three reads. The original allowance stays in
     * effect until the owner has closed the drive. */
    nv.mdts=1;nv.flbas=2;
    assert(ss_nvme_open(1)==1);
    const unsigned s=shutdowns;
    stop_on_wait=1;
    uint8_t out[5*4096];uint32_t done;
    assert(ss_nvme_read(0,5,out,&done)==1&&done==5&&!stop_on_wait);
    struct os_quiesce *q=&os_pcie_owner.quiesce;
    const uint64_t bound=q->bound_us;
    assert(bound>=3ull*IO_US+2u*ADMIN_US+drive.shutdown_us);
    assert(q->step(q)==OS_QUIESCE_PENDING&&q->bound_us==bound);
    assert(ss_nvme_flush()==-1);
    assert(close_op(NULL)==1&&shutdowns==s+1);nvme_closed();
    assert(close_op(NULL)==1);
    puts("PASS pcie-service");
    return 0;
}
