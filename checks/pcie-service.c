/* Exercise the real PCIe service (apps/os/pcie.c) against a model of the root port, its COMB1 PHY, the clocks, resets and
 * PERST# pin it drives, and a device behind it: the bring-up order from whatever state (PERST# low while the PHY starts
 * and for 100 ms after its PLL locks, training only after PERST# rises), the SERDES clock set under an exclusive lease
 * after a FEL boot, no configuration request before 100 ms after training, readiness retries until 1 s after PERST#
 * release, the identity and link reported, a board with nothing attached, and close. The owner's calls run in line here;
 * the queue itself is apps/os/device-owner.c. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#define SUNSTONE_OS_H
#define vTaskSuspend(t) abort()
enum os_service { OS_SERVICE_PCIE };
static int started, readied;
static int os_service_started(enum os_service s){(void)s;return started;}
static int os_service_open(enum os_service s){(void)s;started=1;return 0;}
static void os_service_ready(enum os_service s){(void)s;readied=1;}
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
#include "../apps/os/pcie.c"

void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
int sunstone_deadline_register(void){return 1;}
void *os_guarded_task_stack(uint32_t words){(void)words;static StackType_t stack[2048];return stack;}
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *task,UBaseType_t affinity)
{
    (void)words;(void)stack;
    assert(!space&&entry==pcie_task&&!strcmp(name,"os-pcie")&&!arg&&priority==4&&affinity==1&&task==&owner_tcb);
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
static int perst_leased,perst_high;static uint64_t perst_low_at,perst_high_at;
/* The port. */
enum { ATTACHED, ABSENT };
static int device=ATTACHED;
static uint64_t ready_after_us;   /* the device answers CRS until this long after PERST# release */
static int lock_fails;
static uint32_t dbi[0x400],atu_regs[2][8],app_ltssm,phy_written,top0,top100,pipe;
static uint64_t lock_at,training_at,link_at,speed_at;
static int link_speed,speed_target;
static unsigned config_reads,reset_pulses,crs_answers;
static uint64_t first_config_at;
static int controller_live(void)
{return (*word(PCIE_BGR)&PCIE_RESETS)==PCIE_RESETS&&(*word(PCIE_AXI)&B(31))&&(*word(PCIE_AUX)&B(31));}
static int comb1_live(void){return (*word(SUBSYS_PCIE)&(7u<<16))==(7u<<16)&&(*word(DCXO_SERDES)&B(5));}
static void controller_reset(void)
{
    memset(dbi,0,sizeof dbi);memset(atu_regs,0,sizeof atu_regs);app_ltssm=0;
    dbi[0x34/4]=0x40;dbi[0x40/4]=0x7001;dbi[0x70/4]=0x00420010;dbi[0x7c/4]=0x00000013;dbi[0xa0/4]=0;
    dbi[0x710/4]=0x00070000;dbi[0x80c/4]=0x00000400;dbi[0x8/4]=0x01020300;
    link_at=speed_at=training_at=0;link_speed=0;
}
static void phy_reset(void){phy_written=0;top0=top100=0;lock_at=0;}
static int link_up(void)
{
    if(device!=ATTACHED||!perst_high||!(app_ltssm&1)||!training_at)return 0;
    if(!link_at&&now_us>=training_at+40000){link_at=training_at+40000;link_speed=1;}
    return link_at!=0;
}
static uint32_t link_status(void)
{
    if(link_up()&&speed_at&&now_us>=speed_at){link_speed=speed_target;speed_at=0;dbi[0x80c/4]&=~B(17);}
    return link_up()?(uint32_t)(link_speed|1u<<4):0;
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
    case 0x08:return 0x01080200u;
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
    if(a==COMB1_PIPE){assert(comb1_live());pipe=v;return;}
    if(a>=0x06c02000&&a<0x06cc0000){
        assert(comb1_live()&&!perst_high&&controller_live());
        if(a==COMB1_TOP)top0=v;
        if(a==COMB1_TOP+0x100)top100=v;
        /* A stop puts the PHY back in reset: its two reset bits cleared, outside the table. */
        if((a==COMB1_TOP||a==COMB1_TOP+0x100)&&!(v&1)&&table_index>=a733_pcie_phy_sequence_count){lock_at=0;return;}
        /* The table in order: every entry of the sequence, then (after the lock) the finishing ones. */
        if(table_index<a733_pcie_phy_sequence_count){
            assert(a==a733_pcie_phy_sequence[table_index].address&&a733_pcie_phy_sequence[table_index].width==4);
            assert(pipe==1);
            if(++table_index==a733_pcie_phy_sequence_count&&!lock_fails)lock_at=now_us+30;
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
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    assert(known(a));
    uint32_t *w=word(a);const uint32_t next=(*w&~mask)|(value&mask);
    if(a==SERDES_CFG||a==SERDES_RESET){
        assert(held_exclusive&A733_CLOCK_SERDES_COMMON);serdes_exclusive_seen=1;
        if(a==SERDES_CFG&&(next&B(31)))assert((*word(SERDES_RESET)&B(16))&&(next&SERDES_MASK)==SERDES_100M);
    }
    if(a==PCIE_BGR){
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
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{if(ready(context))return 1;now_us=until;return ready(context);}
void os_owner_notify_from_isr(const struct os_owner *o){assert(o==&os_pcie_owner);}
int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    assert(id==OWNER_ID&&!clock_held&&(exclusive&A733_CLOCK_PCIE0)&&(exclusive&A733_CLOCK_COMB1));
    assert(((shared|exclusive)&A733_CLOCK_SERDES_COMMON)&&(shared&A733_CLOCK_USB_PCIE_DOMAIN)&&(shared&A733_CLOCK_PERI0));
    held_shared=shared;held_exclusive=exclusive;clock_held=1;t->id=1;return 1;
}
int os_owner_clock_release(struct a733_clock_token *t)
{if(t->id){assert(clock_held);clock_held=0;held_shared=held_exclusive=0;t->id=0;}return 1;}
int os_owner_pins(uint64_t id,const struct a733_pin_request_banked *r,unsigned n,struct a733_pin_lease_banked *l,int *retained)
{
    assert(id==OWNER_ID&&n==1&&r->bank==A733_PIN_D&&r->pin==22&&r->desired.function==1&&r->output_value==0);
    assert(!perst_leased&&clock_held);
    *retained=0;perst_leased=1;perst_high=0;perst_low_at=now_us;l->id=7;return 1;
}
int os_owner_pins_release(struct a733_pin_lease_banked *l)
{if(l->id){assert(perst_leased&&!perst_high);perst_leased=0;l->id=0;}return 1;}
int os_owner_pins_write(const struct a733_pin_lease_banked *l,unsigned bank,uint32_t mask,uint32_t levels)
{
    assert(l->id==7&&perst_leased&&bank==A733_PIN_D&&mask==B(22));
    if(levels){
        /* PERST# rises 100 ms after the PLL locked, with the PHY and the root port set up and training still off. */
        assert(!perst_high&&lock_at&&now_us>=lock_at+100000&&table_index==a733_pcie_phy_sequence_count+a733_pcie_phy_finish_count);
        assert(!(app_ltssm&1)&&(dbi[0x18/4]&0xffffff)==0x010100);
        perst_high=1;perst_high_at=now_us;
    }else{
        if(perst_high)perst_low_at=now_us;
        perst_high=0;training_at=link_at=0;
    }
    return 1;
}
int os_owner_gic_enable(const struct gicv3_spi *g){(void)g;abort();}
int os_owner_gic_disable(const struct gicv3_spi *g){(void)g;return 1;}
int os_owner_call(struct os_owner *o,int (*op)(void *),void *arg){assert(o==&os_pcie_owner&&o->task);return op(arg);}
_Noreturn void os_owner_serve(struct os_owner *o){(void)o;abort();}

/* Everything back in reset with the leases returned. */
static void assert_closed(void)
{
    assert(!clock_held&&!perst_leased&&!perst_high);
    assert(!(*word(PCIE_BGR)&PCIE_RESETS)&&!(*word(PCIE_AUX)&B(31))&&!(*word(PCIE_AXI)&B(31)));
    assert(!(*word(ITS_BGR)&(B(1)|B(16)))&&!(*word(SUBSYS_PCIE)&(7u<<16))&&!(*word(DCXO_SERDES)&B(5)));
}
static void assert_up(const struct ss_pcie_info *i)
{
    assert(i->attached==1&&i->vendor==0x144d&&i->device==0xa808&&i->class_revision==0x01080200u&&i->header_type==0);
    assert(i->speed==3&&i->width==1&&i->target_speed==3&&!i->fault);
    /* The waits check at doubling intervals: each ends within twice the time its condition took (plus the first step). */
    assert(i->link_up_us>=40000&&i->link_up_us<=80100&&i->pll_lock_us>=30&&i->pll_lock_us<=160);
    /* The root port: bus 1 below it, memory and bus mastering, a PCI bridge, one lane, the memory window. */
    assert((dbi[0x18/4]&0xffffff)==0x010100&&(dbi[1]&0xffff)==0x0106&&(dbi[2]>>16)==0x0604);
    assert((dbi[0x710/4]&0x3f0000)==0x10000&&(dbi[0x80c/4]&0x1ff00)==0x100&&(dbi[0x7c/4]&15)==3&&(dbi[0xa0/4]&15)==3);
    assert(dbi[0x20/4]==0x27f02200u&&!(dbi[0x8bc/4]&1));
    assert(atu_regs[1][0]==ATU_MEM&&atu_regs[1][2]==MEM&&atu_regs[1][4]==MEM+MEM_BYTES-1&&atu_regs[1][5]==MEM&&
        (atu_regs[1][1]&ATU_ENABLE));
    assert(clock_held&&perst_high&&(*word(SERDES_CFG)&SERDES_MASK)==SERDES_100M&&(*word(SUBSYS_DBG)&B(29))&&pipe==1);
}

int main(void)
{
    assert(os_pcie_start()==1);
    struct a733_pin_handoff handoff={0};
    assert(os_pcie_pins(&handoff)==1&&handoff.authorized[A733_PIN_D]==B(22));
    parents_on();controller_reset();
    struct ss_pcie_info info;

    /* A FEL boot: SERDES unset, the port in reset. The open sets SERDES under the exclusive lease and finds the device. */
    assert(ss_pcie_open()==1&&started&&readied&&serdes_exclusive_seen);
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
    puts("PASS pcie-service");
    return 0;
}
