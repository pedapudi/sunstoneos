/* SPDX-License-Identifier: GPL-2.0-only
 * DWC3 global-clock/PHY programming follows drivers/usb/dwc3/core.c:
 * Copyright (C) 2010-2011 Texas Instruments Incorporated - https://www.ti.com
 * Authors: Felipe Balbi <balbi@ti.com>,
 *          Sebastian Andrzej Siewior <bigeasy@linutronix.de>
 */
#include "a733_clock_reference.h"
#include "sunstone_stack_callbacks.h"
#include "a733_range.h"
#include "a733_usb2_platform.h"
#include "a733_usb_supply.h"
#include "a733_usb3_phy.h"
#define B(n) (UINT32_C(1)<<(n))
#define CCU UINT32_C(0x02002000)
#define DWC UINT32_C(0x06a00000)
#define PHY UINT32_C(0x06b00000)
#define BUSY_US 2000u /* Longest provider BUSY repeated inside one access. */
enum { CLOCK,RAIL,RAIL_WAIT,IDENTITY,PCK,SUPPLY,ATTACH,SERDES,BASELINE,CLOCKS,PHY_SETUP,SS_SETUP,GLOBAL,READY };
enum { REAP=1,PHY3,RESTORE_DWC,PHY2,ROUTE,CLOCK_OFF,RESET_OFF,VERIFY,STOPPED }; /* stop_phase */
/* The common SERDES clock, serdes-phy-cfg at CCU+0x13c0, as the vendor combo PHY sets it for USB: 100 MHz
 * (sunxi-cadence-combophy.c combo0_usb_phy_init, clk_set_rate 100000000), from pll-peri0-600m (mux 1 of
 * ccu-sun60iw2.c serdes_phy_cfg_parents) divided by M=6. DisplayPort's 0x80000000 (sys24M, apps/displayport/native.c)
 * is the vendor DP path, which enables the clock without setting a rate; the two disagree and USB takes the vendor
 * USB value. */
#define SERDES_CFG UINT32_C(0x81000005)
#define SERDES_CFG_MASK UINT32_C(0x8700001f)
#define SERDES_RESET B(16) /* RST_BUS_SERDES, CCU+0x13c4 bit 16 (ccu-sun60iw2.c): global to every SERDES user. */
static const enum a733_rail supplies[A733_USB2_SUPPLIES+1]={A733_RAIL_DCDC1,A733_RAIL_DC1SW2,
    A733_RAIL_DCDC9,A733_RAIL_ELDO6,A733_RAIL_CLDO5,A733_RAIL_DCDC2};
static const uint32_t fabric_off[]={0x500,0x580,0x588};
static const uint32_t fabric_mask[]={0x0300001f,0x8700001f,0x8700001f};
static const unsigned parent_mhz[3][8]={{24,0,0,600},{24,0,800,600,480},{24,600,0,480,400}};
int a733_usb2_platform_outside(struct a733_usb2_platform *p,const void *v,size_t n)
{
    return p&&p->self==p&&a733_ranges_disjoint(p,sizeof(*p),v,n)&&
        a733_clock_storage_disjoint(p->clocks,v,n)&&a733_rail_storage_disjoint(p->rails,v,n)&&
        a733_ranges_disjoint(p->pmic,sizeof(*p->pmic),v,n)&&a733_ranges_disjoint(p->pck,sizeof(*p->pck),v,n)&&
        a733_ranges_disjoint(p->typec,sizeof(*p->typec),v,n)&&SS_STACK_CALL(a733_usb2_platform.outside, p->ops.outside)(p->cookie,v,n)==1&&
        a733_pmic_outside(p->pmic,v,n)==1&&
        SS_STACK_CALL(a733_typec_ops.outside, p->typec->config.ops.outside)(p->typec->config.context,v,n)==1;
}
/* The DWC_usb31 releases whose global programming follows the pinned dwc3 core (VER_NUMBER, "1.10a" to "2.00a"). */
static int supported(uint32_t revision)
{
    switch(revision){case 0x3131302a:case 0x3132302a:case 0x3136302a:case 0x3137302a:
        case 0x3138302a:case 0x3139302a:case 0x3230302a:return 1;default:return 0;}
}
static int valid(const struct a733_usb2_platform_config *c)
{
    if(!c->owner||!c->identity||
        c->topology_mode>2||(c->topology_mode&&!c->superspeed)||c->superspeed>1||c->companion_root>1||(c->companion_root&&!c->superspeed))return 0;
    if(c->revision&&!supported(c->revision))return 0;
    for(unsigned i=0;i<3;++i){unsigned m=parent_mhz[i][(c->fabric[i]>>24)&7],d=(c->fabric[i]&31)+1;
        if((c->fabric[i]&~fabric_mask[i])||(i&&!(c->fabric[i]&B(31)))||!m||
            m*1000000u%d||c->fabric_hz[i]!=m*1000000u/d)return 0;}
    return 1;
}
int a733_usb2_platform_init(struct a733_usb2_platform *p,const struct a733_usb2_platform_config *c,
    const struct a733_usb2_platform_ops *o,void *cookie,struct a733_clock_leases *clocks,
    struct a733_rail_leases *rails,struct a733_pmic *pmic,struct a733_gpu_resource_manager *pck,
    struct a733_typec *typec)
{
    if(!p||p->self||!c||!o||!clocks||!rails||!pmic||!pck||!typec||
        !clocks->initialized||rails->self!=rails||pmic->self!=pmic||!a733_gpu_resources_client(pck,c->pck_client)||
        typec->self!=typec||rails->binding.gpu!=pck||rails->binding.clocks!=clocks||
        pmic->clocks!=clocks||pmic->rails!=rails||!valid(c)||!o->now||!o->current||
        (c->superspeed&&(!o->read16||!o->write16||typec->config.source_ma<900))||
        !o->enter||!o->leave||!o->retain||!o->read||!o->write||!o->outside||
        !a733_ranges_disjoint(p,sizeof(*p),c,sizeof(*c))||!a733_ranges_disjoint(p,sizeof(*p),o,sizeof(*o))||
        !a733_clock_storage_disjoint(clocks,p,sizeof(*p))||!a733_rail_storage_disjoint(rails,p,sizeof(*p))||
        !a733_ranges_disjoint(p,sizeof(*p),pmic,sizeof(*pmic))||!a733_ranges_disjoint(p,sizeof(*p),pck,sizeof(*pck))||
        !a733_ranges_disjoint(p,sizeof(*p),typec,sizeof(*typec))||SS_STACK_CALL(a733_usb2_platform.outside, o->outside)(cookie,p,sizeof(*p))!=1||
        a733_pmic_outside(pmic,p,sizeof(*p))!=1||
        SS_STACK_CALL(a733_typec_ops.outside, typec->config.ops.outside)(typec->config.context,p,sizeof(*p))!=1)return 0;
    *p=(struct a733_usb2_platform){.self=p,.config=*c,.ops=*o,.cookie=cookie,.clocks=clocks,
        .rails=rails,.pmic=pmic,.pck=pck,.typec=typec,.deadline=A733_USB2_NO_DEADLINE};
    atomic_init(&p->busy,0);return 1;
}
int a733_usb2_platform_attaching(const struct a733_usb2_platform *p)
{return p&&p->self==p&&!p->failed&&!p->stop_phase&&p->phase==ATTACH;}
static int timely(struct a733_usb2_platform *p)
{uint64_t n;if(SS_STACK_CALL(a733_usb2_platform.now, p->ops.now)(p->cookie,&n)!=1||!a733_monotonic_advance(n,&p->last_now))return 0;return n<p->deadline;}
static int health(struct a733_usb2_platform *);
static int attachment(struct a733_usb2_platform *);
/* Each access needs a fresh observation. Provider or publication BUSY is
 * metadata contention: repeat the observation without MMIO for at most BUSY_US
 * of counter time and never past the deadline, which timely() enforces.
 * Returns 1 when permitted, 0 when BUSY lasted the whole budget and -1 on
 * refusal or lateness. A holder that keeps BUSY longer has stalled, so after
 * an access the platform treats it like a refusal. */
