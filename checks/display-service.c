/* Exercise the real display service (apps/os/display.c) and the real EDID parser against a model of the HDMI
 * controller, its DDC and PHY I2C masters, the PHY PLL, TCON TV0, the display engine with its register command queue,
 * the CCU words they use and the shared providers (apps/os/display-power.h). The model enforces that no block is
 * touched while it is in reset or ungated, and records the order of the bring-up and teardown. The owner's calls run in
 * line; a TCON field interrupt is delivered at every modelled frame end while the output runs. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"

#define SUNSTONE_OS_H
#define configTICK_RATE_HZ 1000   /* include/FreeRTOSConfig.h; this check's FreeRTOS.h stub has no configuration */
#define vTaskSuspend(t) abort()
#include "sunstone_app.h"
#include "../apps/os/os-services.h"
#define OS_NO_DEADLINE_US (UINT64_MAX/24)
enum os_pck_media_client { OS_PCK_DISPLAY=4 };
static unsigned os_pck_media_client(enum os_pck_media_client r){return 40u+r;}
struct a733_pin_handoff;
static void xTaskNotifyGive(TaskHandle_t task);
#include "../apps/os/display.c"
#include "../apps/os/iommu.h"
#include "../apps/os/owner-memory.h"
#include "aarch64_device_memory.h"
#include "../apps/os/de-sys.c"
/* One model task: the DE_SYS users' mutex is a flag, which no call may find taken. */
static int mutex_taken;
SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *s){return s;}
BaseType_t xSemaphoreTake(SemaphoreHandle_t m,TickType_t t){assert(m&&t==portMAX_DELAY&&!mutex_taken);mutex_taken=1;return pdTRUE;}
BaseType_t xSemaphoreGive(SemaphoreHandle_t m){assert(m&&mutex_taken);mutex_taken=0;return pdTRUE;}
#include "../drivers/display/sunstone_edid.c"

void platform_panic(const char *file,unsigned line){fprintf(stderr,"panic %s:%u\n",file,line);abort();}
TaskHandle_t xTaskGetCurrentTaskHandle(void){return (void *)1;}
int sunstone_deadline_register(void){return 1;}
TaskHandle_t os_guarded_task_create_runtime(TaskFunction_t entry,const char *name,uint32_t words,
    void *arg,UBaseType_t priority,StaticTask_t *task,UBaseType_t affinity,StackType_t **stack)
{
    assert(words==4096&&stack);
    assert(entry==display_task&&!strcmp(name,"os-display")&&!arg&&priority==4&&affinity==1&&task==&owner_tcb);
    return task;
}
static struct sunstone_display_port ports[]={
    {.name="mini-HDMI",.connector=SUNSTONE_DISPLAY_HDMI,.controller=0},
    {.name="TYPEC24",.connector=SUNSTONE_DISPLAY_DP,.controller=0,.lanes=4},
    {.name="LCD",.connector=SUNSTONE_DISPLAY_DSI,.controller=1,.lanes=4,.lane_map={0,1,2,3}}
};
const struct sunstone_board_description *sunstone_board_orangepi_zero3w(void)
{static const struct sunstone_board_description b={.display_ports=ports,.display_port_count=3};return &b;}

/* --- the model ------------------------------------------------------------------------------------------------------ */
static uint64_t now_us;
static uint32_t ccu_w[0x2000/4],tv_w[0x400/4],top_w[0x40/4],phy_w[0x80/4],de_top[0x200/4],ovl_w[0x100/4],bld_w[0x100/4];
static uint32_t sys160,sys164;
static uint8_t hdmi_b[0x8000];
static uint16_t phy_internal[32];
static int hpd_level=1,domain1_on,domain10_on,domain10_requests,domain10_refuse,cldo2_fail,cldo2_reads,gic_enabled,supply_held,supply_count,cleans,maps,attached,foreign_de_sys;
static unsigned de_sys_asserts,de_sys_seq;
static int busy_misses;   /* submissions that found the DE between frames */
static const uint8_t *sink;static unsigned sink_bytes;
static unsigned ddc_reads,hpd_reads,disconnect_after;
static struct a733_clock_token *tokens[4];
/* The DE_SYS users' lease, which apps/os/de-sys.c copies between its own variables, is kept by value. */
static int de_sys_leased;
/* Order of events (sequence numbers; 0 never happened). */
static unsigned domain10_seq,de_opened,vo1_asserts,seq,vo1_assert,vo1_release_seq,de_assert,domain_seq,de_release,de_start,tv_start,unmute,de_stop,detach_seq;
static uint64_t de_stop_us,detach_us;
static uint32_t frame_period=16737;   /* 1650 x 750 / 73.9375 MHz */
static uint64_t next_frame;
static int rcq_pending,hold_rcq,unplug_on_load,fail_detach,fail_clean,hold_blank;
static enum { STOP_OK, MUTE_STUCK, IRQ_STUCK, ROUTE_PARTIAL, PHY_STUCK } stop_fault;
static unsigned stop_failures;
static unsigned submissions,layer_disables,blank_frames,failed_clears;
static unsigned field_irqs,irq_notifications,release_audio;
static int stale_finish,wrong_address,race_frame,missing_frame,lose_timing,notified;
static uint64_t disabled_us;
static unsigned buffer_holds;
static uint32_t command_page[1024] __attribute__((aligned(4096)));
static uint8_t app_memory[16u<<20] __attribute__((aligned(1u<<21)));
static uint8_t more_memory[4][4u<<20] __attribute__((aligned(1u<<21)));
static unsigned app_access=SS_ACCESS_READ|SS_ACCESS_WRITE;
#define CMD_IOVA 0x10000000u
#define APP_IOVA 0x10200000u

static uint32_t *ccu_at(uintptr_t a){assert(a>=CCU&&a<CCU+0x2000&&!(a&3));return &ccu_w[(a-CCU)/4];}
static int vo1_clocked(void)
{
    return (ccu_w[0x168c/4]&0x30001)==0x30001&&(ccu_w[0x1690/4]>>31)&&(ccu_w[0x5c0/4]&16)&&(ccu_w[0x16ec/4]>>16&1)&&
        (ccu_w[0x16cc/4]&0x10001)==0x10001&&domain10_on;
}
/* The VO1 top answers on its own bus gate and resets; the HDMI controller answers only when the top routed TCON TV0's
 * clock to it before its resets were released, and still does (board runs 1797258793203367683-e443d16a, a stall, and
 * 1797259092521154405-97b538b4). */
