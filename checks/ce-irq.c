/* SPDX-License-Identifier: Apache-2.0 */
/* Host-RTOS check of drivers/crypto/a733_ce_events.c + drivers/crypto/a733_ce.c:
 * - normal INTID 200 refill completion with zero 50 us wakes and zero CE MMIO in ISR;
 * - fast completion firing during SUBMIT before prepare() runs;
 * - completion racing unmask in WAIT (even under edge-only GIC delivery);
 * - GICD_CTLR.RWP busy deferring SUBMIT rather than starting with INTID 200 masked;
 * - retirement with INTID 200 active and pending;
 * - refusal when secure INTID 201 is unmasked, route targets another core, or trigger/priority mismatches;
 * - a fault: the CE's own block reset and gated (CE_BGR_REG, CE_CLK_REG, its MBUS gate bit), its neighbors and every
 *   parent word untouched, the fault order taken and the token released; with the register lock unavailable, nothing
 *   written and the record saying so. */
#include "host_rtos.h"
#include "a733_ce.h"
#include "a733_ce_events.h"
#include "a733_clock_leases.h"
#include "a733_gic_priority.h"
#include "sunstone_deadline.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define GIC UINT32_C(0x03400000)
#define CCU UINT32_C(0x02002000)
#define NS  UINT32_C(0x04603000)
#define BIT200 (UINT32_C(1)<<8)
#define BIT201 (UINT32_C(1)<<9)

static struct {
    uint32_t icfgr, prio, isenabler, ispendr, isactiver, rwp_busy, clears;
    uint64_t irouter;
    uint32_t ce_tda0, ce_tda1, ce_icr, ce_isr, ce_tlr, ce_esr, ce_lpc;
    uint32_t ce_clk, ce_bgr, mbus; /* CCU 0xac0, 0xac4 and 0x5e4: the CE's own words, and its MBUS gate's neighbors. */
    unsigned in_isr, isr_ce_accesses, ce_reads, ce_writes, lock_held, lock_busy;
    unsigned fast_complete, edge_mode, mask_calls, rearm_calls, authorize_uncertain;
} model;

static struct a733_clock_leases clocks;
static struct a733_clock_holder clock_holders[4];
static struct a733_clock_token token;
static struct a733_ce engine;
static struct a733_ce_events events;
static _Alignas(64) struct a733_ce_memory ce_mem;
static TaskHandle_t owner_task;

static uint32_t ce_gic_read(uintptr_t a)
{
    switch(a-GIC){
    case 0x000: return model.rwp_busy ? (UINT32_C(1)<<31) : 0u;
    case 0x118: return model.isenabler;
    case 0x218: return model.ispendr;
    case 0x318: return model.isactiver;
    case 0x4c8: return model.prio;
    case 0xc30: return model.icfgr;
    default: assert(0); return 0;
    }
}
static void ce_gic_write(uintptr_t a,uint32_t v)
{
    if(a==GIC+0x298){
        assert(!(model.isactiver&v));
        model.ispendr&=~v;
        ++model.clears;
        return;
    }
    assert(0);
}
static uint64_t ce_gic_route(uintptr_t a)
{
    assert(a==GIC+0x6640);
    return model.irouter;
}

static void deliver_ce_irq(void *unused)
{
    (void)unused;
    if(!(model.isenabler&BIT200))return;
    model.in_isr=1;
    model.isactiver|=BIT200;
    a733_ce_events_irq(&events);
    model.isactiver&=~BIT200;
    model.in_isr=0;
    assert(model.isr_ce_accesses==0);
}