static int observe(struct a733_usb2_platform *p)
{
    if(!timely(p))return -1;
    for(const uint64_t start=p->last_now;;) {
        int r=health(p);if(r==1)r=attachment(p);
        if(r==1)return timely(p)?1:-1;
        if(r<0||!timely(p))return -1;
        if(p->stop_phase)return 0; /* Return work never spins on a provider. */
        if(p->last_now-start>=BUSY_US)return 0;
    }
}
/* A register access needs REGISTER_LOCK held and the providers observed after it was taken (observe(), at the start of
 * each locked phase), not a fresh observation of its own. While the host holds its leases nothing but this task
 * changes a clock, reset, parent, route word, rail or power domain its registers depend on: clock, rail, PCK and PMIC
 * revocations are bookkeeping, and the one hardware action of another task, Type-C dropping connector VBUS (PL8),
 * cannot fault a register access. Observing around every access added no containment, cost a provider try-lock pair
 * per access, and failed accesses on another task's momentary BUSY. */
static int permitted(const struct a733_usb2_platform *p){return p->held&&!p->failed;}
static int rd(struct a733_usb2_platform *p,uintptr_t a,uint32_t *v)
{return permitted(p)&&SS_STACK_CALL(a733_usb2_platform.read, p->ops.read)(p->cookie,a,v)==1;}
static int bad(struct a733_usb2_platform *p,uintptr_t a,uint32_t r)
{if(!p->check_address){p->check_address=(uint32_t)a;p->check_value=r;}return 0;}
static int ck(struct a733_usb2_platform *p,uintptr_t a,uint32_t m,uint32_t v)
{uint32_t r;if(!rd(p,a,&r))return 0;if((r&m)==v)return 1;return bad(p,a,r);}
static int update(struct a733_usb2_platform *p,uintptr_t a,uint32_t m,uint32_t v)
{
    uint32_t r,got;if(!rd(p,a,&r))return 0;uint32_t next=(r&~m)|v;
    return (next==r||(permitted(p)&&SS_STACK_CALL(a733_usb2_platform.write, p->ops.write)(p->cookie,a,next)==1))&&rd(p,a,&got)&&got==next;
}
/* DCTL.CSFTRST clears itself when the core soft reset completes, so the write is not read back as update's are; GLOBAL
 * waits for the bit to clear. Run/Stop is cleared with it, as dwc3_core_soft_reset does. */