static int top_clocked(void)
{return (ccu_w[0x5c0/4]&16)&&(ccu_w[0x16ec/4]>>16&1)&&(ccu_w[0x16cc/4]&0x10001)==0x10001&&domain10_on;}
static int hdmi_routed;
static int hdmi_answers(void){return vo1_clocked()&&hdmi_routed&&(top_w[0x20/4]&0x10100000)==0x10100000;}
static int tv_clocked(void){return vo1_clocked()&&(ccu_w[0x1604/4]&0x10001)==0x10001;}
static int de_clocked(void)
{return domain1_on&&(ccu_w[0xa04/4]&0x10001)==0x10001&&(ccu_w[0xa00/4]>>31)&&(ccu_w[0xa74/4]>>16&1);}
static uint32_t *reg(uintptr_t a)
{
    if(a>=TV&&a<TV+0x400){assert(tv_clocked());return &tv_w[(a-TV)/4];}
    if(a>=TOP&&a<TOP+0x40){assert(top_clocked());return &top_w[(a-TOP)/4];}
    if(a>=PHY&&a<PHY+0x80){assert(vo1_clocked());return &phy_w[(a-PHY)/4];}
    if(a>=DE+0x8000&&a<DE+0x8200){assert(de_clocked());return &de_top[(a-DE-0x8000)/4];}
    if(a>=DE+OVL&&a<DE+OVL+0x100){assert(de_clocked());return &ovl_w[(a-DE-OVL)/4];}
    if(a>=DE+BLD&&a<DE+BLD+0x100){assert(de_clocked());return &bld_w[(a-DE-BLD)/4];}
    if(a>=CCU&&a<CCU+0x2000)return ccu_at(a);
    fprintf(stderr,"register %#lx\n",(unsigned long)a);abort();
}
static int phy_locked(void)
{
    static const uint8_t address[6]={6,0x10,0x11,0x19,0x0e,9};
    static const uint16_t low[]={0x0002,0x1142,0x0214,7,0x8160,0x8188};
    static const uint16_t high[]={0x0001,0x2080,0x020a,7,0x8160,0x8188};
    const uint16_t *value=hdmi_b[0x101c]==16?high:low;
    for(unsigned i=0;i<6;++i)if(phy_internal[address[i]]!=value[i])return 0;
    return (hdmi_b[0x3000]&8)&&(phy_w[0x20/4]&0xe8000000)==0xe8000000;
}
uint32_t os_owner_rd(uintptr_t a)
{
    switch(a){
    case DCXO:return UINT32_C(0x10008002);                 /* 26 MHz DCXO, enabled */
    }
    if(a==PHY+0x40){(void)reg(a);return (phy_w[0x20/4]&0xe0000000)==0xe0000000;}
    if(a==DE+0x8144){
        uint32_t *s=reg(a);
        /* Busy while display 1 runs and TCON scans the active lines of a frame. */
        const uint64_t into=now_us+frame_period-next_frame;   /* time into the current frame; the blank is its end */
        const int busy=!hold_blank&&(de_top[0x140/4]&1)&&(tv_w[0x90/4]>>31)&&into<frame_period-669u;
        if(!busy&&(de_top[0x140/4]&1)&&(tv_w[0x90/4]>>31))++busy_misses;
        return (*s&~DE_BUSY)|(busy?DE_BUSY:0);
    }
    return *reg(a);
}
void os_owner_wr(uintptr_t a,uint32_t v)
{
    uint32_t *r=reg(a);
    if(a==TOP+0x20&&stop_fault==ROUTE_PARTIAL){++stop_failures;v|=1u<<20;}
    if(a==PHY+0x20&&stop_fault==PHY_STUCK){++stop_failures;return;}
    if(a==TV+0x04){*r=(v&~UINT32_C(0x5f00))|(*r&v&UINT32_C(0x5f00));return;}   /* flags 14 and 12:8 W0C */
    if(a==DE+0x8144){
        if(stale_finish&&(v&4)){v&=~4u;++failed_clears;}
        *r&=~(v&0xdu);  /* 0, 2, 3 W1C */
        if((v&1)&&race_frame){*r|=1;race_frame=0;}
        return;
    }
    if(a==DE+0x8150&&(v&1)){assert(!rcq_pending&&(os_owner_rd(DE+0x8144)&DE_BUSY));
        ++submissions;rcq_pending=1;}
    if(a==TV+0x90&&(v>>31)&&!(*r>>31)){tv_start=++seq;next_frame=now_us+frame_period;}
    if(a==DE+0x8140&&(v&1)&&!(*r&1))de_start=++seq;
    if(a==DE+0x8140&&!(v&1)&&(*r&1)){de_stop=++seq;de_stop_us=now_us;}
    *r=v;
}
uint8_t os_owner_rd8(uintptr_t a)
{
    assert(a>=HDMI&&a<HDMI+0x8000&&hdmi_answers());
    const unsigned o=(unsigned)(a-HDMI);
    if(o==0x3004){
        ++hpd_reads;
        return (uint8_t)((hpd_level?2:0)|(phy_locked()?1:0));
    }
    return hdmi_b[o];
}
void os_owner_wr8(uintptr_t a,uint8_t v)
{
    assert(a>=HDMI&&a<HDMI+0x8000&&hdmi_answers());
    const unsigned o=(unsigned)(a-HDMI);
    switch(o){
    case 0x105:case 0x108:hdmi_b[o]&=(uint8_t)~v;return;
    case 0x3205:hdmi_b[o]=(v&0xf0)|1;return; /* Hardware supplies CTS[19:16]. */
    case 0x7e04:{
        const unsigned at=(v==2?hdmi_b[0x7e0a]*256u:0u)+hdmi_b[0x7e01];
        assert(hdmi_b[0x7e00]==0x50&&hdmi_b[0x7e08]==0x30&&hdmi_b[0x7e0c]==221&&hdmi_b[0x7e0e]==245);
        if(hpd_level&&sink&&at<sink_bytes){hdmi_b[0x7e03]=sink[at];hdmi_b[0x105]|=2;++ddc_reads;}
        else hdmi_b[0x105]|=1;
        if(ddc_reads==disconnect_after&&disconnect_after)hpd_level=0;
        return;}
    case 0x3026:{
        uint16_t *p=&phy_internal[hdmi_b[0x3021]&31];
        if(v==0x10)*p=(uint16_t)(hdmi_b[0x3022]<<8|hdmi_b[0x3023]);
        else{assert(v==1);hdmi_b[0x3024]=(uint8_t)(*p>>8);hdmi_b[0x3025]=(uint8_t)*p;}
        hdmi_b[0x108]|=2;return;}
    case 0x1018:
        if(stop_fault==MUTE_STUCK){++stop_failures;return;}
        if((v&3)==1&&(hdmi_b[o]&3)!=1)unmute=++seq;
        break;
    }
    hdmi_b[o]=v;
}
static int ccu_stuck,ccu_stuck_de;
int os_owner_update(uintptr_t a,uint32_t mask,uint32_t value)
{
    if(ccu_stuck_de&&a==CCU+0xa04&&(mask&0x10000u)&&!(value&0x10000u))return 0;
    if(ccu_stuck&&a==CCU+0x16cc&&!(value&mask))return 0;   /* VO1's top cannot be put back in reset */
    if(a==SYSCTRL+0x160){sys160=(sys160&~mask)|(value&mask);return 1;}
    if(a==SYSCTRL+0x164){sys164=(sys164&~mask)|(value&mask);return 1;}
    uint32_t *r=ccu_at(a);
    const uint32_t old=*r,next=(old&~mask)|(value&mask);
    const uint32_t o=(uint32_t)(a-CCU);
    /* A reset is asserted only with the block's gates closed; asserting it returns the block's registers to 0. */
    if(o==0x168c&&(old&0x10000)&&!(next&0x10000)){
        assert(!(next&1)&&!(ccu_w[0x1690/4]>>31));memset(hdmi_b,0,sizeof hdmi_b);memset(phy_internal,0,sizeof phy_internal);
        ++vo1_asserts;if(!vo1_assert)vo1_assert=++seq;}
    if(o==0x168c&&!(old&0x10000)&&(next&0x10000)){
        assert(now_us>=10);vo1_release_seq=++seq;hdmi_routed=top_clocked()&&(top_w[0x20/4]&0x10100000)==0x10100000;}
    if(o==0x1604&&(old&0x10000)&&!(next&0x10000)){assert(!(next&1));memset(tv_w,0,sizeof tv_w);}
    if(o==0x16cc&&(old&0x10000)&&!(next&0x10000)){assert(!(next&1));memset(top_w,0,sizeof top_w);memset(phy_w,0,sizeof phy_w);}
    if(o==0xa04&&(old&0x10000)&&!(next&0x10000)){
        assert(!(next&1)&&!(ccu_w[0xa00/4]>>31));
        memset(de_top,0,sizeof de_top);memset(ovl_w,0,sizeof ovl_w);memset(bld_w,0,sizeof bld_w);de_assert=++seq;de_opened=1;}
    if(o==0xa04&&!(old&0x10000)&&(next&0x10000)){assert(domain1_on&&(ccu_w[0xa74/4]&0x10000));de_release=++seq;}
    /* The shared DE_SYS reset: written only under the DE_SYS users' lease, and asserted only by the last user's put
     * (apps/os/de-sys.c), with the DE's gates closed. */
    if(o==0xa74){
        assert(de_sys_leased);
        if((old&0x10000)&&!(next&0x10000)){
            /* Only the helper, under its mutex, with the DE's, the DI's and the G2D's module and bus gates closed. */
            assert(mutex_taken);
            for(unsigned b=0xa00;b<=0xa40;b+=0x20)assert(!(ccu_w[b/4]>>31)&&!(ccu_w[b/4+1]&1));
            ++de_sys_asserts;de_sys_seq=++seq;
        }
    }
    if(o==0xa00&&(mask&0x0700001f))assert(!(old>>31));   /* the divider changes only with the gate off */
    *r=next;return 1;
}
/* Time: frame ends while the output runs apply a submitted queue and raise TCON's field interrupt. */
static void frame_end(void)
{
    if(!missing_frame)de_top[0x144/4]|=1;
    if(disabled_us&&!(ovl_w[0]&1))++blank_frames;
    if(rcq_pending&&!hold_rcq){
        const uint32_t *h=command_page;
        const uint32_t header=de_top[0x154/4];
        assert(header==CMD_IOVA&&de_top[0x158/4]==0&&de_top[0x15c/4]==32);
        assert(h[0]==CMD_IOVA+32&&h[1]==20&&h[2]==1&&h[3]==OVL&&!h[4]&&!h[5]&&!h[6]&&!h[7]);
        if(hdmi_b[0x101c]==16){
            assert((phy_w[0x20/4]&0x7fff00)==0x0f5a00);
            assert(hdmi_b[0x1001]==128&&hdmi_b[0x1002]==7&&hdmi_b[0x1007]==45&&hdmi_b[0x1008]==88);
            assert(tv_w[0x9c/4]==(1919u<<16|1079u)&&tv_w[0xa0/4]==(2199u<<16|191u)&&tv_w[0x98/4]==2250);
            assert(h[9]==(1919u|1079u<<16)&&h[9]==de_top[0x148/4]&&h[11]==7680);
        }
        for(unsigned i=0;i<5;++i)ovl_w[i]=h[8+i];
        if(wrong_address)ovl_w[4]^=4;
        if(unplug_on_load){hpd_level=0;unplug_on_load=0;}
        if(!(h[8]&1)){++layer_disables;disabled_us=now_us;blank_frames=0;}
        de_top[0x144/4]|=DE_FINISH;de_top[0x150/4]&=~1u;rcq_pending=0;
    }
    if((tv_w[0x04/4]&TV_VB_EN)&&gic_enabled){++field_irqs;tv_w[0x04/4]|=TV_VB_FLAG;os_display_irq();}
}
static void advance(uint64_t to)
{
    while(!lose_timing&&(tv_w[0x90/4]>>31)&&tv_clocked()&&next_frame<=to){now_us=next_frame;next_frame+=frame_period;frame_end();}
    if(to>now_us)now_us=to;
}
uint64_t os_owner_now_us(void){return now_us;}
void os_owner_sleep_us(uint64_t us)
{
    advance(now_us+us);
    notified=0;
}
int os_owner_wait(int (*ready)(void *),void *context,uint64_t until)
{
    assert(atomic_load(&hd.wake)==(ready!=audio_idle));
    for(;;){
        if(ready(context))return 1;
        if(now_us>=until)return 0;
        if(notified){notified=0;continue;}
        while(!notified&&now_us<until){
            if(release_audio){
                assert(ready==audio_idle&&lose_timing);
                release_audio=0;
                advance(now_us+100);
                assert(os_display_audio_stop()==1&&notified);
                continue;
            }
            const uint64_t to=!lose_timing&&(tv_w[0x90/4]>>31)&&tv_clocked()&&next_frame>now_us&&next_frame<=until?next_frame:until;
            advance(to);
        }
        notified=0;
    }
}
static void xTaskNotifyGive(TaskHandle_t task)
{
    assert(task==owner.task);
    notified=1;
}
void os_owner_notify_from_isr(const struct os_owner *o)
{
    assert(o==&owner);
    ++irq_notifications;
    notified=1;
}
int os_owner_clock(uint64_t id,a733_clock_mask_t shared,a733_clock_mask_t exclusive,struct a733_clock_token *t)
{
    assert(!t->id);
    /* The DE_SYS users' one lease (apps/os/de-sys.c), refused while a registry client that is not a user holds it. */
    if(id==DE_SYS_OWNER){
        assert(exclusive==A733_CLOCK_DE_SYS&&!shared&&!de_sys_leased);
        if(foreign_de_sys)return 0;
        de_sys_leased=1;*t=(struct a733_clock_token){.id=9,.owner=id,.exclusive=exclusive};return 1;
    }
    else if(exclusive==A733_CLOCK_VO1)assert(id==OWNER_ID&&shared==(A733_CLOCK_OSC|A733_CLOCK_REF|A733_CLOCK_FABRIC));
    else assert(id==OWNER_ID&&!exclusive&&shared==A733_CLOCK_PLL_DE);
    for(unsigned i=0;i<4;++i)if(!tokens[i]){tokens[i]=t;t->id=i+1;t->exclusive=exclusive;return 1;}
    abort();
}
int os_owner_clock_release(struct a733_clock_token *t)
{
    if(!t->id)return 1;
    if(t->id==9){assert(de_sys_leased&&!(ccu_w[0xa74/4]&0x10000));de_sys_leased=0;*t=(struct a733_clock_token){0};return 1;}
    assert(tokens[t->id-1]==t);tokens[t->id-1]=NULL;*t=(struct a733_clock_token){0};return 1;
}
int os_owner_gic_enable(const struct gicv3_spi *g){assert(g->intid==89);gic_enabled=1;return 1;}
int os_owner_gic_disable(const struct gicv3_spi *g)
{
    assert(g->intid==89);
    if(stop_fault==IRQ_STUCK){++stop_failures;return 0;}
    gic_enabled=0;
    return 1;
}
int os_owner_call(struct os_owner *o,unsigned op,void *arg){assert(o==&owner&&o->task);return dispatch(op,arg);}
#include "inline-owner.h"
void os_owner_fault(struct os_owner *o,unsigned step,uint32_t detail){(void)o;(void)detail;if(!faults){faults=1;fault_step=step;}}
int os_owner_register(struct os_owner *o,enum os_quiesce_owner who,enum os_service service)
{assert(o==&owner&&who==OS_QUIESCE_DISPLAY&&service==OS_SERVICE_DISPLAY);return 1;}