int gicv3_spi_mask(const struct gicv3_spi *s)
{
    assert(s&&s->distributor==GIC&&s->intid==A733_CE_NS_INTID);
    ++model.mask_calls;
    model.isenabler&=~BIT200;
    return 1;
}
int gicv3_spi_rearm(const struct gicv3_spi *s)
{
    assert(s&&s->distributor==GIC&&s->intid==A733_CE_NS_INTID);
    ++model.rearm_calls;
    if(model.rwp_busy)return 0;
    model.isenabler|=BIT200;
    /* Level-sensitive line: if CE_ISR & CE_ICR is already high and not edge-only, deliver immediately. */
    if(!model.edge_mode&&(model.ce_icr&4u)&&(model.ce_isr&0x30u)){
        model.ispendr|=BIT200;
        deliver_ce_irq(NULL);
    }
    return 1;
}
int gicv3_spi_masked(const struct gicv3_spi *s)
{
    assert(s&&s->distributor==GIC&&s->intid==A733_CE_NS_INTID);
    if(model.rwp_busy)return 0;
    return (model.isenabler&BIT200)?-1:1;
}

#define A733_CE_EVENTS_MMIO_DEFINED 1
#include "a733_ce_events.c"

static int ce_now(void *v,uint64_t *out){(void)v;*out=host_time_us();return 1;}
static int ce_authorize(void *v,const struct a733_ce_config *c,const struct a733_clock_token *t,const struct a733_ce_memory *m)
{(void)v;(void)c;(void)t;(void)m;assert(!(model.isenabler&(BIT200|BIT201)));return model.authorize_uncertain?2:1;}
static int ce_enter(void *v,uint64_t d){(void)v;(void)d;if(model.lock_busy)return 0;assert(!model.lock_held);model.lock_held=1;return 1;}
static void ce_leave(void *v){(void)v;assert(model.lock_held);model.lock_held=0;}
/* As a733_platform_lock_retain: the lock is given back. */
static void ce_retain(void *v){(void)v;assert(model.lock_held);model.lock_held=0;}
static int ce_sync(void *v,struct a733_ce_memory *m,enum a733_ce_sync s)
{(void)v;(void)m;(void)s;assert(!model.in_isr);return 1;}

static void hw_complete(void *unused)
{
    (void)unused;
    for(unsigned i=0;i<32;++i)ce_mem.output[i]=(uint8_t)(0xa0u+i);
    model.ce_isr|=0x10u;
    model.ispendr|=BIT200;
    if((model.ce_icr&4u)&&(model.isenabler&BIT200))deliver_ce_irq(NULL);
}

static int ce_read(void *v,uintptr_t a,uint32_t *out)
{
    (void)v;
    if(model.in_isr)++model.isr_ce_accesses;
    assert(!model.in_isr&&model.lock_held);
    ++model.ce_reads;
    switch(a){
    case UINT32_C(0x07090160): *out=0x10000003u; return 1;
    case CCU: *out=0xf8000000u|(79u<<8)|(79u<<16); return 1;
    case CCU+0xa0: *out=0xfe000000u|(99u<<8)|(1u<<20); return 1;
    case CCU+0xa8: case CCU+0xac: *out=0; return 1;
    case CCU+0x500: *out=0x03000001u; return 1;
    case CCU+0x580: *out=0x83000000u; return 1;
    case CCU+0x588: *out=0x84000000u; return 1;
    case CCU+0x1908: *out=0x0a060a06u; return 1;
    case CCU+0x1988: *out=0x0a060000u; return 1;
    case CCU+0xac0: *out=model.ce_clk; return 1;
    case CCU+0xac4: *out=model.ce_bgr; return 1;
    case CCU+0x5e4: *out=model.mbus; return 1;
    case NS+0x00: *out=model.ce_tda0; return 1;
    case NS+0x04: *out=model.ce_tda1; return 1;
    case NS+0x08: *out=model.ce_icr; return 1;
    case NS+0x0c: *out=model.ce_isr; return 1;
    case NS+0x10: *out=model.ce_tlr; return 1;
    case NS+0x18: *out=model.ce_esr; return 1;
    case NS+0xd0: *out=model.ce_lpc; return 1;
    default: assert(0); return 0;
    }
}
static int ce_write(void *v,uintptr_t a,uint32_t val)
{
    (void)v;
    if(model.in_isr)++model.isr_ce_accesses;
    assert(!model.in_isr&&model.lock_held);
    ++model.ce_writes;
    switch(a){
    case NS+0x00: model.ce_tda0=val; return 1;
    case NS+0x04: model.ce_tda1=val; return 1;
    case NS+0x08: model.ce_icr=val; return 1;
    case NS+0x0c: model.ce_isr&=~val; if(!model.ce_isr)model.ispendr&=~BIT200; return 1;
    case NS+0x10:
        model.ce_tlr=0; /* self-clearing load trigger */
        if(model.fast_complete)hw_complete(NULL);
        return 1;
    case NS+0xd0: model.ce_lpc=val; return 1;
    /* The native adapter's rule (a733_ce_native_write): only the CE's own bits, only cleared. Every other CCU word,
     * the fabric and PLL words among them, takes the default. */
    case CCU+0xac0: assert(!((model.ce_clk^val)&~UINT32_C(0x8700001f))&&!(val&~model.ce_clk)); model.ce_clk=val; return 1;
    case CCU+0xac4: assert(!((model.ce_bgr^val)&~UINT32_C(0x30003))&&!(val&~model.ce_bgr)); model.ce_bgr=val; return 1;
    case CCU+0x5e4: assert((model.mbus^val)==4u&&!(val&4u)); model.mbus=val; return 1;
    default: assert(0); return 0;
    }
}