static int soft_reset(struct a733_usb2_platform *p)
{
    uint32_t r;return rd(p,DWC+0xc704,&r)&&permitted(p)&&
        SS_STACK_CALL(a733_usb2_platform.write, p->ops.write)(p->cookie,DWC+0xc704,(r&~B(31))|B(30))==1;
}
int a733_usb3_read32(struct a733_usb2_platform *p,uintptr_t a,uint32_t *v)
{return p->config.superspeed&&p->held&&!p->ss_failed&&permitted(p)&&SS_STACK_CALL(a733_usb2_platform.read, p->ops.read)(p->cookie,a,v)==1;}
int a733_usb3_write32(struct a733_usb2_platform *p,uintptr_t a,uint32_t v)
{return p->config.superspeed&&p->held&&!p->ss_failed&&permitted(p)&&SS_STACK_CALL(a733_usb2_platform.write, p->ops.write)(p->cookie,a,v)==1;}
int a733_usb3_read16(struct a733_usb2_platform *p,uintptr_t a,uint16_t *v)
{return p->config.superspeed&&p->held&&!p->ss_failed&&a733_usb3_address16(a)&&permitted(p)&&SS_STACK_CALL(a733_usb2_platform.read16, p->ops.read16)(p->cookie,a,v)==1;}
int a733_usb3_write16(struct a733_usb2_platform *p,uintptr_t a,uint16_t v)
{return p->config.superspeed&&p->held&&!p->ss_failed&&a733_usb3_address16(a)&&permitted(p)&&SS_STACK_CALL(a733_usb2_platform.write16, p->ops.write16)(p->cookie,a,v)==1;}
static int health(struct a733_usb2_platform *p)
{
    if(p->clock.id){enum a733_clock_result r=a733_clock_token_status(p->clocks,&p->clock);
        if(r==A733_CLOCK_BUSY)return 0;if(r!=A733_CLOCK_OK)return -1;}
    if(p->phase>RAIL_WAIT){enum a733_rail_result r=a733_rail_status(p->rails,&p->rail);
        if(r==A733_RAIL_BUSY)return 0;if(r!=A733_RAIL_READY)return -1;}
    if(p->pck_lease.token){enum a733_gpu_resource_result r=a733_gpu_resources_status(p->pck,p->config.pck_client,&p->pck_lease);
        if(r==A733_GPU_RESOURCE_BUSY)return 0;if(r!=A733_GPU_RESOURCE_OK)return -1;}
    if(p->phase>SUPPLY){enum a733_pmic_status r=a733_pmic_live(p->pmic,&p->pmic_lifetime);
        if(r==A733_PMIC_BUSY)return 0;if(r!=A733_PMIC_READY)return -1;}
    return 1;
}
/* Before ATTACH the attachment is snapshotted and validated, under the publication lock. After it the token is the
 * one validated: a733_typec_live checks that it still holds against the last counter reading (timely()), lock-free. */
static int attachment(struct a733_usb2_platform *p)
{
    if(p->returning)return 1;
    if(p->attachment.generation)return a733_typec_live(p->typec,p->attachment.generation,p->last_now);
    struct a733_typec_token t;int r=a733_typec_snapshot(p->typec,&t,p->deadline);
    if(r!=1)return r;
    if(p->attachment.generation&&(t.provider!=p->attachment.provider||t.owner!=p->attachment.owner||
        t.generation!=p->attachment.generation||t.polarity!=p->attachment.polarity))return -1;
    r=a733_typec_validate(p->typec,&t,p->deadline);if(r==1)p->attachment=t;return r;
}
/* A fault's containment, in the order of the stop (CLOCK_OFF, RESET_OFF): the host's own gates off (CCU+0x1348,
 * 0x1350, 0x1354, 0x1364 bit 31), then its reset asserted (CCU+0x135c bit 16). Only between CLOCKS, where the host
 * opens them (BASELINE found them clear), and the stop's RESET_OFF. The SERDES clock and reset (CCU+0x13c0, 0x13c4,
 * SERDES_COMMON), the USB01 reference, the USB3 PHY (COMB0), the route word 0x06c00008 in the shared USB/PCIe domain,
 * PERI0 and the fabric are shared parents and stay as they are. */
static void block_off(struct a733_usb2_platform *p)
{
    static const uintptr_t at[]={CCU+0x1348,CCU+0x1350,CCU+0x1354,CCU+0x1364,CCU+0x135c};
    static const uint32_t own[]={B(31),B(31),B(31),B(31),B(16)};
    if(p->phase<CLOCKS||p->stop_phase>RESET_OFF)return;
    uint64_t now;unsigned held=p->held,i=0;
    p->block=A733_FAULT_BLOCK_UNKNOWN;
    if(!held&&(SS_STACK_CALL(a733_usb2_platform.now, p->ops.now)(p->cookie,&now)!=1||
       SS_STACK_CALL(a733_usb2_platform.enter, p->ops.enter)(p->cookie,now+A733_FAULT_LOCK_US)!=1))return;
    for(uint32_t v;i<5&&SS_STACK_CALL(a733_usb2_platform.read, p->ops.read)(p->cookie,at[i],&v)==1&&
        SS_STACK_CALL(a733_usb2_platform.write, p->ops.write)(p->cookie,at[i],v&~own[i])==1;++i){}
    if(i==5)p->block=A733_FAULT_BLOCK_OFF;
    if(!held)SS_STACK_CALL(a733_usb2_platform.leave, p->ops.leave)(p->cookie);
}
static enum a733_usb2_result fault_at(struct a733_usb2_platform *p,unsigned line)
{
    if(!p->failed){(void)a733_fault_order_take(&p->fault_order);block_off(p);}
    if(!p->failed){p->fault_line=line;p->fault_revoked=atomic_load_explicit(&p->typec->revoked,memory_order_acquire)!=0;}
    p->failed=1;a733_typec_revoke(p->typec);
    if(p->held){SS_STACK_CALL(a733_usb2_platform.retain, p->ops.retain)(p->cookie);p->held=0;}
    if(p->clock.id&&!p->clock_retained&&a733_clock_retain(p->clocks,&p->clock)!=A733_CLOCK_BUSY)p->clock_retained=1;
    if(p->rail.id&&!p->rail_retained&&a733_rail_retain(p->rails,&p->rail)!=A733_RAIL_BUSY)p->rail_retained=1;
    return A733_USB2_RETAINED;
}
#define fault(p) fault_at(p,__LINE__)
static enum a733_usb2_result finish(struct a733_usb2_platform *p,enum a733_usb2_result r)
{if(p->held){SS_STACK_CALL(a733_usb2_platform.leave, p->ops.leave)(p->cookie);p->held=0;}atomic_store_explicit(&p->busy,0,memory_order_release);return r;}
static int enter(struct a733_usb2_platform *p)
{if(!p||p->self!=p||SS_STACK_CALL(a733_usb2_platform.current, p->ops.current)(p->cookie)!=1)return 0;unsigned z=0;return atomic_compare_exchange_strong_explicit(&p->busy,&z,1,memory_order_acquire,memory_order_relaxed);}
/* The clock token: SERDES_COMMON shared to adopt the common SERDES clock and reset, or, with cold set, SERDES_COMMON
 * and COMB0 exclusive to configure them, which excludes every other SERDES user (each holds SERDES_COMMON) and the
 * COMB0 USB3/DisplayPort lane users while the global reset changes. Either way the selected parent PERI0 and FABRIC are
 * reserved explicitly, as a733_clock_leases.h requires of SERDES_COMMON. */
