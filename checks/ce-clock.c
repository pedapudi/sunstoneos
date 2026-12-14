/* The CE clock bring-up (drivers/crypto/a733_ce_clock.c) against a register model that enforces the native write rules. */
#define _POSIX_C_SOURCE 200809L
#include "a733_ce_clock.h"
#include "sunstone_crumb.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#define CCU UINT32_C(0x02002000)
struct reg {uintptr_t a;uint32_t v;};
struct model {
    struct a733_clock_leases registry;
    struct a733_clock_holder clock_holders[4];

    struct a733_clock_token token;
    struct reg regs[40];unsigned count;
    _Atomic uint64_t now;
    unsigned held,retained,left,writes;
    uintptr_t stuck; /* A register whose writes are accepted but never take effect. */
    uintptr_t refuse; /* A register whose writes the callback refuses. */
    unsigned flip_after;uint32_t flip_bits; /* After that many writes, another writer flips these 0x5e4 bits. */
    unsigned fault_on_write; /* After that many writes, the registry faults. */
    /* The next registry section that samples the time stays inside the registry until the waiting call returns or
     * has been waiting for HOLD_NS. */
    _Atomic unsigned hold,inside,calling,returned;
    uint32_t log[32][2];
};
static uint32_t *reg(struct model *m,uintptr_t a)
{
    for(unsigned i=0;i<m->count;++i)if(m->regs[i].a==a)return &m->regs[i].v;
    assert(m->count<40);m->regs[m->count]=(struct reg){a,0};return &m->regs[m->count++].v;
}
#define HOLD_NS INT64_C(250000000)
static int64_t monotonic_ns(void)
{struct timespec t;assert(!clock_gettime(CLOCK_MONOTONIC,&t));return (int64_t)t.tv_sec*1000000000+t.tv_nsec;}
static int now(void *v,uint64_t *n)
{
    struct model *m=v;
    if(atomic_exchange(&m->hold,0)){
        atomic_store(&m->inside,1);
        while(!atomic_load(&m->calling))sched_yield();
        const int64_t start=monotonic_ns();
        while(!atomic_load(&m->returned)&&monotonic_ns()-start<HOLD_NS)sched_yield();
    }
    *n=atomic_fetch_add_explicit(&m->now,1,memory_order_relaxed)+1;
    return 1;
}
static int authorize(void *v){(void)v;return 1;}
static int enter(void *v,uint64_t d){struct model *m=v;(void)d;assert(!m->held);m->held=1;return 1;}
static void leave(void *v){struct model *m=v;assert(m->held);m->held=0;++m->left;}
/* A holder's fault gives the register mutex back (a733_platform_lock_retain). */
static void retain(void *v){struct model *m=v;assert(m->held);m->held=0;++m->retained;}
static int read_reg(void *v,uintptr_t a,uint32_t *out)
{
    struct model *m=v;assert(m->held);*out=*reg(m,a);
    return 1;
}
/* The native allowlist (a733_ce_native.c a733_ce_clock_native_write): the same transitions, up and down. */
static int write_reg(void *v,uintptr_t a,uint32_t value)
{
    struct model *m=v;assert(m->held);
    uint32_t old=*reg(m,a),mask;
    if(a==CCU+0xac0){
        mask=0x8700001f;uint32_t from=old&mask,to=value&mask;
        if(!((from==0&&to==0x01000000)||(from==0x01000000&&to==0x81000000)||
             (from==0x81000000&&to==0x01000000)||(from==0x01000000&&to==0)))return 0;
    }else if(a==CCU+0xac4){
        mask=0x30003;uint32_t from=old&mask,to=value&mask;
        if(!((from==0&&to==0x30000)||(from==0x30000&&to==0x30001)||(from==0x30001&&to==0x30003)||
             (from==0x30003&&to==0x30001)||(from==0x30001&&to==0x30000)||(from==0x30000&&to==0)))return 0;
    }else if(a==CCU+0x5e4){
        mask=4;if((old&4)==(value&4))return 0;
    }else return 0;
    if((old^value)&~mask)return 0;
    if(a==m->refuse)return 0;
    if(m->writes<32){m->log[m->writes][0]=(uint32_t)(a-CCU);m->log[m->writes][1]=value;}
    ++m->writes;
    if(a!=m->stuck)*reg(m,a)=value;
    if(m->flip_bits&&m->writes==m->flip_after)*reg(m,CCU+0x5e4)^=m->flip_bits;
    if(m->fault_on_write&&m->writes==m->fault_on_write){
        m->fault_on_write=0;
        atomic_store_explicit(&m->registry.failed,1,memory_order_release);
    }
    return 1;
}
static void setup(struct model *m,uint32_t clk,uint32_t bgr,uint32_t mbus)
{
    memset(m,0,sizeof(*m));
    assert(a733_clock_leases_init(&m->registry,now,m,A733_CLOCK_HOLDERS(m->clock_holders)));
    a733_clock_mask_t shared=A733_CLOCK_PERI0|A733_CLOCK_REF|A733_CLOCK_OSC|A733_CLOCK_FABRIC|A733_CLOCK_RC16M;
    assert(a733_clock_acquire(&m->registry,5,shared,A733_CLOCK_CE,1000000,&m->token)==A733_CLOCK_OK);
    *reg(m,0x07090160)=0x10000003;*reg(m,CCU)=0xf8000000|79u<<8|79u<<16;
    *reg(m,CCU+0xa0)=0xfe000000|99u<<8|1u<<20;
    *reg(m,CCU+0x1908)=0x0a060a06;*reg(m,CCU+0x1988)=0x0a060000;
    *reg(m,CCU+0xac0)=clk;*reg(m,CCU+0xac4)=bgr;*reg(m,CCU+0x5e4)=mbus;
}
static enum a733_ce_profile profile=A733_CE_TRNG_ONLY;
static int provision(struct model *m,struct a733_ce_clock *clock)
{
    struct a733_ce_config c={.owner=5,.profile=profile,
        .fabric={0x03000001,0x83000000,0x84000000},.fabric_hz={300000000,600000000,400000000}};
    for(unsigned i=0;i<3;++i)*reg(m,CCU+(unsigned[]){0x500,0x580,0x588}[i])=c.fabric[i];
    const struct a733_ce_clock_ops ops={authorize,now,enter,leave,retain,read_reg,write_reg};
    memset(clock,0,sizeof(*clock));
    return a733_ce_clock_provision(clock,&c,&ops,m,&m->registry,&m->token);
}
static struct {
    struct model *m;
    _Atomic unsigned stop;
    _Atomic uint64_t ops;
} peer;