static void setup_ce(void)
{
    memset(&model,0,sizeof(model));
    memset(&clocks,0,sizeof(clocks));
    memset(clock_holders,0,sizeof(clock_holders));
    memset(&token,0,sizeof(token));
    memset(&engine,0,sizeof(engine));
    memset(&events,0,sizeof(events));
    memset(&ce_mem,0,sizeof(ce_mem));
    model.prio=A733_GIC_NS_VIEW(CE_IRQ_STORED_PRIORITY);
    model.irouter=(uint64_t)portGET_CORE_ID()<<8;
    model.ce_lpc=2u;
    model.ce_clk=0x81000000u;model.ce_bgr=0x30003u;model.mbus=0x40306u;
    assert(a733_clock_leases_init(&clocks,ce_now,NULL,A733_CLOCK_HOLDERS(clock_holders)));
    assert(a733_clock_acquire(&clocks,1u,
        A733_CLOCK_PERI0|A733_CLOCK_REF|A733_CLOCK_OSC|A733_CLOCK_FABRIC|A733_CLOCK_RC16M,
        A733_CLOCK_CE,UINT64_C(60000000),&token)==A733_CLOCK_OK);
    struct a733_ce_config cfg={
        .owner=1u,
        .descriptor_physical=0x44000000u,.output_physical=0x44000100u,
        .fabric={0x03000001u,0x83000000u,0x84000000u},
        .fabric_hz={300000000u,600000000u,400000000u},
        .profile=A733_CE_TRNG_ONLY,
    };
    struct a733_ce_ops ops={
        .now_us=ce_now,.authorize=ce_authorize,.enter=ce_enter,.leave=ce_leave,
        .retain=ce_retain,.read=ce_read,.write=ce_write,.sync=ce_sync,
    };
    assert(a733_ce_init(&engine,&cfg,&ops,NULL,&clocks,&token,&ce_mem));
    assert(a733_ce_events_init(&events,&engine,owner_task));
}

static void submit_to_wait(uint64_t deadline)
{
    uint8_t block[32];
    assert(a733_ce_request(&engine,deadline)==A733_CE_PENDING);
    while(!a733_ce_waiting(&engine)){
        if(a733_ce_submitting(&engine))assert(a733_ce_events_arm_before_submit(&events)==1);
        assert(a733_ce_poll(&engine,block)==A733_CE_PENDING);
    }
}