/* The providers. */
int os_display_power_start(struct os_owner *o){assert(o==&owner);return 1;}
int os_display_supply(uint32_t *detail){*detail=0;assert(!supply_held);supply_held=1;++supply_count;return 1;}
void os_display_supply_release(void){assert(supply_held);supply_held=0;}
/* CLDO2 as the PMIC reads it: enabled at selector 13, 1.8 V (a733_pmic.c: 500 + 100 x code mV). */
static struct a733_pmic_snapshot cldo2={.rail=A733_RAIL_CLDO2,.chip=3,.enable=0x10,.selector=13,.enabled=1,.decoded=1,
    .programmed_uv=1800000};
int os_display_cldo2(struct a733_pmic_snapshot *s,uint32_t *detail)
{
    assert(supply_held);++cldo2_reads;*detail=0;
    if(cldo2_fail<0){*detail=0x900u|A733_PMIC_BUSY;return -1;}
    if(cldo2_fail){*detail=0x800u|A733_PMIC_EXPIRED;return 0;}
    *s=cldo2;return 1;
}
/* The domain-10 row (apps/os/device-owner.h): registered at start; ON once, under the supply, and then kept ON. */
static struct os_owner_domain *domain10;
int os_owner_domain_register(struct os_owner_domain *d,const struct os_owner *o,unsigned domain,uint64_t id)
{assert(d&&o==&owner&&domain==10&&id&&!domain10&&!owner.task);domain10=d;return 1;}
int os_owner_domain_on(struct os_owner_domain *d,unsigned client,uint64_t limit,uint32_t *detail)
{
    assert(d==domain10&&client==os_pck_media_client(OS_PCK_DISPLAY)&&limit==OS_NO_DEADLINE_US&&supply_held&&cldo2_reads);
    *detail=0;
    if(domain10_on)return 1;
    ++domain10_requests;
    if(domain10_refuse){*detail=5u<<24|A733_POWER_ROW_REFUSED;return 0;}
    domain10_on=1;domain10_seq=++seq;return 1;
}
int os_display_domain(uint32_t *detail)
{
    *detail=0;assert(supply_held&&!(ccu_w[0xa04/4]&0x10000)&&de_assert);
    if(!domain1_on){domain1_on=1;domain_seq=++seq;}
    return 1;
}
static uint64_t mapped_bases[OS_DISPLAY_MAPPINGS];
static struct os_iommu_iova *ranges[OS_DISPLAY_MAPPINGS+1];
static int peer_attached,fail_publish;
void *os_owner_memory(uint64_t bytes,uint64_t align,unsigned flags)
{
    assert(bytes==4096&&align==4096&&flags==OS_MEMORY_DEVICE);
    return command_page;
}
int os_iommu_iova(uint64_t bytes,uint64_t align,uint64_t *iova,struct os_iommu_iova *range,
                  uint16_t masters,uint64_t guard)
{
    assert(masters==(1u<<8)&&!guard&&!range->masters);
    const unsigned command_slot=OS_DISPLAY_MAPPINGS;
    unsigned slot=command_slot;
    if(align!=4096){
        for(slot=0;slot<command_slot&&ranges[slot];++slot){}
        assert(slot<command_slot);
    }
    assert(!ranges[slot]);
    *iova=slot==command_slot?CMD_IOVA:APP_IOVA+slot*sizeof app_memory;
    *range=(struct os_iommu_iova){.iova=*iova,.bytes=bytes,.masters=masters};
    ranges[slot]=range;
    return 1;
}
static void map_spans(const struct a733_iommu_span *s,unsigned n)
{
    assert(de_clocked());
    for(unsigned i=0;i<n;++i){
        const unsigned slot=s[i].iova==CMD_IOVA?OS_DISPLAY_MAPPINGS:(unsigned)((s[i].iova-APP_IOVA)/sizeof app_memory);
        assert(ranges[slot]&&ranges[slot]->iova==s[i].iova&&ranges[slot]->bytes==s[i].bytes&&s[i].access==A733_IOMMU_READ);
        if(slot<OS_DISPLAY_MAPPINGS){
            assert(!mapped_bases[slot]);
            mapped_bases[slot]=s[i].physical;++maps;
        }else assert(s[i].physical==(uintptr_t)command_page);
    }
}
int os_iommu_attach(uint16_t masters,const struct a733_iommu_span *s,unsigned n)
{
    assert(!attached&&masters==(1u<<8)&&n==2);
    map_spans(s,n);
    if(fail_publish)return OS_IOMMU_ATTACH_RETAINED;
    attached=1;
    return 1;
}
int os_iommu_map(const struct a733_iommu_span *s,unsigned n,uint16_t masters)
{
    assert(attached&&masters==(1u<<8)&&n==1);
    map_spans(s,n);
    return fail_publish?-1:1;
}
int os_iommu_release(struct os_iommu_iova *range)
{
    if(fail_publish){assert(attached);return -1;}
    for(unsigned i=0;i<=OS_DISPLAY_MAPPINGS;++i)
        if(ranges[i]==range){
            assert(i==OS_DISPLAY_MAPPINGS||!mapped_bases[i]);
            ranges[i]=NULL;*range=(struct os_iommu_iova){0};return 1;
        }
    return 0;
}
int os_iommu_detach(uint16_t masters)
{
    assert(ranges[0]&&masters==(1u<<8)&&!de_clocked()&&!(de_top[0x140/4]&1)&&now_us-de_stop_us>=frame_period);
    detach_seq=++seq;detach_us=now_us;
    if(peer_attached)return -1;
    if(fail_detach)return 0;
    memset(mapped_bases,0,sizeof mapped_bases);
    for(unsigned i=0;i<=OS_DISPLAY_MAPPINGS;++i)
        if(ranges[i])assert(os_iommu_release(ranges[i])==1);
    rcq_pending=0;attached=0;
    return 1;
}
int os_large_hold(uint64_t address,unsigned required,struct os_large_hold *hold)
{
    uint64_t base=(uintptr_t)app_memory,bytes=sizeof app_memory;
    unsigned access=app_access;
    if(address<base||address-base>=bytes){
        bytes=sizeof more_memory[0];
        unsigned i=0;
        while(i<4&&(address<(uintptr_t)more_memory[i]||address-(uintptr_t)more_memory[i]>=bytes))++i;
        if(i==4)return 0;
        base=(uintptr_t)more_memory[i];
        if(i==0)access|=SS_ACCESS_UNCACHED;
    }
    if((access&required)!=required)return 0;
    assert(!hold->buffer.cell);
    *hold=(struct os_large_hold){.buffer={base,bytes,1,(void *)(uintptr_t)base},.access=access};
    ++buffer_holds;
    return 1;
}
int os_large_drop(struct os_large_hold *hold)
{
    if(hold->buffer.cell){
        assert(buffer_holds&&!rcq_pending);
        for(unsigned i=0;i<OS_DISPLAY_MAPPINGS;++i)assert(mapped_bases[i]!=hold->buffer.base);
        --buffer_holds;
        *hold=(struct os_large_hold){0};
    }
    return 1;
}
int aarch64_device_cache_rect(enum aarch64_cache_op op,uintptr_t first,size_t row_bytes,size_t stride,size_t rows)
{
    const int full=hdmi_b[0x101c]==16;
    const size_t pitch=(full?1920u:1280u)*(hd.info.format==SS_DISPLAY_RGB565?2u:4u);
    assert(op==AARCH64_CACHE_CLEAN&&row_bytes==pitch&&stride==pitch&&rows==(full?1080u:720u)&&first);
    if(fail_clean)return 0;
    ++cleans;return 1;
}