static void *clock_peer(void *unused)
{
    (void)unused;
    struct a733_clock_token ths={0},sd={0};
    assert(a733_clock_acquire(&peer.m->registry,9u,A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC,
                              A733_CLOCK_THS,UINT64_C(100000000),&ths)==A733_CLOCK_OK);
    while(!atomic_load_explicit(&peer.stop,memory_order_acquire)){
        assert(a733_clock_token_status(&peer.m->registry,&ths)==A733_CLOCK_OK);
        assert(a733_clock_acquire(&peer.m->registry,10u,A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC,
                                  A733_CLOCK_SDC0,UINT64_C(100000000),&sd)==A733_CLOCK_OK);
        assert(a733_clock_token_status(&peer.m->registry,&sd)==A733_CLOCK_OK);
        assert(a733_clock_release(&peer.m->registry,&sd,UINT64_C(100000000))==A733_CLOCK_OK);
        atomic_fetch_add_explicit(&peer.ops,1,memory_order_relaxed);
    }
    assert(a733_clock_release(&peer.m->registry,&ths,UINT64_C(100000000))==A733_CLOCK_OK);
    return NULL;
}

static void *held_acquire(void *v)
{
    struct model *m=v;struct a733_clock_token ths;
    assert(a733_clock_acquire(&m->registry,9u,A733_CLOCK_FABRIC|A733_CLOCK_REF|A733_CLOCK_OSC,
                              A733_CLOCK_THS,UINT64_C(100000000),&ths)==A733_CLOCK_OK);
    return NULL;
}