static void owner(void *unused)
{
    (void)unused;
    owner_task=xTaskGetCurrentTaskHandle();
    assert(sunstone_deadline_register());

    /* Case 1: normal interrupt-driven refill — zero 50 us wakes, one wake at +1200 us, zero CE MMIO in ISR. */
    setup_ce();
    assert(a733_ce_events_begin(&events)==1);
    const uint64_t start=host_time_us(), dl=start+2000000u;
    submit_to_wait(dl);
    uint64_t until=start+5000000u;
    assert(a733_ce_events_prepare(&events,&until)==0);
    assert(until==dl&&!events.masked); /* Bounded by 2 s CE deadline, NOT 50 us! */
    const uint64_t done_at=start+1200u;
    host_irq_at(done_at,hw_complete,NULL);
    const unsigned reads_before=model.ce_reads;
    assert(sunstone_deadline_wait_until(until)==SUNSTONE_DEADLINE_NOTIFIED);
    assert(host_time_us()==done_at); /* Slept straight through 1200 us with zero 50 us wakes! */
    assert(model.ce_reads==reads_before&&model.isr_ce_accesses==0);
    assert(atomic_load(&events.interrupts)==1&&events.masked&&atomic_load(&events.pending)==1);
    assert(a733_ce_events_prepare(&events,&until)==1);
    uint8_t block[32]={0};
    assert(a733_ce_poll(&engine,block)==A733_CE_RANDOM&&block[0]==0xa0u&&a733_ce_events_disarm(&events));

    /* Case 2: fast completion firing synchronously during SUBMIT before prepare() runs. */
    model.fast_complete=1;
    const unsigned irqs_before=atomic_load(&events.interrupts);
    submit_to_wait(host_time_us()+2000000u);
    assert(atomic_load(&events.interrupts)==irqs_before+1&&atomic_load(&events.pending)==1&&events.masked);
    until=host_time_us()+5000000u;
    assert(a733_ce_events_prepare(&events,&until)==1); /* Ready immediately — zero sleep! */
    memset(block,0,sizeof(block));
    assert(a733_ce_poll(&engine,block)==A733_CE_RANDOM&&block[31]==0xbfu&&a733_ce_events_disarm(&events));
    model.fast_complete=0;

    /* Case 3: completion racing unmask in WAIT (edge-only GIC model — re-enabling does not re-fire edge). */
    model.edge_mode=1;
    submit_to_wait(host_time_us()+2000000u);
    /* Simulate spurious mask leaving masked==1 while hardware completes before unmask. */
    assert(a733_ce_events_disarm(&events));
    hw_complete(NULL);
    assert(atomic_load(&events.pending)==0&&events.masked==1&&(model.ce_isr&0x30u)!=0);
    until=host_time_us()+5000000u;
    /* Must detect completion via task-context CE_ISR_NS read after unmask and return 1 (not 0)! */
    assert(a733_ce_events_prepare(&events,&until)==1);
    assert(model.isr_ce_accesses==0);
    memset(block,0,sizeof(block));
    assert(a733_ce_poll(&engine,block)==A733_CE_RANDOM&&block[0]==0xa0u&&a733_ce_events_disarm(&events));
    model.edge_mode=0;

    /* Case 4: GICD_CTLR.RWP busy defers SUBMIT instead of starting CE with INTID 200 masked. */
    assert(a733_ce_request(&engine,host_time_us()+2000000u)==A733_CE_PENDING);
    assert(a733_ce_poll(&engine,block)==A733_CE_PENDING); /* PREPARE -> SUBMIT */
    assert(a733_ce_submitting(&engine));
    model.rwp_busy=1;
    assert(a733_ce_events_arm_before_submit(&events)==0&&events.masked&&!(model.isenabler&BIT200));
    model.rwp_busy=0;
    assert(a733_ce_events_arm_before_submit(&events)==1&&!events.masked&&(model.isenabler&BIT200));
    assert(a733_ce_poll(&engine,block)==A733_CE_PENDING&&a733_ce_waiting(&engine));
    hw_complete(NULL);
    assert(a733_ce_poll(&engine,block)==A733_CE_RANDOM&&a733_ce_events_disarm(&events));

    /* Case 5: retirement with INTID 200 active and pending (must wait for !active, then clear pending). */
    model.isenabler|=BIT200;events.masked=0;
    model.isactiver|=BIT200;model.ispendr|=BIT200;
    const unsigned clears0=model.clears;
    assert(a733_ce_events_retire(&events)==0&&events.masked&&!(model.isenabler&BIT200)&&model.clears==clears0);
    model.isactiver&=~BIT200;
    assert(a733_ce_events_retire(&events)==1&&events.retired&&!(model.ispendr&BIT200)&&model.clears==clears0+1);
    assert(!(model.isenabler&(BIT200|BIT201)));

    /* Case 6: route/security/config refusals (secure INTID 201 enabled, wrong core, edge ICFGR, wrong priority). */
    for(unsigned bad=0;bad<4;++bad){
        setup_ce();
        if(bad==0)model.isenabler|=BIT201;
        else if(bad==1)model.irouter=((uint64_t)(portGET_CORE_ID()+1u))<<8;
        else if(bad==2)model.icfgr=UINT32_C(2)<<16;
        else model.prio=0u;
        assert(a733_ce_events_begin(&events)==0&&atomic_load(&events.failed)==1);
    }

    /* Case 7: a task that ends in an error status faults the controller. The fault ends with the CE's own block reset
     * and gated in the order of its retirement, the neighbors of its MBUS gate as they were, no other word written, a
     * fault order number taken and the clock token released. */
    setup_ce();
    assert(a733_ce_events_begin(&events)==1);
    submit_to_wait(host_time_us()+2000000u);
    model.ce_esr=1u;hw_complete(NULL);
    assert(a733_ce_poll(&engine,block)==A733_CE_RETAINED&&engine.fault&&engine.fail_line);
    assert(engine.contained==A733_CE_CONTAINED&&!model.lock_held);
    assert(!(model.ce_clk&UINT32_C(0x8700001f))&&!(model.ce_bgr&UINT32_C(0x30003))&&model.mbus==0x40302u);
    const uint32_t first=engine.fault_order;
    assert(first&&a733_clock_token_status(&clocks,&token)==A733_CLOCK_INVALID);
    assert(a733_ce_poll(&engine,block)==A733_CE_RETAINED&&engine.fault_order==first); /* one number per fault */
    (void)a733_ce_events_disarm(&events);

    /* Case 8: a fault outside the register lock (an authorization that answers neither yes nor no) while another holder
     * keeps the lock past the fault path's wait: nothing is written, the record says the block may still be clocked,
     * and the token is released all the same. */
    setup_ce();
    assert(a733_ce_request(&engine,host_time_us()+2000000u)==A733_CE_PENDING);
    model.lock_busy=1;model.authorize_uncertain=1;
    const unsigned writes=model.ce_writes;
    assert(a733_ce_poll(&engine,block)==A733_CE_RETAINED&&engine.contained==A733_CE_CONTAIN_NO_LOCK);
    assert(model.ce_writes==writes&&model.ce_clk==0x81000000u&&model.ce_bgr==0x30003u&&model.mbus==0x40306u);
    assert(engine.fault_order>first&&a733_clock_token_status(&clocks,&token)==A733_CLOCK_INVALID);
    model.lock_busy=0;model.authorize_uncertain=0;

    puts("PASS CE INTID 200: interrupt-driven refill, fast completion, unmask race, RWP defer, pending/active retirement and route checks");
    puts("PASS CE fault: own block reset and gated, neighbors and parents untouched, fault order taken, token released; no lock, no write");
}

int main(void)
{
    host_rtos_run(owner,NULL,4,6000000);
    return 0;
}