static enum a733_clock_result acquire(struct a733_usb2_platform *p,unsigned cold)
{
    const a733_clock_mask_t serdes=cold?0:A733_CLOCK_SERDES_COMMON;
    const a733_clock_mask_t comb0=cold||p->config.superspeed?A733_CLOCK_COMB0:0;
    return a733_clock_acquire(p->clocks,p->config.owner,
        A733_CLOCK_OSC|A733_CLOCK_REF|A733_CLOCK_PERI0|A733_CLOCK_FABRIC|serdes|A733_CLOCK_USB_PCIE_DOMAIN,
        A733_CLOCK_USB2|comb0|(cold?A733_CLOCK_SERDES_COMMON:0),p->deadline,&p->clock);
}
/* Bring up or adopt the common SERDES clock and reset before the host's own clocks (vendor sunxi-cadence-combophy.c:
 * sunxi_cadence_phy_serdes_init deasserts the SERDES reset after the 1.8 V supply, which SUPPLY verified; the USB PHY
 * init then sets and enables the 100 MHz clock). Step 0 reads both under the shared token: at the configured values
 * the host adopts them. Otherwise, as after a FEL boot, where both read 0 (clock-audit read B on 3-3, 2026-10-25), the
 * host swaps to the cold token (steps 1, 2), deasserts the reset and sets the clock (step 3), then swaps back to the
 * shared token (steps 4, 5) so other users may share them. The configuration stays when the host stops: it is the
 * shared stable state. Returns 1 when done, 0 to continue, -1 on a fault. */
static int serdes_window(struct a733_usb2_platform *p)
{
    int l=SS_STACK_CALL(a733_usb2_platform.enter, p->ops.enter)(p->cookie,p->deadline);if(l!=1)return l;p->held=1;
    int o=observe(p);if(o!=1){SS_STACK_CALL(a733_usb2_platform.leave, p->ops.leave)(p->cookie);p->held=0;return o;}
    return 1;
}
static int serdes(struct a733_usb2_platform *p)
{
    enum a733_clock_result c;uint32_t cfg,reset;int r;
    switch(p->serdes_step){
    case 0:case 3:
        r=serdes_window(p);if(r!=1)return r;
        if(!rd(p,CCU+0x13c0,&cfg)||!rd(p,CCU+0x13c4,&reset))return -1;
        if((cfg&SERDES_CFG_MASK)==SERDES_CFG&&(reset&SERDES_RESET)){
            SS_STACK_CALL(a733_usb2_platform.leave, p->ops.leave)(p->cookie);p->held=0;
            if(!p->serdes_step)return 1;
            p->serdes_step=4;return 0;
        }
        if(!p->serdes_step){SS_STACK_CALL(a733_usb2_platform.leave, p->ops.leave)(p->cookie);p->held=0;p->serdes_step=1;return 0;}
        if(!(reset&SERDES_RESET)&&!update(p,CCU+0x13c4,SERDES_RESET,SERDES_RESET))return -1;
        /* Mux and divider with the gate off, then the gate, as the clock framework sets a rate and enables. */
        if((cfg&SERDES_CFG_MASK)!=(SERDES_CFG&~B(31))&&!update(p,CCU+0x13c0,SERDES_CFG_MASK,SERDES_CFG&~B(31)))return -1;
        if(!update(p,CCU+0x13c0,SERDES_CFG_MASK,SERDES_CFG)||!ck(p,CCU+0x13c4,SERDES_RESET,SERDES_RESET))return -1;
        SS_STACK_CALL(a733_usb2_platform.leave, p->ops.leave)(p->cookie);p->held=0;p->serdes_step=4;return 0;
    case 1:case 4:
        c=a733_clock_release(p->clocks,&p->clock,p->deadline);
        if(c==A733_CLOCK_BUSY)return 0;if(c!=A733_CLOCK_OK)return -1;
        p->clock=(struct a733_clock_token){0};++p->serdes_step;return 0;
    case 2:case 5:
        c=acquire(p,p->serdes_step==2);
        if(c==A733_CLOCK_BUSY)return 0;if(c!=A733_CLOCK_OK)return -1;
        if(p->serdes_step==5)return 1;
        p->serdes_step=3;return 0;
    default:return -1;
    }
}
static int parents(struct a733_usb2_platform *p)
{
    uint32_t osc,ref,pll,a,b,g,s;
    /* USB2 reference/MF/suspend select SYS24M, not raw DCXO. */
    if(!rd(p,0x07090160,&osc)||!rd(p,CCU,&ref))return 0;
    if(!a733_clock_ref24_valid(osc,ref))return bad(p,CCU,ref);
    unsigned n;
    for(unsigned i=0;i<3;++i)if(!ck(p,CCU+fabric_off[i],fabric_mask[i],p->config.fabric[i]))return 0;
    if(!rd(p,CCU+0xa0,&pll)||!rd(p,CCU+0xa8,&a)||!rd(p,CCU+0xac,&b)||!rd(p,CCU+0x1908,&g)||!rd(p,CCU+0x1988,&s))return 0;
    if(!a733_clock_peri0_valid(pll))return bad(p,CCU+0xa0,pll);
    if(a&B(31))return bad(p,CCU+0xa8,a);
    if(b&B(27))return bad(p,CCU+0xac,b);
    n=((pll>>8)&255)+1;if(n<53||n>105)return bad(p,CCU+0xa0,pll);
    for(unsigned i=0;i<5;++i){unsigned mhz=i<3?parent_mhz[i][(p->config.fabric[i]>>24)&7]:i==3?480:600;
        unsigned d,branches;switch(mhz){case 24:continue;case 600:d=(((pll>>20)&7)+1)*2;branches=B(11)|B(9);break;
        case 400:d=(((pll>>20)&7)+1)*3;branches=B(11)|B(2)|B(1);break;
        case 800:d=((pll>>16)&7)+1;branches=B(10);break;
        case 480:d=((pll>>2)&7)+1;branches=B(8)|B(7);break;default:return 0;}
        uint32_t e=branches<<16;if((g&(branches|e))!=(branches|e))return bad(p,CCU+0x1908,g);
        if((s&e)!=e)return bad(p,CCU+0x1988,s);if(24*n!=mhz*d)return bad(p,CCU+0xa0,pll);}
    return ck(p,CCU+0x13c0,0x8700001f,0x81000005)&&ck(p,CCU+0x13c4,B(16),B(16))&&
        ck(p,CCU+0x5c0,B(8),B(8))&&ck(p,CCU+0x5e0,B(28),B(28))&&
        ck(p,CCU+0x1b28,0x30001,0x20000)&&ck(p,0x070101ac,1,1)&&
        ck(p,0x07067000,0x10f,8)&&ck(p,0x07067008,15,8)&&
        ck(p,0x07068000,0x10f,8)&&ck(p,0x07068008,15,8);
}
static int masked(struct a733_usb2_platform *p)
{return ck(p,0x03400000,B(31),0)&&ck(p,0x03400114,B(27),0)&&ck(p,0x03400214,B(27),0)&&ck(p,0x03400314,B(27),0);}
/* The controller's PHY interface, which Linux's dwc3_phy_setup programs before the PHYs are initialised (core.c
 * dwc3_core_init): the identity and hardware parameters checked, then the UTMI interface and both suspend enables. */