/* --- the sink ------------------------------------------------------------------------------------------------------- */
static uint8_t edid[SUNSTONE_DISPLAY_MAX_EDID];
static void sum_block(uint8_t *b){unsigned s=0;for(unsigned i=0;i<127;++i)s+=b[i];b[127]=(uint8_t)(256u-(s&255u));}
/* A base block with a preferred 1080p60 detailed timing and one extension; a CTA block listing VIC 16 (1080p60,
 * native) and VIC 4 (720p60), with the HDMI vendor block when hdmi is set. */
static void make_edid(int hdmi)
{
    memset(edid,0,sizeof edid);
    static const uint8_t header[8]={0,255,255,255,255,255,255,0};
    memcpy(edid,header,8);edid[18]=1;edid[19]=3;edid[20]=0x80;edid[24]=2;
    for(unsigned i=38;i<54;++i)edid[i]=1;
    static const uint8_t dtd1080[18]={0x02,0x3a,0x80,0x18,0x71,0x38,0x2d,0x40,0x58,0x2c,0x45,0,0,0,0,0,0,0x1e};
    memcpy(edid+54,dtd1080,18);
    edid[126]=1;sum_block(edid);
    uint8_t *c=edid+128;
    c[0]=2;c[1]=3;c[3]=0x01;
    unsigned i=4;
    c[i++]=0x40|2;c[i++]=0x80|16;c[i++]=4;
    if(hdmi){c[i++]=0x60|5;c[i++]=3;c[i++]=0x0c;c[i++]=0;c[i++]=0x10;c[i++]=0;}
    c[2]=(uint8_t)i;sum_block(c);
    sink=edid;sink_bytes=256;
}

/* Every block this service opened is back in reset with its gates closed and its leases returned. */
static void check_down(void)
{
    assert(!(ccu_w[0x168c/4]&0x30001)&&!(ccu_w[0x1604/4]&0x10001)&&!(ccu_w[0x16cc/4]&0x10001)&&!(ccu_w[0x1690/4]>>31));
    assert(!de_opened||(!(ccu_w[0xa04/4]&0x10001)&&!(ccu_w[0xa00/4]>>31)));
    for(unsigned i=0;i<4;++i)assert(!tokens[i]);
    assert(!supply_held&&!gic_enabled&&!attached&&!hd.up&&!hd.de_up&&!hd.on&&!atomic_load(&hd.wake));
    /* No DE_SYS user left: its lease is returned. */
    assert(!hd.de_sys&&!users&&!de_sys_leased);
}
/* Run the board application against this owner. A failed detach must
 * reach the report and prevent the application's release attempt. */
#include "../apps/display-test/main.c"
static jmp_buf app_done;
static unsigned releases;
uint64_t ss_counter_ticks(void){return now_us*24u;}
void ss_progress(void){}
/* Supply two periods and a single-frame tail. The DMA owner has its
 * own model. Here its commit and drain drive the real HDMI sampler. */
