/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "sunstone_stack_callbacks.h"
/* Fixed A733 CCU fields and enable order adapted from pinned ccu-sun60iw2.c
 * and sunxi_ce.c. Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd.
 * All rights reserved. See docs/crypto-application.md. */
#include "a733_ce_clock.h"
#include "a733_clock_reference.h"
#include "a733_fault_order.h"
#define CCU UINT32_C(0x02002000)
#define BIT(n) (UINT32_C(1)<<(n))
#define STABLE (A733_CLOCK_OSC|A733_CLOCK_REF|A733_CLOCK_PERI0|A733_CLOCK_FABRIC)
static int live(struct a733_ce_clock *p)
{
    uint64_t t;
    if(p->self!=p||p->state!=A733_CE_CLOCK_ATTEMPTING||
       SS_STACK_LOAD(a733_ce_clock_ops.authorize, p->ops.authorize)(p->cookie)!=1||
       a733_clock_token_status(p->registry,&p->token)!=A733_CLOCK_OK||
       SS_STACK_LOAD(a733_ce_clock_ops.now_us, p->ops.now_us)(p->cookie,&t)!=1)return 0;
    return a733_monotonic_advance(t,&p->last_now);
}
static int read32(struct a733_ce_clock *p,uintptr_t a,uint32_t *v)
{
    if(!p->held||!live(p)||SS_STACK_LOAD(a733_ce_clock_ops.read, p->ops.read)(p->cookie,a,v)!=1)return 0;
    if(a==CCU+0xac0)p->seen_clk=*v;else if(a==CCU+0xac4)p->seen_bgr=*v;else if(a==CCU+0x5e4)p->seen_mbus=*v;
    return live(p);
}
static int bits(struct a733_ce_clock *p,uintptr_t a,uint32_t mask,uint32_t want)
{uint32_t v;return read32(p,a,&v)&&(v&mask)==want;}
static int update(struct a733_ce_clock *p,uintptr_t a,uint32_t mask,uint32_t want)
{
    uint32_t old,got;
    if(!read32(p,a,&old)||!live(p))return 0;
    uint32_t value=(old&~mask)|(want&mask);
    ++p->writes; /* A refused callback may still leave write completion uncertain. */
    if(SS_STACK_LOAD(a733_ce_clock_ops.write, p->ops.write)(p->cookie,a,value)!=1){p->write_refused=1;return 0;}
    p->write_refused=0;
    return live(p)&&read32(p,a,&got)&&got==value;
}
static int parents(struct a733_ce_clock *p)
{
    uint32_t osc,ref,pll;
    if(!read32(p,UINT32_C(0x07090160),&osc)||!read32(p,CCU,&ref)||
       !a733_clock_ref24_valid(osc,ref)||!read32(p,CCU+0xa0,&pll)||
       !a733_clock_peri0_valid(pll)||
       !bits(p,CCU+0xa8,BIT(31),0)||!bits(p,CCU+0xac,0x8e000000,0))return 0;
    static const unsigned offset[]={0x500,0x580,0x588};
    static const uint32_t masks[]={0x0300001f,0x8700001f,0x8700001f};
    static const unsigned mhz[3][8]={{24,0,0,600,0,0,0,0},
        {24,0,0,600,0,0,0,0},{24,600,0,0,400,0,0,0}};
    uint32_t gates=BIT(11)|BIT(2)|BIT(1);
    for(unsigned i=0;i<3;i++){
        uint32_t v=p->config.fabric[i];unsigned rate=mhz[i][(v>>24)&7],div=(v&31)+1;
        if((v&~masks[i])||(i&&!(v&BIT(31)))||!rate||
           (rate*1000000u)%div||p->config.fabric_hz[i]!=rate*1000000u/div||
           !bits(p,CCU+offset[i],masks[i],v))return 0;
        if(rate==600)gates|=BIT(9);
    }
    return bits(p,CCU+0x1908,gates|(gates<<16),gates|(gates<<16))&&
        bits(p,CCU+0x1988,gates<<16,gates<<16);
}
/* The register mutex for the fault path: long enough to outlast another holder's bounded CCU section (the longest
 * known, a display PLL programme with its lock reads, is well under a millisecond; not measured here), short enough
 * that a lost mutex leaves the fault recorded instead of stalling the task. */
#define FAULT_LOCK_US 10000u
/* A failure after a write ends with the CE as provision wants to find it, reset-held and gated: the reverse of the
 * bring-up, the steps retire takes (bus gate, MBUS gate, clock gate, module gate, both resets, then the source), each
 * skipped when already off and read back. Bit 2 of CCU 0x5e4 is the CE's own; its neighbors and the fabric words
 * 0x500/0x580/0x588 are never written and stay as the board set them (A733_BOARD_FABRIC). The pass has no deadline
 * admission, because the failure may come from the deadline; without the mutex, or after a step that does not read
 * back, it stops and contained stays 0. */