static int phy_interface(struct a733_usb2_platform *p)
{
    uint32_t id,revision,mode,power,phy;
    if(!rd(p,DWC+0xc120,&id)||(id>>16)!=0x3331||!rd(p,DWC+0xc1a0,&revision)||(p->config.revision?revision!=p->config.revision:!supported(revision))||
        !rd(p,DWC+0xc140,&mode)||((mode&3)!=1&&(mode&3)!=2)||!rd(p,DWC+0xc144,&power)||
        ((power>>24)&3)>1||!rd(p,DWC+0xc14c,&phy)||(((phy>>2)&3)!=1&&((phy>>2)&3)!=3)||
        (p->config.superspeed&&(!(phy&3)||(phy&3)>2)))return 0;
    /* Board phy_type=utmi: eight-bit interface, source-defined turnaround9.
     * Both suspend quirks and ENBLSLPM are disabled for the active profile; UX_EXIT_PX (GUSB3PIPECTL bit 27) is
     * cleared, as dwc3_phy_setup does for every PHY. */
    p->revision=revision;
    return update(p,DWC+0xc200,0x80003d58,9u<<10)&&update(p,DWC+0xc2c0,B(31)|B(27)|B(17),0);
}
static int globals(struct a733_usb2_platform *p)
{
    uint32_t power,revision=p->revision;
    if(!rd(p,DWC+0xc144,&power)||((power>>24)&3)>1)return 0;
    uint32_t ctl=(1500u<<19)|B(12);
    if(revision==0x3230302a&&((power>>24)&3))ctl|=1;
    /* 24MHz reference: integer period41ns, residual adjustment2032, decrement10. */
    return update(p,DWC+0xc110,0xfff8383b,ctl)&&
        update(p,DWC+0xc12c,0xffc00000,41u<<22)&&
        update(p,DWC+0xc630,0xff3fff00,(10u<<24)|(2032u<<8));
}
enum a733_usb2_result a733_usb2_platform_poll(struct a733_usb2_platform *p)
{
    if(!enter(p))return A733_USB2_BUSY;
    if(p->stop_phase)return finish(p,A733_USB2_INVALID);
    if(p->failed)return finish(p,fault(p));
    p->deadline=A733_USB2_NO_DEADLINE;
    if(!timely(p))return finish(p,fault(p));int h=health(p);
    if(h<0)return finish(p,fault(p));if(!h)return finish(p,A733_USB2_PENDING);
    if(p->phase>ATTACH){h=attachment(p);if(h<0)return finish(p,fault(p));if(!h)return finish(p,A733_USB2_PENDING);}
    switch(p->phase){
    case CLOCK:{enum a733_clock_result r=acquire(p,0);if(r==A733_CLOCK_BUSY)break;
        if(r!=A733_CLOCK_OK)return finish(p,fault(p));++p->phase;break;}
    case SERDES:{int r=serdes(p);if(r<0)return finish(p,fault(p));if(r==1){p->serdes_step=0;++p->phase;}break;}
    case RAIL:{a733_rail_mask_t mask=0;for(unsigned i=0;i<A733_USB2_SUPPLIES+(p->config.superspeed?1u:0u);++i)mask|=A733_RAIL_BIT(supplies[i]);
        enum a733_rail_result r=a733_rail_acquire(p->rails,p->config.owner,mask,0,p->deadline,&p->rail);
        if(r==A733_RAIL_BUSY)break;if(r!=A733_RAIL_PENDING)return finish(p,fault(p));++p->phase;break;}
    case RAIL_WAIT:{enum a733_rail_result r=a733_rail_poll(p->rails,&p->rail);
        if(r==A733_RAIL_BUSY||r==A733_RAIL_PENDING)break;if(r!=A733_RAIL_READY)return finish(p,fault(p));++p->phase;break;}
    case IDENTITY:{if(!timely(p))return finish(p,fault(p));
        enum a733_pmic_status r=a733_pmic_identity(p->pmic,&p->pmic_lifetime);
        if(r==A733_PMIC_BUSY)break;if(r!=A733_PMIC_READY)return finish(p,fault(p));++p->phase;break;}
    case PCK:{struct a733_gpu_power_resources ready;
        enum a733_gpu_resource_result r=a733_gpu_resources_acquire(p->pck,p->config.pck_client,
            A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK,p->deadline,&p->pck_lease.token,&ready);
        if(r==A733_GPU_RESOURCE_BUSY)break;if(r!=A733_GPU_RESOURCE_OK)return finish(p,fault(p));
        p->pck_lease.mask=A733_GPU_RESOURCE_OSC|A733_GPU_RESOURCE_PCK;p->pck_lease.mode=A733_GPU_RESOURCE_STABLE;++p->phase;break;}
    case SUPPLY:{enum a733_pmic_status r=a733_pmic_live(p->pmic,&p->pmic_lifetime);
        if(r==A733_PMIC_BUSY||r==A733_PMIC_PENDING)break;if(r!=A733_PMIC_READY)return finish(p,fault(p));
        if(!p->request.id){r=a733_pmic_submit(p->pmic,p->config.owner,&p->rail,supplies[p->supply_index],p->deadline,&p->request);
            if(r!=A733_PMIC_BUSY&&r!=A733_PMIC_PENDING)return finish(p,fault(p));}
        /* Every one of these outputs is shared with a core service that holds it for the whole boot (DCDC1, DC1SW2
         * and CLDO5 with SD0, DCDC9 and ELDO6 with USB0, DCDC2 with the power service), so this driver holds them
         * shared and reads them: changing a rail under a consumer that runs on it is a conflict, and the ledger
         * refuses an exclusive lease while another holder exists. The host does not start on a supply outside what
         * its PHYs are specified for (include/a733_usb_supply.h). ELDO6 (index 3) is read after DCDC9 (index 2). */
        else{struct a733_pmic_snapshot *s=&p->supplies[p->supply_index];r=a733_pmic_result(p->pmic,&p->request,s);
            if(r==A733_PMIC_BUSY||r==A733_PMIC_PENDING)break;
            if(r!=A733_PMIC_COMPLETE||s->rail!=supplies[p->supply_index]||s->page_before||s->page_after||s->chip!=3||s->revision||
                !s->enabled||!s->decoded||!a733_usb_supply_ok(supplies[p->supply_index],s->programmed_uv,p->supplies[2].programmed_uv))
                return finish(p,fault(p));
            r=a733_pmic_reap(p->pmic,&p->request);if(r==A733_PMIC_BUSY)break;
            if(r!=A733_PMIC_COMPLETE)return finish(p,fault(p));p->request=(struct a733_pmic_request){0};
            if(++p->supply_index==A733_USB2_SUPPLIES+(p->config.superspeed?1u:0u))++p->phase;}break;}
    case ATTACH:h=attachment(p);if(h<0)return finish(p,fault(p));if(h==1)++p->phase;break;
    case READY:return finish(p,A733_USB2_READY);
    default:{int l=SS_STACK_CALL(a733_usb2_platform.enter, p->ops.enter)(p->cookie,p->deadline);if(!l)break;
        if(l!=1)return finish(p,fault(p));p->held=1;
        /* No register has been touched in this poll, so a BUSY that lasts the
         * whole budget releases the lock and the phase is retried. */
        int o=observe(p);if(o<0)return finish(p,fault(p));if(!o)return finish(p,A733_USB2_PENDING);
        int ok=parents(p)&&masked(p);
        if(ok)switch(p->phase){
        /* A run that ended inside its stop (a warm watchdog reset keeps CCU state) can leave the block clocked, out of
         * reset or routed. The OS owns the block, so this is no reason to refuse: BASELINE records what it found, asserts
         * the block reset, gates the clocks and clears the route, and CLOCKS then runs the documented sequence from
         * reset. On a block already at reset these are reads only (update writes nothing when the value holds). */
        case BASELINE:ok=rd(p,CCU+0x1348,&p->baseline_found[0])&&rd(p,CCU+0x1350,&p->baseline_found[1])&&
            rd(p,CCU+0x1354,&p->baseline_found[2])&&rd(p,CCU+0x135c,&p->baseline_found[3])&&
            rd(p,CCU+0x1364,&p->baseline_found[4])&&rd(p,0x06c00008,&p->baseline_found[5])&&
            update(p,CCU+0x135c,B(16),0)&&update(p,CCU+0x1348,B(31),0)&&update(p,CCU+0x1350,B(31),0)&&
            update(p,CCU+0x1354,B(31),0)&&update(p,CCU+0x1364,B(31),0)&&update(p,0x06c00008,0x330010,0);break;
        /* The block reset is held 1 ms, USB0's reset interval (a733_usb_platform.c BLOCK_RESET). The clocks and the
         * route word's clock selects are then set with the PHY still in reset (route bit 4, USB3P1_USB2P0_PHY_RSTN,
         * stays 0), the block reset is released, and the controller's PHY interface is programmed. */
        case CLOCKS:if(p->last_now-p->phase_at<1000u)return finish(p,A733_USB2_PENDING);
            ok=update(p,CCU+0x1348,0x87000000,0x80000000)&&
            update(p,CCU+0x1350,0x8100001f,0x81000000)&&update(p,CCU+0x1354,0x8700001f,0x80000000)&&
            update(p,CCU+0x1364,0x8700001f,p->config.superspeed?0:0x81000003)&&update(p,0x06c00008,0x330010,p->config.superspeed?0x30000:0x130000)&&
            update(p,CCU+0x135c,B(16),B(16))&&phy_interface(p);break;
        /* The PHY as found and after setup, and the RTC domain's DCXO_SERDES gates (0x0709016c bits 5:4), which a warm
         * watchdog reset keeps, for the host's failure report: since the owner's power cycle the xHCI reset never
         * completes (entries 1797232170154560786-8f299a5a, 1797232903259859083-aec1e004), while the same code connected
         * before it. PHY+0x28 is only read: a write of its bit 0 did not hold (entry 1797233198583571387-afc37006). */
        /* SIDDQ is cleared before the PHY's reset is released, the order of Linux's phy_init(u2phy) (phy-sunxi-plat.c:
         * SIDDQ, then PHYTUNE) before phy_init(combo0_usb), which sets route bit 4. Released with SIDDQ still set, the
         * PHY got no power-on reset after its analog powered up. Its ready bit (PHY+0x24 bit 3, which the controller's
         * resets wait for) then set 0.65-0.8 s after SIDDQ on one board (entry 1797284589408805462-07cf1405) and never on
         * the other (1797284589094374787-b66214aa), where the xHCI reset hung. With the PHY reset released after SIDDQ
         * it set 0.3 ms after the release on both (1797285987501864372-d68555b5, 1797285987796319041-92afb141). */
        case PHY_SETUP:ok=ck(p,PHY+0x10,0x107183,0x2000)&&rd(p,PHY+0x10,&p->phy_ctl_found)&&rd(p,PHY+0x28,&p->phy_rst_found)&&
            rd(p,0x0709016c,&p->rtc_serdes_found)&&
            update(p,PHY+0x10,0x428,0x420)&&update(p,PHY+0x18,UINT32_MAX,0x143338d6)&&
            rd(p,PHY+0x10,&p->phy_ctl_after)&&rd(p,PHY+0x28,&p->phy_rst_after)&&update(p,0x06c00008,B(4),B(4));break;
        case SS_SETUP:
            if(p->config.superspeed){int r=a733_usb3_phy_poll(p);if(r<0)ok=0;else if(!r)return finish(p,A733_USB2_PENDING);}
            /* With the PHYs up, the core soft reset (dwc3_core_soft_reset). */
            ok=ok&&soft_reset(p);break;
        /* DWC_usb31 1.90a and later clear CSFTRST once every clock domain has synchronised; Linux bounds that at
         * 200 ms (dwc3_core_soft_reset, core.c:330-342: 10 polls 20 ms apart). Measured here: READY about 2.2 ms after
         * PHY_SETUP on both ports, CSFTRST included (entries 1797286364428859124-90f4e46d, 1797286364783595838
         * -141d3fde). A PHY whose clock never starts holds it set, and the platform faults at the bound. Then GCTL
         * with the host role, GUCTL and GFLADJ. */
        case GLOBAL:{uint32_t dctl;ok=rd(p,DWC+0xc704,&dctl);
            if(ok&&(dctl&B(30))){if(p->last_now-p->phase_at<200000u)return finish(p,A733_USB2_PENDING);ok=0;break;}}
            ok=ok&&globals(p)&&rd(p,DWC+0xc110,&p->gctl_after)&&rd(p,DWC+0xc200,&p->gusb2phycfg_after);
            if(ok&&p->config.superspeed){
            ok=rd(p,DWC+0xd024,&p->ss_dwc_before);
            if(ok){p->ss_published|=2;ok=update(p,DWC+0xd024,B(30),B(30));}}break;
        default:ok=0;break;}
        if(!ok||!timely(p))return finish(p,fault(p));++p->phase;p->phase_at=p->last_now;break;}}
    return finish(p,p->phase==READY?A733_USB2_READY:A733_USB2_PENDING);
}
/* The controller's pass check, made without a lock so another task's metadata lock never makes it BUSY. Once READY the
 * host holds every lease it uses, and only this task changes them, so what can end them is a provider's failure:
 * - the clock registry, the rail ledger and the PMIC provider publish theirs in the ledger's power-authority word,
 *   with an atomic OR that is never cleared (a733_clock_leases.c fail, a733_rail_leases.c fault, a733_pmic.c fault);
 *   one acquire load reads all three, and PROVIDER_READY, which SUPPLY waited for, must still be set;
 * - the PCK manager sets its failed flag with a release store (a733_gpu_resources_live);
 * - Type-C revokes, or its attachment's observation lapses (a733_typec_live, against this check's clock reading).
 * None of these failures changes the host's hardware: the containment that follows is bookkeeping, except Type-C
 * dropping connector VBUS, which cannot fault a register access. So a check at each pass of the controller contains
 * as much as one at every access. Returns 1, or -1 having failed the platform. */