static int pcm_present,pcm_active;
static unsigned pcm_parts;
static int16_t slot[SS_I2S_PERIOD_WORDS];
int ss_file_open(const char *path,unsigned flags)
{
    assert(!strcmp(path,"/input/pcm")&&flags==SS_FILE_READ);
    return pcm_present?3:-ENOENT;
}
int ss_file_fstat(int fd,uint64_t *bytes,int *directory)
{
    assert(fd==3&&!directory);
    *bytes=2*sizeof slot+4;
    return 0;
}
long ss_file_read(int fd,uint64_t offset,void *data,size_t bytes)
{
    assert(fd==3&&offset==UINT64_MAX&&data==slot&&bytes==(pcm_parts<2?sizeof slot:4));
    return (long)bytes;
}
int ss_file_close(int fd){assert(fd==3&&!pcm_active);return 0;}
int ss_hdmi_audio_reserve(size_t bytes,enum ss_i2s_part part,void **pcm)
{
    assert(pcm_parts<3&&bytes==(pcm_parts<2?sizeof slot:4));
    assert(part==(pcm_parts<2?SS_I2S_PERIOD:SS_I2S_LAST));
    *pcm=slot;
    return 1;
}
int ss_i2s_play_commit(void)
{
    if(!pcm_parts)pcm_active=os_display_audio_start()==1&&os_display_audio_unmute()==1;
    assert(pcm_active&&hd.on);
    ++pcm_parts;
    return 1;
}
int ss_i2s_wait_until(uint64_t deadline)
{
    assert(pcm_active&&deadline>now_us);
    if(pcm_parts==3){assert(os_display_audio_stop()==1);pcm_active=0;}
    return 1;
}
int ss_i2s_play_done(void){return pcm_parts==3&&!pcm_active;}
int ss_i2s_play_stop(void){assert(0);return -1;}
int ss_memory_acquire(uint64_t bytes,unsigned access,void **base)
{
    assert(bytes<=sizeof app_memory&&access==(SS_MEMORY_READ|SS_MEMORY_WRITE));
    *base=app_memory;
    return SS_MEMORY_OK;
}
int ss_memory_release(void *base)
{
    assert(base==app_memory&&!buffer_holds&&!attached);
    ++releases;
    return SS_MEMORY_OK;
}
_Noreturn void ss_finish(const void *result,size_t bytes)
{
    assert(result==&report&&bytes==ss_result_bytes);
    longjmp(app_done,1);
}
static void run_app(void)
{
    report=(struct report){0};
    if(!setjmp(app_done))display_test_main();
    assert(report.outputs_status==3&&report.info_status==1);
}
static struct a733_typec typec;
struct a733_typec *os_display_typec(void){return &typec;}
static int dp_now(void *context,uint64_t *now)
{
    (void)context;
    *now=now_us;
    return 1;
}
static void connectors(void)
{
    struct ss_display_info info;
    struct ss_display_output out[SS_DISPLAY_OUTPUTS];
    assert(ss_display_info(1,&info)==1&&info.fault_detail==SS_DISPLAY_DP_DISABLED);
    typec.self=&typec;
    typec.config.ops.now=dp_now;
    typec.config.displayport=1;
    assert(ss_display_info(1,&info)==1&&info.fault_detail==SS_DISPLAY_DP_NO_STATUS);
    typec.published.provider=typec.dp_published.provider=(uintptr_t)&typec;
    typec.published.observed_us=typec.dp_published.observed_us=now_us;
    assert(ss_display_outputs(out)==3&&out[1].state==SS_DISPLAY_DISCONNECTED);
    typec.dp_published.hpd=1;
    assert(ss_display_outputs(out)==3&&out[1].state==SS_DISPLAY_UNAVAILABLE);
    assert(ss_display_info(1,&info)==1&&info.fault_detail==SS_DISPLAY_DP_LINK);
    /* Inventory cannot revoke USB even when both observations expire. */
    typec.published.observed_us=typec.dp_published.observed_us=now_us-A733_TYPEC_FRESH_US;
    assert(ss_display_info(1,&info)==1&&info.fault_detail==SS_DISPLAY_DP_NO_STATUS);
    assert(ss_display_outputs(out)==3&&out[1].state==SS_DISPLAY_UNAVAILABLE);
    assert(a733_typec_live(&typec)==1&&!typec.revoked_by);
    typec.config.displayport=0;

    /* Same modeled burst timing as checks/a733-tcon-lcd.c. */
    struct sunstone_display_mode modes[]={{72000001,1280,720,80,40,100,5,5,20,0},
                                          {72000000,1280,720,80,40,100,5,5,20,0}},selected;
    struct sunstone_panel panel={.id=1,.compatible="model",.modes=modes,.mode_count=1,
                                .lanes=4,.flags=SUNSTONE_PANEL_BURST};
    assert(ss_display_info(2,&info)==1&&info.fault_detail==SS_DISPLAY_PANEL_MISSING);
    ports[2].panel=&panel;
    assert(ss_display_info(2,&info)==1&&info.fault_detail==SS_DISPLAY_PANEL_TIMING);
    panel.mode_count=2;
    assert(ss_display_modes(2,&selected,1)==1&&sunstone_display_mode_equal(&selected,&modes[1]));
    assert(ss_display_info(2,&info)==1&&info.fault_detail==SS_DISPLAY_PANEL_SEQUENCE);
    assert(ss_display_set_mode(2,&selected,SS_DISPLAY_RGB565)==-1&&hd.on);
    ports[2].panel=NULL;
}
int main(void)
{
    /* Boot state: PLL_DE at 2400 MHz with its 3X output on, the DE AHB/MBUS gates on, the reference PLL; VO1 left
     * running with its gates open and resets released, and the controller's registers holding stale values. */
    ccu_w[0]=0xf8000000u|0x67u<<16|0x5fu<<8;
    ccu_w[0x2e0/4]=0xf4000000u|3u<<16|99u<<8;ccu_w[0x1928/4]=0x20002;ccu_w[0x19a8/4]=0x20000;
    ccu_w[0x5c0/4]=1u<<5;ccu_w[0x5e0/4]=1u<<11;ccu_w[0x5e4/4]=0x40302;
    ccu_w[0x16ec/4]=0x10000;ccu_w[0x16cc/4]=0x10001;ccu_w[0x1604/4]=0x10001;ccu_w[0x168c/4]=0x30001;
    ccu_w[0x1690/4]=0x80000000;ccu_w[0x5c0/4]|=16;
    ccu_w[0xa00/4]=0x80000000;ccu_w[0xa04/4]=0x10001;ccu_w[0xa74/4]=0x10000;
    /* The DI and the G2D also left with their gates open; the first DE_SYS use closes them before its reset. */
    ccu_w[0xa20/4]=0x80000000;ccu_w[0xa24/4]=0x10001;ccu_w[0xa40/4]=0x80000000;ccu_w[0xa44/4]=0x10001;
    hdmi_b[0x7e0c]=7;hdmi_b[0x1001]=0x55;
    make_edid(1);
    assert(os_display_start()==1&&hd.hdmi_port==0&&owner.bound_us>=OS_OWNER_POWER_US+EDID_BUDGET_US+DDC_BYTE_US);
    assert(!owner.task&&os_display_launch()==1&&owner.task==&owner_tcb);

    /* Outputs: HDMI connected from the hot-plug line, read from reset; the others unavailable; all down after. */
    struct ss_display_output out[SS_DISPLAY_OUTPUTS];
    /* The probes start the service; it is ready once a mode is set. */
    assert(ss_display_outputs(out)==3&&owner_starts&&!readied);
    assert(!strcmp(out[0].name,"mini-HDMI")&&out[0].state==SS_DISPLAY_CONNECTED&&!out[0].on);
    assert(out[1].connector==SUNSTONE_DISPLAY_DP&&out[1].state==SS_DISPLAY_UNAVAILABLE);
    assert(out[2].connector==SUNSTONE_DISPLAY_DSI&&out[2].state==SS_DISPLAY_UNAVAILABLE);
    assert(vo1_assert&&vo1_assert<vo1_release_seq&&sys160==0x1000);
    /* Domain 10 came ON through the row at this first bring-up, after the CLDO2 reading and before any VO1 write. */
    assert(domain10_on&&domain10_requests==1&&domain10_seq&&domain10_seq<vo1_assert&&cldo2_reads==1);
    check_down();

    /* Keep preferred 1080p60 once, then 720p60. */
    const struct sunstone_display_mode p720={74250000,1280,720,110,40,220,5,5,20,3};
    const struct sunstone_display_mode p1080={148500000,1920,1080,88,44,148,4,5,36,3};
    struct sunstone_display_mode modes[4];
    assert(ss_display_modes(0,modes,4)==2&&ddc_reads==256);
    assert(sunstone_display_mode_equal(&modes[0],&p1080)&&(modes[0].flags&SUNSTONE_MODE_PREFERRED));
    assert(sunstone_display_mode_equal(&modes[1],&p720)&&!(modes[1].flags&SUNSTONE_MODE_PREFERRED));
    struct ss_display_info info;
    assert(ss_display_info(0,&info)==1&&!info.fault&&info.edid_bytes==256&&info.edid_modes==3&&info.edid_hdmi);
    check_down();
    assert(ss_display_modes(1,modes,4)==-1&&ss_display_modes(7,modes,4)==-1);

    /* Only the fifth block offers 720p60 and limits the base timing to 100 MHz. */
    edid[19]=4;edid[126]=4;sum_block(edid);
    sink_bytes=5*128;
    uint8_t *cta_block=edid+4*128;
    memcpy(cta_block,edid+128,128);
    for(unsigned i=1;i<4;++i){
        uint8_t *empty=edid+i*128;
        memset(empty,0,128);empty[0]=2;empty[1]=3;sum_block(empty);
    }
    cta_block[7]=0x60|7;cta_block[14]=20;cta_block[2]=15;sum_block(cta_block);
    assert(ss_display_modes(0,modes,4)==1&&sunstone_display_mode_equal(&modes[0],&p720));
    assert(ss_display_info(0,&info)==1&&info.edid_bytes==sink_bytes);
    assert(ss_display_set_mode(0,&p1080,SS_DISPLAY_XRGB8888)==-1);
    assert(ss_display_info(0,&info)==1&&info.fault==F_MODE&&!de_assert);
    check_down();
    assert(ss_display_set_mode(0,&p720,3)==-1);

    /* A conflicting later block cannot relax an earlier limit. */
    edid[126]=5;sum_block(edid);sink_bytes+=128;
    uint8_t *last=cta_block+128;
    memcpy(last,cta_block,128);last[14]=33;sum_block(last);
    assert(ss_display_modes(0,modes,4)==1&&sunstone_display_mode_equal(&modes[0],&p720));

    /* A damaged final block or an overlong record must leave no partial list. */
    last[127]^=1;
    assert(ss_display_modes(0,modes,4)==-1&&ss_display_info(0,&info)==1);
    assert(info.fault==F_EDID&&!info.edid_bytes&&!hd.mode_count);
    last[127]^=1;
    edid[126]=255;sum_block(edid);sink_bytes=sizeof edid;
    const uint64_t start_read=now_us;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1&&ss_display_info(0,&info)==1);
    assert(info.fault==F_DDC&&info.fault_detail>=5*128&&info.fault_detail<sink_bytes);
    assert(!info.edid_bytes&&!hd.mode_count&&!de_assert&&now_us-start_read<=EDID_BUDGET_US+DDC_BYTE_US);
    check_down();

    /* Set 720p60 on the original sink. */
    make_edid(1);
    seq=0;vo1_assert=vo1_release_seq=0;
    {const int r=ss_display_set_mode(0,&modes[0],SS_DISPLAY_XRGB8888);if(r!=1)fprintf(stderr,"fault %u %#x\n",hd.info.fault,hd.info.fault_detail);assert(r==1);}
    /* The first DE_SYS use asserts the shared reset before domain 1 powers, as the DE's own reset. */
    assert(de_sys_seq&&de_sys_seq<domain_seq&&!(ccu_w[0xa20/4]>>31)&&!(ccu_w[0xa44/4]&1));
    assert(vo1_assert<vo1_release_seq&&de_assert<domain_seq&&domain_seq<de_release&&de_release<de_start&&
           de_start<tv_start&&tv_start<unmute);
    assert(ss_display_info(0,&info)==1&&!info.fault&&info.pixel_hz==73937500u&&info.format==SS_DISPLAY_XRGB8888);
    assert(field_irqs>0&&info.vblanks==field_irqs&&!irq_notifications&&!atomic_load(&hd.wake));
    connectors();
    assert(!os_display_audio_start()); /* HDMI sink without audio */
    assert(gic_enabled&&hd.on&&(ccu_w[0xa00/4]&0x8700001f)==0x80000000u);
    /* The PLL from the 26 MHz DCXO (N 0x5a, P0 31), output gate on; the controller timing, VIC and limited-range CSC. */
    assert((phy_w[0x20/4]&0xff00)==0x5a00&&(phy_w[0x20/4]&0x7f0000)==0x1f0000&&(phy_w[0x20/4]>>27&1));
    assert(hdmi_b[0x1001]==0&&hdmi_b[0x1002]==5&&hdmi_b[0x1003]==(370&255)&&hdmi_b[0x1004]==1&&hdmi_b[0x1007]==30&&
           hdmi_b[0x101c]==4&&hdmi_b[0x1000]==0x78&&(hdmi_b[0x1018]&3)==1);
    assert(hdmi_b[0x4102]==0x1b&&hdmi_b[0x4103]==0x7c&&hdmi_b[0x4108]==0&&hdmi_b[0x4109]==0x20&&
           hdmi_b[0x410c]==0x1b&&hdmi_b[0x410d]==0x7c&&hdmi_b[0x4116]==0x1b&&hdmi_b[0x4117]==0x7c&&
           hdmi_b[0x4104]==0&&hdmi_b[0x4111]==0x20&&hdmi_b[0x4119]==0x20);
    assert(tv_w[0x9c/4]==(1279u<<16|719u)&&tv_w[0xa0/4]==(1649u<<16|259u)&&tv_w[0xa4/4]==24&&
           tv_w[0xa8/4]==(39u<<16|4u)&&tv_w[0x98/4]==1500&&(tv_w[0x90/4]&0xfff0)==(25u<<4)&&(tv_w[0x04/4]&TV_VB_EN));
    assert((top_w[0x20/4]&0x10100000)==0x10100000&&!(top_w[0]&0xa));
    assert((de_top[0x10/4]&0xf0)==0x40&&de_top[0x148/4]==(1279u|719u<<16)&&(de_top[0x140/4]&1));
    assert(ovl_w[0]==0xff000402u&&ovl_w[1]==(1279u|719u<<16)&&ovl_w[0x88/4]==ovl_w[1]&&bld_w[0]==0x101&&
           bld_w[1]==0xff000000u&&bld_w[0x90/4]==0x03010301u);

    /* Flips: the queue loads the layer's address, pitch and enable at a frame end; the show returns after it. */
    uint8_t *frames[2]={app_memory,app_memory+1280u*720u*4u};
    const unsigned hpd_before=hpd_reads,ddc_before=ddc_reads;
    const uint64_t flips_start=now_us;
    unsigned before=atomic_load(&hd.vblanks);
    const unsigned notifies_before=irq_notifications;
    for(unsigned i=0;i<6;++i){
        const uint64_t t=now_us;
        const unsigned flip_notifies=irq_notifications;
        assert(ss_display_show(0,frames[i&1],1280u*4u)==1&&buffer_holds==1);
        assert(ovl_w[0]==0xff000403u&&ovl_w[3]==5120u&&ovl_w[4]==APP_IOVA+(uint32_t)(frames[i&1]-app_memory));
        assert(now_us-t<=3u*frame_period&&!(de_top[0x144/4]&DE_FINISH));
        assert(irq_notifications==flip_notifies+1&&!atomic_load(&hd.wake));
    }
    printf("Six flips took %llu modeled us, %u PHY status reads, %u DDC reads\n",
        (unsigned long long)(now_us-flips_start),hpd_reads-hpd_before,ddc_reads-ddc_before);
    assert(hpd_reads-hpd_before==12&&ddc_reads==ddc_before);
    assert(maps==1&&cleans==6&&atomic_load(&hd.vblanks)>before);
    assert(ss_display_info(0,&info)==1&&info.flips==6&&info.flip_us&&info.flip_us<=3u*frame_period&&!info.underflows);
    /* Holding a static picture keeps counting vertical blanks without notifying the display task. */
    const unsigned idle_vblanks=atomic_load(&hd.vblanks),idle_irqs=field_irqs,idle_notifies=irq_notifications;
    assert(idle_notifies==notifies_before+6&&!atomic_load(&hd.wake));
    advance(now_us+8u*frame_period);
    assert(field_irqs==idle_irqs+8u&&atomic_load(&hd.vblanks)==idle_vblanks+8u);
    assert(ss_display_info(0,&info)==1&&info.vblanks==idle_vblanks+8u&&info.flips==6);
    assert(irq_notifications==idle_notifies&&!notified);
    /* At 720p the controller supports 50 Hz, but this sink only offers 60 Hz.
     * Keep the frame and its mapping live through a refused mode change. */
    const struct sunstone_display_mode p720_50={74250000,1280,720,440,40,220,5,5,20,3};
    assert(a733_tv_mode_valid(&p720_50)&&ss_display_set_mode(0,&p720_50,SS_DISPLAY_RGB565)==-1);
    assert(ss_display_info(0,&info)==1&&info.fault==F_MODE&&info.flips==6);
    assert(hd.on&&buffer_holds==1&&ddc_reads==ddc_before&&ovl_w[4]==APP_IOVA+1280u*720u*4u);
    /* Between frames the DE is idle: the submission waits for the blank to pass (two reads find it idle: the status
     * clear's and the first submission's). */
    while(os_owner_rd(DE+0x8144)&DE_BUSY)advance(now_us+50);
    busy_misses=0;
    const unsigned live_notifies=irq_notifications,live_irqs=field_irqs;
    assert(ss_display_show(0,frames[0],1280u*4u)==1&&ovl_w[4]==APP_IOVA&&busy_misses==2);
    assert(field_irqs==live_irqs+2u&&irq_notifications==live_notifies+1u&&!atomic_load(&hd.wake));
    /* Uncached memory needs no cleaning. */
    assert(ss_display_show(0,more_memory[0],1280u*4u)==1&&cleans==7&&buffer_holds==2);
    assert(maps==2&&mapped_bases[0]==(uintptr_t)app_memory);
    /* Refused shows change nothing: a pitch that is not a multiple of 4, one shorter than a row, memory not taken
     * from the OS, a frame that runs past its extent, memory the application cannot read. */
    const uint32_t shown=ovl_w[4];
    assert(ss_display_show(0,frames[0],5122)==-1&&ss_display_show(0,frames[0],5116)==-1);
    static uint8_t elsewhere[16];
    assert(ss_display_show(0,elsewhere,5120)==-1);
    assert(ss_display_show(0,app_memory+sizeof app_memory-5120u*719u,5120)==-1);
    app_access=SS_ACCESS_WRITE;
    assert(ss_display_show(0,more_memory[1],5120)==-1);
    app_access=SS_ACCESS_READ|SS_ACCESS_WRITE;
    assert(ovl_w[4]==shown&&ss_display_show(1,frames[0],5120)==-1);
    /* While on, listing and modes read the live state without a reset. */
    const unsigned asserted=vo1_asserts;
    assert(ss_display_outputs(out)==3&&out[0].on&&out[0].state==SS_DISPLAY_CONNECTED&&vo1_asserts==asserted);
    assert(ss_display_modes(0,modes,4)==2);

    /* Cache failures leave no mapping. A missing submit window retains
     * mappings already installed, including the old scanout allocations. */
    fail_clean=1;
    for(unsigned n=0;n<OS_DISPLAY_MAPPINGS;++n)
        assert(ss_display_show(0,more_memory[1],5120)==-1&&maps==2&&buffer_holds==2);
    fail_clean=0;
    hold_blank=1;
    for(unsigned n=0;n<OS_DISPLAY_MAPPINGS;++n)
        assert(ss_display_show(0,more_memory[1],5120)==-1&&maps==3&&buffer_holds==3&&!rcq_pending);
    hold_blank=0;
    assert(ss_display_show(0,more_memory[2],5120)==1&&maps==4&&buffer_holds==4);
    assert(ss_display_show(0,more_memory[3],5120)==-1&&maps==4&&buffer_holds==4);
    assert(ss_display_show(0,frames[0],5120)==1&&ovl_w[4]==APP_IOVA&&maps==4);

    /* A timed-out queue still owns its command words and all mapped surfaces. */
    hold_rcq=1;
    assert(ss_display_show(0,more_memory[2],5120)==-1&&rcq_pending&&buffer_holds==4);
    assert(!atomic_load(&hd.wake));
    const unsigned failed_notifies=irq_notifications,failed_irqs=field_irqs;
    advance(now_us+2u*frame_period);
    assert(field_irqs==failed_irqs+2u&&irq_notifications==failed_notifies);
    uint32_t pending_words[13];
    memcpy(pending_words,command_page,sizeof pending_words);
    assert(ss_display_show(0,frames[1],5120)==-1&&buffer_holds==4);
    assert(!memcmp(pending_words,command_page,sizeof pending_words));
    const unsigned last_detach=detach_seq;
    ccu_stuck_de=1;
    assert(ss_display_off(0)==-1&&buffer_holds==4&&rcq_pending&&detach_seq==last_detach);
    ccu_stuck_de=0;
    fail_detach=1;
    assert(ss_display_off(0)==-1&&buffer_holds==4&&rcq_pending);
    fail_detach=0;
    hold_rcq=0;

    /* Off: muted, TV stopped, DE stopped and drained a frame before the IOMMU detach, every block in reset. */
    assert(ss_display_off(0)==1&&!buffer_holds&&!rcq_pending);
    assert(de_stop&&de_stop<detach_seq&&detach_us-de_stop_us>=frame_period&&(hdmi_b[0x1018]&3)==0);
    assert(!(tv_w[0x90/4]>>31)&&!(ccu_w[0xa74/4]&0x10000));
    check_down();
    assert(ss_display_show(0,frames[0],5120)==-1&&ss_display_off(0)==1&&ss_display_off(2)==1&&ss_display_off(3)==-1);

    hd.failed=faults=0; /* allow the fixture to model another open after recovery */
    /* RGB565 sets the layer format 0x0a and a two-byte pitch check. */
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1&&ovl_w[0]==0xff000a02u);
    /* After verified detach, mapping slots can cover different allocations. The first
     * slot previously covered the larger app_memory extent. */
    const int previous_maps=maps;
    assert(ss_display_show(0,more_memory[3],2560)==1&&maps==previous_maps+1);
    assert(mapped_bases[0]==(uintptr_t)more_memory[3]&&ranges[0]->bytes==sizeof more_memory[3]);
    /* A frame from the previous session also needs a fresh mapping. */
    assert(ss_display_show(0,more_memory[2],2560)==1&&maps==previous_maps+2);
    assert(mapped_bases[1]==(uintptr_t)more_memory[2]&&ranges[1]->bytes==sizeof more_memory[2]);
    /* A stop of the OS does the same as off. */
    assert(end()==1&&!hd.on);
    check_down();
    assert(end()==1);

    /* A finish that survived W1C cannot authorize the same frame again. */
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
    assert(ss_display_show(0,frames[0],2560)==1);
    unsigned sent=submissions;
    stale_finish=1;de_top[0x144/4]|=4;
    assert(ss_display_show(0,frames[0],2560)==-1&&failed_clears==1&&submissions==sent);
    assert(ss_display_info(0,&info)==1&&info.fault==F_SUBMIT&&info.flips==1);
    stale_finish=0;
    assert(ss_display_show(0,frames[1],2560)==1);
    unsigned disables=layer_disables;
    const uint64_t stop_start=now_us;
    const unsigned off_notifies=irq_notifications;
    assert(ss_display_off(0)==1&&layer_disables==disables+1&&blank_frames==1);
    assert(irq_notifications==off_notifies+2u&&!atomic_load(&hd.wake));
    assert(de_stop_us>=disabled_us+frame_period&&!buffer_holds);
    printf("Connected stop took %llu modeled us including %llu us after layer disable before DE stop\n",
           (unsigned long long)(now_us-stop_start),(unsigned long long)(de_stop_us-disabled_us));
    check_down();

    /* A queue reporting finish with the wrong scanout address blocks
     * all further commands, including a layer disable on shutdown. */
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
    wrong_address=1;sent=submissions;
    assert(ss_display_show(0,frames[0],2560)==-1&&submissions==sent+1&&buffer_holds==1);
    assert(ss_display_info(0,&info)==1&&info.fault==F_FLIP&&info.fault_detail==OVL+16&&!info.flips);
    wrong_address=0;
    assert(ss_display_show(0,frames[1],2560)==-1&&ss_display_off(0)==1&&submissions==sent+1);
    check_down();
    hd.failed=faults=0;

    /* FRAME_END may race the clear or never arrive. Lost timing stops
     * both queue progress and field interrupts even with HPD high. */
    for(unsigned fault=0;fault<3;++fault){
        assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
        assert(ss_display_show(0,frames[0],2560)==1);
        race_frame=fault==0;missing_frame=fault==1;lose_timing=fault==2;
        const uint64_t start=now_us;
        const unsigned fault_notifies=irq_notifications;
        sent=submissions;
        assert(ss_display_off(0)==1&&submissions==sent+1&&!buffer_holds&&!rcq_pending);
        assert(now_us-start<=6u*hd.frame_us&&ss_display_info(0,&info)==1);
        if(fault==0)assert(!race_frame&&blank_frames==2&&!info.fault&&irq_notifications==fault_notifies+3u);
        if(fault==1)assert(info.fault==F_STOP&&info.fault_detail==5&&irq_notifications>fault_notifies+1u);
        if(fault==2)assert(info.fault==F_FLIP&&now_us-start==4u*hd.frame_us&&irq_notifications==fault_notifies);
        missing_frame=lose_timing=0;
        check_down();
    }

    /* A registry client that is not a DE_SYS user holds DE_SYS: the set is refused after VO1 came up, and everything
     * is returned. */
    foreign_de_sys=1;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1);
    assert(ss_display_info(0,&info)==1&&info.fault==F_DE_CLOCK&&!users&&!hd.de_sys);
    check_down();
    foreign_de_sys=0;

    /* Direct mode set needs no earlier connector listing. Active mode queries
     * check HPD and reuse the admitted EDID only while the display stays on. */
    hpd_level=0;
    assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_DISCONNECTED);
    assert(ss_display_info(0,&info)==1&&!info.edid_bytes&&!info.edid_modes&&!info.edid_hdmi);
    hpd_level=1;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
    const unsigned admitted=ddc_reads;
    assert(ss_display_modes(0,modes,4)==2&&ddc_reads==admitted);
    hpd_level=0;
    assert(ss_display_modes(0,modes,4)==-1&&ddc_reads==admitted);
    assert(ss_display_info(0,&info)==1&&info.fault==F_DISCONNECTED&&!info.edid_bytes);
    check_down();

    /* The next sink has no HDMI vendor block. Replug alone cannot resume a
     * flip, and its mode list must reflect the new EDID. */
    hpd_level=1;
    make_edid(0);
    assert(ss_display_show(0,frames[0],2560)==-1);
    assert(ss_display_modes(0,modes,4)==0&&ddc_reads==admitted+sink_bytes);
    make_edid(1);
    disconnect_after=ddc_reads+sink_bytes;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==-1&&ddc_reads==disconnect_after&&!hpd_level);
    assert(ss_display_info(0,&info)==1&&info.fault==F_DISCONNECTED&&!info.edid_bytes);
    check_down();
    disconnect_after=0;
    hpd_level=1;

    /* CTA Basic Audio authorizes the sampler for this mode only.
     * An unplug seen by DMA remains visible to video across replug. */
    edid[131]|=0x40;sum_block(edid+128);
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
    assert(hdmi_b[0x10e3]==6);
    hdmi_b[0x10b7]=12; /* GCP and AVI scheduling must survive playback. */
    assert(os_display_audio_start()==1&&os_display_audio_healthy()==1);
    assert(hdmi_b[0x10e3]==15&&hdmi_b[0x10b7]==15);
    assert(hdmi_b[0x4001]==0x60&&hdmi_b[0x1063]==0xf0&&hdmi_b[0x3101]==16);
    assert(os_display_audio_unmute()==1&&hdmi_b[0x1063]==0);
    assert(hdmi_b[0x3201]==0x18&&hdmi_b[0x3200]==0&&hdmi_b[0x1025]==0x10);
    assert(!os_display_audio_start()&&ss_display_off(0)==-1);
    assert(ss_display_set_mode(0,&p1080,SS_DISPLAY_RGB565)==-1);
    assert(ss_display_show(0,frames[0],2560)==1&&buffer_holds==1);
    hpd_level=0;
    assert(!os_display_audio_healthy()&&!os_display_audio_unmute());
    hpd_level=1;
    assert(ss_display_show(0,frames[0],2560)==-1&&buffer_holds==1);
    assert(os_display_audio_stop()==1&&hdmi_b[0x4001]==0x68&&hdmi_b[0x1063]==0xf0);
    assert(hdmi_b[0x10e3]==6&&hdmi_b[0x10b7]==12);
    assert(!os_display_audio_start()&&ss_display_off(0)==1&&!buffer_holds);
    check_down();
    /* Unplug at RCQ completion. The new address latched, but playback
     * blocks shutdown and both mapped frames must remain held. */
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1&&os_display_audio_start()==1);
    assert(ss_display_show(0,frames[0],2560)==1);
    unplug_on_load=1;
    assert(ss_display_show(0,more_memory[0],2560)==-1&&!unplug_on_load&&!rcq_pending);
    assert(ss_display_info(0,&info)==1&&info.flips==1&&info.fault==F_DISCONNECTED&&!info.edid_bytes);
    hpd_level=1;
    assert(!os_display_audio_healthy()&&ss_display_off(0)==-1&&buffer_holds==2);
    assert(os_display_audio_stop()==1&&ss_display_off(0)==1&&!buffer_holds);
    check_down();
    /* A held sampler bounds shutdown. Its return wakes the display even without fields. */
    assert(ss_display_set_mode(0,&p1080,SS_DISPLAY_RGB565)==1);
    const unsigned before_stop=irq_notifications;
    assert(os_display_audio_start()==1&&end()==-1&&hd.on);
    assert(!os_display_audio_healthy()&&irq_notifications==before_stop);
    lose_timing=release_audio=1;
    const uint64_t shutdown_start=now_us;
    assert(end()==1&&!hd.on&&!release_audio&&now_us-shutdown_start<1200000u);
    lose_timing=0;
    check_down();
    make_edid(1);

    /* A show detects unplug before touching the incoming allocation. */
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
    assert(ss_display_show(0,frames[0],2560)==1&&buffer_holds==1);
    const int active_maps=maps,active_cleans=cleans;
    sent=submissions;
    hpd_level=0;
    assert(ss_display_show(0,more_memory[1],2560)==-1&&maps==active_maps&&cleans==active_cleans);
    assert(submissions==sent);
    assert(!buffer_holds&&de_stop<detach_seq&&detach_us-de_stop_us>=frame_period);
    check_down();
    hpd_level=1;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
    hpd_level=0;
    assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_DISCONNECTED&&!out[0].on);
    check_down();

    /* If unplug teardown fails, even a queued probe cannot touch the
     * hardware or discard a mapped allocation before a successful off. */
    hpd_level=1;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
    assert(ss_display_show(0,frames[0],2560)==1);
    hpd_level=0;
    fail_detach=1;
    assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_UNAVAILABLE);
    assert(buffer_holds==1&&faults&&fault_step==F_DETACH);
    assert(dispatch(CALL_OUTPUTS,out)==-1&&buffer_holds==1);
    assert(ss_display_info(0,&info)==1&&info.fault==F_DETACH&&!info.edid_bytes);
    fail_detach=0;
    assert(ss_display_off(0)==1&&!buffer_holds);
    check_down();
    hd.failed=faults=0;
    hpd_level=1;

    /* A peer can still read a leaf published by a failed first attach or
     * later map. The first attach fails before master 8 leaves bypass. */
    for(int later=0;later<=1;++later){
        assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
        peer_attached=1;
        if(later)assert(ss_display_show(0,frames[0],2560)==1);
        sent=submissions;
        fail_publish=1;
        assert(ss_display_show(0,more_memory[0],2560)==-1&&faults&&fault_step==F_MAP);
        assert(attached==later&&mapped_bases[later]==(uintptr_t)more_memory[0]);
        assert(ss_display_off(0)==-1&&buffer_holds==1u+later&&submissions==sent);
        peer_attached=fail_publish=0;
        assert(ss_display_off(0)==1&&!buffer_holds);
        check_down();
        hd.failed=faults=0;
    }

    /* A partial TOP write already cuts the HDMI clock route. Neither an
     * application retry nor OS close can access the controller after that. */
    for(unsigned failure=MUTE_STUCK;failure<=PHY_STUCK;++failure){
        assert(ss_display_set_mode(0,&p720,SS_DISPLAY_RGB565)==1);
        assert(ss_display_show(0,frames[0],2560)==1);
        hpd_level=0;
        stop_fault=failure;
        stop_failures=0;
        assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_UNAVAILABLE);
        assert(stop_failures==1&&faults&&fault_step==F_STOP&&buffer_holds==1);
        assert(hdmi_answers()==(failure==MUTE_STUCK||failure==IRQ_STUCK));
        /* During OS shutdown the owner defers fault reporting to close. */
        if(failure==PHY_STUCK)faults=0;
        assert(dispatch(CALL_OUTPUTS,out)==-1&&buffer_holds==1);
        stop_fault=STOP_OK;
        assert((failure==PHY_STUCK?end():ss_display_off(0))==1&&!buffer_holds);
        check_down();
        hd.failed=faults=0;
        hpd_level=1;
    }

    /* The G2D (or the DI) is a DE_SYS user too, played here through the same helper with its bring-up's reset
     * release: the display shares DE_SYS with it. The display's off leaves the shared reset released and the lease
     * held; the other user's last put asserts the reset and returns the lease. */
    unsigned g2d_use=0;
    assert(os_de_sys_get(&g2d_use)==1&&users==1&&os_owner_update(CCU+0xa74,0x10000,0x10000));
    unsigned asserts=de_sys_asserts;
    /* Joining, the display pulses no reset: the other user's release stands. */
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==1&&users==2&&hd.de_sys&&de_sys_asserts==asserts);
    assert(ss_display_off(0)==1&&users==1&&!hd.de_sys&&(ccu_w[0xa74/4]&0x10000)&&de_sys_asserts==asserts);
    assert(!(ccu_w[0xa04/4]&0x10001)&&!(ccu_w[0xa00/4]>>31)&&de_sys_leased);
    assert(os_de_sys_put(&g2d_use)==1&&!users&&!(ccu_w[0xa74/4]&0x10000)&&de_sys_asserts==asserts+1);
    check_down();
    /* The display first and the other joining: the other's put is the last. */
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==1&&os_de_sys_get(&g2d_use)==1&&users==2);
    asserts=de_sys_asserts;
    assert(ss_display_off(0)==1&&users==1&&(ccu_w[0xa74/4]&0x10000)&&de_sys_asserts==asserts);
    assert(os_de_sys_put(&g2d_use)==1&&!users&&de_sys_asserts==asserts+1);
    check_down();

    /* A DVI sink (no HDMI vendor block) offers no mode; a sink that does not answer DDC is a DDC fault. */
    make_edid(0);
    assert(ss_display_modes(0,modes,4)==0&&ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1);
    check_down();
    sink=NULL;
    assert(ss_display_modes(0,modes,4)==-1&&ss_display_info(0,&info)==1&&info.fault==F_DDC);
    make_edid(1);

    /* Nothing attached. */
    hpd_level=0;
    assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_DISCONNECTED);
    assert(ss_display_modes(0,modes,4)==-1&&ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1);
    assert(ss_display_info(0,&info)==1&&info.fault==F_DISCONNECTED);
    check_down();
    run_app();
    assert(report.output==-1&&!report.info.fault&&!releases);
    hpd_level=1;
    edid[131]|=0x40;sum_block(edid+128);
    pcm_present=1;
    run_app();
    assert(report.info.edid_lpcm48_stereo&&report.audio_status==1&&report.audio_frames==sizeof slot/2+1);
    assert(report.output==0&&report.info.flips==FLIPS&&!report.info.fault&&report.off_status==1);
    assert(sunstone_display_mode_equal(&report.chosen,&p1080)&&report.info.pixel_hz==147875000);
    assert(report.release_status==SS_MEMORY_OK&&releases==1);
    check_down();
    pcm_present=0;
    fail_detach=1;
    run_app();
    assert(!report.audio_status&&!report.audio_frames);
    assert(report.off_status==-1&&report.info.fault==F_DETACH&&report.release_status==1);
    assert(releases==1&&buffer_holds==1);
    fail_detach=0;
    assert(ss_display_off(0)==1&&!buffer_holds);
    check_down();
    hd.failed=faults=0;

    /* Domain 10 stayed ON from the first bring-up: one request in all. */
    assert(domain10_on&&domain10_requests==1);

    /* CLDO2 outside its 1.8 V code, disabled, or unread: unavailable, refused before the domain request and any VO1
     * register write, with the supply returned. Domain 10 OFF here stands for a fresh boot. */
    domain10_on=0;
    const uint32_t gates=ccu_w[0x168c/4];
    const struct a733_pmic_snapshot good=cldo2;
    for(unsigned k=0;k<4;++k){
        cldo2=good;
        if(k==0){cldo2.selector=12;cldo2.programmed_uv=1700000;}
        if(k==1){cldo2.selector=14;cldo2.programmed_uv=1900000;}
        if(k==2){cldo2.enable=0;cldo2.enabled=0;}
        cldo2_fail=k==3;
        assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_UNAVAILABLE);
        assert(ss_display_info(0,&info)==1&&info.fault==F_HDMI_SUPPLY&&ccu_w[0x168c/4]==gates);
        assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1&&!domain10_on&&domain10_requests==1);
        check_down();
    }
    cldo2=good;cldo2_fail=0;

    /* The domain-10 row refused: unavailable, refused before any VO1 register write. */
    domain10_refuse=1;
    assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_UNAVAILABLE);
    assert(ss_display_info(0,&info)==1&&info.fault==F_DOMAIN10&&info.fault_detail==(5u<<24|A733_POWER_ROW_REFUSED)&&
           ccu_w[0x168c/4]==gates);
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1);
    check_down();
    /* Admitted again: the output comes back. */
    domain10_refuse=0;
    assert(ss_display_outputs(out)==3&&out[0].state==SS_DISPLAY_CONNECTED&&domain10_on);
    check_down();
    assert(supply_count>0&&!faults);
    /* VO1 that cannot be put back in reset is this device's fault: reported once, and the service then offers no output. */
    const unsigned before_mode=owner_starts;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==1&&readied);
    assert(owner_starts==before_mode+1);
    ccu_stuck=1;
    assert(ss_display_off(0)==-1&&faults==1&&fault_step==F_VO1_RESET);
    ccu_stuck=0;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1&&ss_display_outputs(out)==-1);
    /* The application's off still runs, and puts the blocks back. */
    assert(ss_display_off(0)==1&&ss_display_info(0,&info)==1);
    /* A PMIC borrow still outstanding at the deadline pins both rails.
     * Shutdown cannot release the lease or report a successful close. */
    hd.failed=faults=domain10_on=0;
    cldo2_fail=-1;
    const unsigned before_supply=vo1_asserts;
    assert(ss_display_set_mode(0,&p720,SS_DISPLAY_XRGB8888)==-1&&faults&&fault_step==F_HDMI_SUPPLY);
    assert(ss_display_info(0,&info)==1&&info.fault_detail==(0x900u|A733_PMIC_BUSY));
    assert(ss_display_off(0)==-1&&end()==-1&&supply_held&&!domain10_on&&vo1_asserts==before_supply);
    printf("PASS display-service (%u DDC byte reads)\n",ddc_reads);
    return 0;
}