static void contain(struct a733_ce_clock *p)
{
    static const struct {uint32_t offset,mask;} off[]={
        {0xac4,2},{0x5e4,4},{0xac0,BIT(31)},{0xac4,1},{0xac4,0x30000},{0xac0,0x0700001f}};
    uint64_t t;uint32_t v,got;
    if(!p->held){
        int entered=SS_STACK_LOAD(a733_ce_clock_ops.now_us, p->ops.now_us)(p->cookie,&t)!=1 ? 0 :
            SS_STACK_LOAD(a733_ce_clock_ops.enter, p->ops.enter)(p->cookie,t+FAULT_LOCK_US);
        if(entered!=0)p->held=1;
        if(entered!=1)return;
    }
    for(unsigned i=0;i<sizeof(off)/sizeof(*off);++i){
        const uintptr_t a=CCU+off[i].offset;
        if(SS_STACK_LOAD(a733_ce_clock_ops.read, p->ops.read)(p->cookie,a,&v)!=1)return;
        if(!(v&off[i].mask))continue;
        if(SS_STACK_LOAD(a733_ce_clock_ops.write, p->ops.write)(p->cookie,a,v&~off[i].mask)!=1||
           SS_STACK_LOAD(a733_ce_clock_ops.read, p->ops.read)(p->cookie,a,&got)!=1||got!=(v&~off[i].mask))return;
    }
    p->contained=1;
}
static int fail_at(struct a733_ce_clock *p,unsigned line)
{
    if(!p->fail_line)p->fail_line=line;
    if(!p->fault_order){(void)a733_fault_order_take(&p->fault_order);if(p->writes)contain(p);else p->contained=1;}
    p->state=A733_CE_CLOCK_RETAINED;
    /* A failure before any write changed nothing: leave the lock and keep the token, so the owner can end the session
     * normally with its record. After a write the pass above has run: the mutex goes back through retain, which marks
     * the holder faulted, and the token is released. */
    if(p->held){if(p->writes)SS_STACK_LOAD(a733_ce_clock_ops.retain, p->ops.retain)(p->cookie);else SS_STACK_LOAD(a733_ce_clock_ops.leave, p->ops.leave)(p->cookie);p->held=0;}
    if(p->writes)(void)a733_clock_retain(p->registry,&p->token);
    return 0;
}
#define failed(p) fail_at((p),(unsigned)__LINE__)
int a733_ce_clock_provision(struct a733_ce_clock *p,const struct a733_ce_config *c,
    const struct a733_ce_clock_ops *o,void *cookie,struct a733_clock_leases *r,
    const struct a733_clock_token *t)
{
    if(!p||p->state!=A733_CE_CLOCK_NEW||!c||!o||!r||!t||!cookie||
       !c->owner||
       (c->profile!=A733_CE_SHA256_AES128&&c->profile!=A733_CE_TRNG_ONLY)||
       c->health_profile||c->configure_health||!t->id||t->owner!=c->owner||
       t->exclusive!=A733_CLOCK_CE||
       /* The TRNG also holds RC16M (a733_ce_init), which the probe's one token carries. */
       t->shared!=(c->profile==A733_CE_TRNG_ONLY?(STABLE|A733_CLOCK_RC16M):STABLE)||
       !o->authorize||!o->now_us||!o->enter||!o->leave||!o->retain||!o->read||!o->write)return 0;
    const void *objects[]={p,c,o,r,t};
    const size_t sizes[]={sizeof(*p),sizeof(*c),sizeof(*o),sizeof(*r),sizeof(*t)};
    for(unsigned i=0;i<5;i++)for(unsigned j=i+1;j<5;j++)
        if(!a733_ranges_disjoint(objects[i],sizes[i],objects[j],sizes[j]))return 0;
    for(unsigned i=0;i<4;i++)if(c->health[i])return 0;
    *p=(struct a733_ce_clock){.self=p,.config=*c,.ops=*o,.registry=r,.token=*t,
        .cookie=cookie,.state=A733_CE_CLOCK_ATTEMPTING};
    if(!live(p)||SS_STACK_LOAD(a733_ce_clock_ops.enter, p->ops.enter)(cookie,A733_CE_NO_DEADLINE)!=1)return failed(p);
    p->held=1;
    /* The neighbors of the CE's MBUS gate (bit 2 of CCU 0x5e4) belong to other modules and are preserved as they are. */
    uint32_t mbus;
    if(!read32(p,CCU+0x5e4,&mbus))return failed(p);
    p->entry_mbus=mbus;
    const uint32_t neighbors=mbus&0x40302;
    /* The CE is found enabled at entry on the board (CE_CLK_REG 0x81000000, CE_BGR_REG 0x00030003, runs
     * 1793756349340594212-e9227edb): nothing says the boot ROM left its DMA idle, so an enabled CE is first taken
     * down by the exact reverse of the bring-up below, each step read back. That reset-and-gate cycle (CE_BGR_REG
     * CE_SYS_RST bit 17, CE_RST bit 16, gates bits 1 and 0; U-Boot clock_autogen.h:2506-2517) is the exclusion of
     * the predecessor's DMA. A CE that is already held in reset and gated is brought up directly. */
    if(parents(p)&&bits(p,CCU+0xac0,0x8700001f,0x81000000)&&bits(p,CCU+0xac4,0x30003,0x30003)&&
       (mbus&4)){
        /* One fail line per step here and below, so the first failure record names the step. */
        if(!update(p,CCU+0xac4,2,0))return failed(p);
        if(!update(p,CCU+0x5e4,4,0))return failed(p);
        if(!update(p,CCU+0xac0,BIT(31),0))return failed(p);
        if(!update(p,CCU+0xac4,1,0))return failed(p);
        if(!update(p,CCU+0xac4,0x30000,0))return failed(p);
        if(!update(p,CCU+0xac0,0x8700001f,0))return failed(p);
    }
    /* Reset-held and gated, the CE's MBUS gate closed, the neighbors as found. */
    if(!parents(p))return failed(p);
    if(!bits(p,CCU+0xac0,0x8700001f,0))return failed(p);
    if(!bits(p,CCU+0xac4,0x30003,0))return failed(p);
    if(!bits(p,CCU+0x5e4,0x40306,neighbors))return failed(p);
    if(!update(p,CCU+0xac0,0x8700001f,0x01000000))return failed(p);
    if(!update(p,CCU+0xac4,0x30000,0x30000))return failed(p);
    if(!update(p,CCU+0xac4,1,1))return failed(p);
    if(!update(p,CCU+0xac0,BIT(31),BIT(31)))return failed(p);
    if(!update(p,CCU+0x5e4,4,4))return failed(p);
    if(!update(p,CCU+0xac4,2,2))return failed(p);
    if(!parents(p))return failed(p);
    if(!bits(p,CCU+0xac0,0x8700001f,0x81000000))return failed(p);
    if(!bits(p,CCU+0xac4,0x30003,0x30003))return failed(p);
    if(!bits(p,CCU+0x5e4,0x40306,neighbors|4))return failed(p);
    if(!live(p))return failed(p);
    SS_STACK_LOAD(a733_ce_clock_ops.leave, p->ops.leave)(cookie);p->held=0;
    if(!live(p))return failed(p);
    p->state=A733_CE_CLOCK_READY;return 1;
}
uint32_t a733_ce_clock_fail_aux(const struct a733_ce_clock *p)
{
    const uint32_t b=p->seen_bgr,c=p->seen_clk;
    return (b&3u)|(b>>14&12u)|(c&31u)<<4|(c>>24&7u)<<9|(c>>31)<<12|(p->write_refused?1u:0)<<13;
}
int a733_ce_clock_retire(struct a733_ce_clock *p)
{
    if(!p||p->self!=p||p->state!=A733_CE_CLOCK_READY||p->held)return 0;
    /* live() admits only an attempt; a refusal before the first write returns to READY (below). */
    p->state=A733_CE_CLOCK_ATTEMPTING;p->writes=0;
    if(!live(p)||SS_STACK_LOAD(a733_ce_clock_ops.enter, p->ops.enter)(p->cookie,A733_CE_NO_DEADLINE)!=1){p->state=A733_CE_CLOCK_READY;return 0;}
    p->held=1;
    uint32_t mbus;
    if(!read32(p,CCU+0x5e4,&mbus)){SS_STACK_LOAD(a733_ce_clock_ops.leave, p->ops.leave)(p->cookie);p->held=0;p->state=A733_CE_CLOCK_READY;return 0;}
    const uint32_t neighbors=mbus&0x40302;
    /* Exactly the state provision left: enabled, out of reset, the MBUS gate open. */
    if(!parents(p)||!bits(p,CCU+0xac0,0x8700001f,0x81000000)||!bits(p,CCU+0xac4,0x30003,0x30003)||!(mbus&4))
        {SS_STACK_LOAD(a733_ce_clock_ops.leave, p->ops.leave)(p->cookie);p->held=0;p->state=A733_CE_CLOCK_READY;return 0;}
    /* The reverse of the bring-up: bus gate, MBUS gate, clock gate, module gate, both resets, then the source. */
    if(!update(p,CCU+0xac4,2,0)||!update(p,CCU+0x5e4,4,0)||!update(p,CCU+0xac0,BIT(31),0)||
       !update(p,CCU+0xac4,1,0)||!update(p,CCU+0xac4,0x30000,0)||
       !update(p,CCU+0xac0,0x8700001f,0)||
       !parents(p)||!bits(p,CCU+0xac0,0x8700001f,0)||!bits(p,CCU+0xac4,0x30003,0)||
       !bits(p,CCU+0x5e4,0x40306,neighbors)||!live(p))return failed(p);
    SS_STACK_LOAD(a733_ce_clock_ops.leave, p->ops.leave)(p->cookie);p->held=0;
    p->state=A733_CE_CLOCK_RETIRED;return 1;
}