static int providers_live(struct a733_usb2_platform *p)
{
    const unsigned word=a733_power_authority_load(&p->rails->authority);
    if((word&A733_POWER_PMIC_TRANSFER)||!(word&A733_POWER_PROVIDER_READY))return -1;
    if(!a733_gpu_resources_live(p->pck))return -1;
    return p->returning?1:a733_typec_live(p->typec,p->attachment.generation,p->last_now);
}
int a733_usb2_platform_live(struct a733_usb2_platform *p,uint64_t generation,uint64_t deadline)
{
    if(!enter(p))return 0;
    if(p->failed||p->phase!=READY||!generation||generation!=p->attachment.generation||
        !deadline){finish(p,fault(p));return -1;}
    p->deadline=deadline;int r=timely(p)?providers_live(p):-1;
    if(r<0)fault(p);finish(p,r<0?A733_USB2_RETAINED:A733_USB2_PENDING);return r;
}
void a733_usb2_platform_lost(struct a733_usb2_platform *p)
{if(enter(p))finish(p,fault(p));}
int a733_usb2_platform_stop(struct a733_usb2_platform *p,uint64_t deadline)
{
    if(!enter(p))return 0;
    if(p->stop_phase==STOPPED){finish(p,A733_USB2_READY);return 1;}
    if(p->failed||!deadline)goto failed;
    if(!p->stop_phase){p->returning=1;p->stop_phase=REAP;p->stop_deadline=deadline;}
    if(deadline<p->stop_deadline)p->stop_deadline=deadline;
    p->deadline=p->stop_deadline;
    if(!timely(p)||p->phase>READY)goto failed;
    int h=health(p);if(h<0)goto failed;if(!h)goto pending;
    if(p->stop_phase==REAP){
        if(p->request.id){
            enum a733_pmic_status r=a733_pmic_reap(p->pmic,&p->request);
            if(r==A733_PMIC_BUSY||r==A733_PMIC_PENDING)goto pending;
            if(r!=A733_PMIC_COMPLETE)goto failed;
            p->request=(struct a733_pmic_request){0};
        }
        /* CLOCKS has not executed until phase advances past it. No native
         * controller access or DMA publication is possible before that. */
        p->stop_phase=p->phase<=CLOCKS?STOPPED:PHY3;
        goto pending;
    }
    if(p->stop_phase==STOPPED){finish(p,A733_USB2_READY);return 1;}
    /* The native stop adapter makes a nonblocking mutex attempt. */
    int lock=SS_STACK_CALL(a733_usb2_platform.enter, p->ops.enter)(p->cookie,p->deadline);
    if(!lock)goto pending;if(lock!=1)goto failed;p->held=1;
    h=observe(p);if(h<0)goto failed;if(!h)goto pending;
    int ok=1;
    switch(p->stop_phase){
    case PHY3:
        if(p->config.superspeed){int r=a733_usb3_phy_stop(p);if(r<0)goto failed;if(!r)goto pending;}
        break;
    case RESTORE_DWC:
        if(p->ss_published&2)ok=update(p,DWC+0xd024,B(30),p->ss_dwc_before&B(30));
        break;
    case PHY2:
        if(p->phase>PHY_SETUP)ok=update(p,PHY+0x10,0x428,8);
        break;
    case ROUTE:ok=update(p,0x06c00008,0x330010,0);break;
    case CLOCK_OFF:
        ok=update(p,CCU+0x1348,B(31),0)&&update(p,CCU+0x1350,B(31),0)&&
           update(p,CCU+0x1354,B(31),0)&&update(p,CCU+0x1364,B(31),0);
        break;
    case RESET_OFF:ok=update(p,CCU+0x135c,B(16),0);break;
    case VERIFY:
        ok=ck(p,CCU+0x1348,B(31),0)&&ck(p,CCU+0x1350,B(31),0)&&
           ck(p,CCU+0x1354,B(31),0)&&ck(p,CCU+0x1364,B(31),0)&&
           ck(p,CCU+0x135c,B(16),0)&&ck(p,0x06c00008,0x330010,0);
        break;
    default:goto failed;
    }
    if(!ok)goto failed;++p->stop_phase;
pending:
    finish(p,A733_USB2_PENDING);return p->stop_phase==STOPPED?1:0;
failed:
    finish(p,fault(p));return -1;
}
uint32_t a733_usb2_platform_mask(uintptr_t a)
{
    switch(a){case CCU+0x13c0:return SERDES_CFG_MASK;case CCU+0x13c4:return SERDES_RESET;
    case CCU+0x1348:return 0x87000000;case CCU+0x1350:return 0x8100001f;
    case CCU+0x1354:case CCU+0x1364:return 0x8700001f;case CCU+0x135c:return B(16);
    case 0x06c00008:return 0x330010;case PHY+0x10:return 0x428;case PHY+0x18:return UINT32_MAX;
    case DWC+0xc200:return 0x80003d58;case DWC+0xc2c0:return B(31)|B(27)|B(17);case DWC+0xc704:return B(31)|B(30);
    case DWC+0xc110:return 0xfff8383b;case DWC+0xc12c:return 0xffc00000;case DWC+0xc630:return 0xff3fff00;
    default:return 0;}
}
int a733_usb2_platform_address(uintptr_t a,unsigned writing)
{
    if(a&3)return 0;if(a733_usb2_platform_mask(a))return 1;if(writing)return 0;
    switch(a){case CCU:case CCU+0xa0:case CCU+0xa8:case CCU+0xac:case CCU+0x500:case CCU+0x580:
    case CCU+0x588:case CCU+0x1908:case CCU+0x1988:case CCU+0x13c0:case CCU+0x13c4:
    case CCU+0x5c0:case CCU+0x5e0:case CCU+0x1b28:case 0x07090160:case 0x0709016c:case 0x070101ac:case PHY+0x28:
    case 0x07067000:case 0x07067008:case 0x07068000:case 0x07068008:
    case 0x03400000:case 0x03400114:case 0x03400214:case 0x03400314:
    case DWC+0xc120:case DWC+0xc1a0:case DWC+0xc140:case DWC+0xc144:case DWC+0xc14c:return 1;
    default:return 0;}
}