int main(void)
{
    struct model m;struct a733_ce_clock clock;
    /* The board's entry state: enabled and out of reset, the MBUS word with only the CE bit (queue entry of the first
     * entropy run: CE_CLK 0x81000000, CE_BGR 0x30003, CCU 0x5e4 = 4). Taken down, then brought up, in the vendor order. */
    setup(&m,0x81000000,0x30003,4);
    assert(provision(&m,&clock)==1&&clock.state==A733_CE_CLOCK_READY&&!m.held&&!m.retained);
    assert(*reg(&m,CCU+0xac0)==0x81000000&&*reg(&m,CCU+0xac4)==0x30003&&*reg(&m,CCU+0x5e4)==4);
    static const uint32_t order[][2]={
        {0xac4,0x30001},{0x5e4,0},{0xac0,0x01000000},{0xac4,0x30000},{0xac4,0},{0xac0,0},   /* the cycle, reversed bring-up */
        {0xac0,0x01000000},{0xac4,0x30000},{0xac4,0x30001},{0xac0,0x81000000},{0x5e4,4},{0xac4,0x30003}};
    assert(m.writes==12);
    for(unsigned i=0;i<12;++i)assert(m.log[i][0]==order[i][0]&&m.log[i][1]==order[i][1]);
    /* The OS owner's profile, the TRNG with the hash and AES units: the same token (with RC16M) and the same sequence.
     * The hash and AES units alone must not hold RC16M. */
    profile=A733_CE_TRNG_SHA256_AES128;setup(&m,0x81000000,0x30003,4);
    assert(provision(&m,&clock)==1&&clock.state==A733_CE_CLOCK_READY&&m.writes==12);
    profile=A733_CE_SHA256_AES128;setup(&m,0x81000000,0x30003,4);
    assert(!provision(&m,&clock)&&m.writes==0);
    profile=A733_CE_TRNG_ONLY;
    /* Neighbors are preserved wherever they stand: the older capture had bits 1, 8 and 18 set as well. */
    setup(&m,0x81000000,0x30003,0x40306);
    assert(provision(&m,&clock)==1&&*reg(&m,CCU+0x5e4)==0x40306&&m.writes==12);
    /* Held in reset and gated: brought up directly, six writes. */
    setup(&m,0,0,0x40302);
    assert(provision(&m,&clock)==1&&*reg(&m,CCU+0xac0)==0x81000000&&*reg(&m,CCU+0xac4)==0x30003&&
           *reg(&m,CCU+0x5e4)==0x40306&&m.writes==6);
    /* Half-enabled (resets released, gate off, clock source set): neither state; refused before any write, the lock
     * left and the token kept, and the failure names its source line. */
    setup(&m,0x01000000,0x30000,0);
    assert(!provision(&m,&clock)&&m.writes==0&&!m.held&&!m.retained&&m.left==1&&clock.fail_line);
    assert(a733_clock_token_status(&m.registry,&m.token)==A733_CLOCK_OK);
    /* Retirement: a READY CE is taken down by the same reverse sequence, each step read back, and the lock left. */
    setup(&m,0x81000000,0x30003,4);
    assert(provision(&m,&clock)==1);
    unsigned before=m.writes,left=m.left;
    assert(a733_ce_clock_retire(&clock)==1&&clock.state==A733_CE_CLOCK_RETIRED&&!m.held&&!m.retained&&m.left==left+1);
    assert(m.writes==before+6&&*reg(&m,CCU+0xac0)==0&&*reg(&m,CCU+0xac4)==0&&*reg(&m,CCU+0x5e4)==0);
    for(unsigned i=0;i<6;++i)assert(m.log[before+i][0]==order[i][0]&&m.log[before+i][1]==order[i][1]);
    /* Retired is final: neither a second retirement nor a bring-up follows. */
    assert(!a733_ce_clock_retire(&clock)&&m.writes==before+6);
    /* Neighbors stay as found through the retirement too. */
    setup(&m,0,0,0x40302);
    assert(provision(&m,&clock)==1&&a733_ce_clock_retire(&clock)==1&&*reg(&m,CCU+0x5e4)==0x40302);
    /* A CE that is not in the state provision left (here its bus gate was closed behind the owner's back) is refused
     * before any write: the lock left, the clock still READY and the token unretained. */
    setup(&m,0,0,0);
    assert(provision(&m,&clock)==1);
    *reg(&m,CCU+0xac4)=0x30001;before=m.writes;left=m.left;
    assert(!a733_ce_clock_retire(&clock)&&clock.state==A733_CE_CLOCK_READY&&m.writes==before&&!m.held&&m.left==left+1&&!m.retained);
    assert(a733_clock_token_status(&m.registry,&m.token)==A733_CLOCK_OK);
    /* A write that does not read back (the module gate stuck on) retains the lock and the token: never released. */
    setup(&m,0,0,0);
    assert(provision(&m,&clock)==1);
    m.stuck=CCU+0xac0;before=m.writes;
    assert(!a733_ce_clock_retire(&clock)&&clock.state==A733_CE_CLOCK_RETAINED&&!m.held&&m.retained==1);
    assert(a733_clock_token_status(&m.registry,&m.token)!=A733_CLOCK_OK);
    /* The fault path meets the same stuck gate and stops there: the record says the CE may still be clocked. */
    assert(!clock.contained&&clock.fault_order&&(*reg(&m,CCU+0xac0)&0x80000000u));
    /* The first failure record's words. Another writer sets 0x5e4 bit 8 after the bring-up's last write: the bring-up
     * fails at its own 0x5e4 check line with both 0x5e4 words recorded, and the record's aux holds CE_CLK and CE_BGR. */
    setup(&m,0x81000000,0x30003,4);m.flip_after=12;m.flip_bits=0x100;
    assert(!provision(&m,&clock)&&clock.fail_line==CE_LINE_MBUS_UP&&clock.state==A733_CE_CLOCK_RETAINED&&m.retained==1);
    assert(clock.entry_mbus==4&&clock.seen_mbus==0x104&&clock.seen_clk==0x81000000&&clock.seen_bgr==0x30003&&!clock.write_refused);
    assert(a733_ce_clock_fail_aux(&clock)==(3u|12u|1u<<9|1u<<12)); /* BGR bits 0, 1, 16, 17; CLK bits 24 and 31 */
    /* The words apps/os/ce.c gives board_fail_note, for the decoder case in checks/ce-clock.py. */
    printf("RECORD %#x %#x %#x\n",SUNSTONE_CRUMB_FAIL_CE<<12|(clock.fail_line&0xfffu)|a733_ce_clock_fail_aux(&clock)<<16,
        clock.seen_mbus,clock.entry_mbus);
    /* Model case, a fault after the bring-up's writes: the CE ends reset-held and gated, its MBUS gate closed and its
     * source cleared, each read back, so provision can start it again from reset; the other writer's 0x5e4 bit and the
     * fabric words 0x500/0x580/0x588 are as they were; the lock is given back, the token released, the fault numbered. */
    assert(clock.contained&&clock.fault_order&&!m.held);
    assert(!(*reg(&m,CCU+0xac0)&0x8700001fu)&&!(*reg(&m,CCU+0xac4)&0x30003u)&&*reg(&m,CCU+0x5e4)==0x100);
    assert(*reg(&m,CCU+0x500)==0x03000001&&*reg(&m,CCU+0x580)==0x83000000&&*reg(&m,CCU+0x588)==0x84000000);
    assert(a733_clock_token_status(&m.registry,&m.token)==A733_CLOCK_INVALID);
    /* A bring-up write that does not read back fails at that step's own line, and is not a refused write. */
    setup(&m,0x81000000,0x30003,4);m.stuck=CCU+0x5e4;
    assert(!provision(&m,&clock)&&!clock.write_refused);
    assert(clock.fail_line==CE_LINE_CYCLE_MBUS&&clock.seen_mbus==4); /* the cycle's MBUS write, the first 0x5e4 write */
    /* A write the callback refuses is marked as refused, at the same step's line. */
    setup(&m,0,0,0);m.refuse=CCU+0xac4;
    assert(!provision(&m,&clock)&&clock.write_refused&&clock.fail_line==CE_LINE_BGR_RESETS);
    assert(a733_ce_clock_fail_aux(&clock)>>13==1u&&(a733_ce_clock_fail_aux(&clock)>>4&0x1ffu)==1u<<5);
    /* A registry fault fails the bring-up at the step that meets it. */
    setup(&m,0x81000000,0x30003,4);m.fault_on_write=11;
    assert(!provision(&m,&clock)&&clock.fail_line==CE_LINE_MBUS_SET&&clock.state==A733_CE_CLOCK_RETAINED&&m.retained==1);
    /* A call that arrives while another thread is inside the registry waits for that section and then answers: the
     * registry's own lock is never a result. The peer's acquire stays inside its section until the status call has
     * returned or has waited HOLD_NS, so a registry that answered BUSY to contention would do so here. */
    setup(&m,0x81000000,0x30003,4);
    pthread_t holder;
    atomic_store(&m.hold,1);assert(pthread_create(&holder,NULL,held_acquire,&m)==0);
    while(!atomic_load(&m.inside))sched_yield();
    atomic_store(&m.calling,1);
    const enum a733_clock_result waited=a733_clock_token_status(&m.registry,&m.token);
    atomic_store(&m.returned,1);
    assert(pthread_join(holder,NULL)==0);
    assert(waited==A733_CLOCK_OK);
    /* Two threads: the peer checks its THS token and takes and releases SDC0 through 200 bring-up and retirement
     * cycles, and no call of either thread reports anything but its lease's state. */
    setup(&m,0x81000000,0x30003,4);
    peer.m=&m;atomic_store_explicit(&peer.stop,0,memory_order_release);atomic_store_explicit(&peer.ops,0,memory_order_release);
    pthread_t th;assert(pthread_create(&th,NULL,clock_peer,NULL)==0);
    /* The cycles overlap the peer only once it runs: on a loaded host the 200 cycles can end before it is scheduled. */
    while(!atomic_load_explicit(&peer.ops,memory_order_acquire))sched_yield();
    for(unsigned i=0;i<200;++i){
        struct a733_ce_config c={.owner=5,.profile=A733_CE_TRNG_ONLY,
            .fabric={0x03000001,0x83000000,0x84000000},.fabric_hz={300000000,600000000,400000000}};
        for(unsigned j=0;j<3;++j)*reg(&m,CCU+(unsigned[]){0x500,0x580,0x588}[j])=c.fabric[j];
        const struct a733_ce_clock_ops ops={authorize,now,enter,leave,retain,read_reg,write_reg};
        memset(&clock,0,sizeof(clock));
        assert(a733_ce_clock_provision(&clock,&c,&ops,&m,&m.registry,&m.token)==1);
        assert(clock.state==A733_CE_CLOCK_READY&&!m.held&&!m.retained);
        assert(a733_ce_clock_retire(&clock)==1&&clock.state==A733_CE_CLOCK_RETIRED&&!m.held&&!m.retained);
    }
    atomic_store_explicit(&peer.stop,1,memory_order_release);
    assert(pthread_join(th,NULL)==0);
    assert(atomic_load_explicit(&peer.ops,memory_order_relaxed)>0);
    puts("PASS CE clock bring-up and retirement: the board's enabled entry state is cycled in the vendor order, neighbors preserved, held-in-reset brought up, other states refused without a write; a ready CE retires by the reverse sequence, a moved state is refused without a write, a failed readback retains; each failing step has its own line and the CE words for the first failure record; a registry fault fails at its step; a registry call made while another thread is inside the registry waits and answers, alone and through 200 concurrent cycles");
    return 0;
}
