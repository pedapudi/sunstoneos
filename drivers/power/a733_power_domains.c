/* SPDX-License-Identifier: GPL-2.0-only
 * Power-domain owner and PMIC service task (docs/power-domains.md).
 * The PCK600 delay row, command and status sequence is adapted from Allwinner
 * pck600_domains.c, Linux revision 2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f.
 * Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved.
 * Copyright (c) 2021 ALLWINNER, Co. Ltd.
 * Source hashes: sources.lock.json; adaptation scope: drivers/g2d/sources.json.
 */
#include "a733_power_domains.h"
#include "sunstone_stack_callbacks.h"
#include "a733_range.h"
#include "a733_gpu_opp.h"
#include "sunstone_crumb.h"

#define BIT(n) (UINT32_C(1)<<(n))
#define CCU UINT32_C(0x02002000)
#define R_CCU UINT32_C(0x07010000)
#define GENERATION_MASK A733_POWER_ROW_GENERATION_MASK
/* Bounds for spins whose clock might stop: each is far above the reads that
 * the longest spin makes on the board. */
#define SPIN_READS (1u<<18)
#define PMIC_POLLS_PER_STEP 256u

/* Per domain: the master gates that the owner requires (CCU 0x5c0 and 0x5e0
 * masks), supply and fault bits (ccu-sun60iw2.c lines 587-601 and 653-677;
 * board device tree npu-supply line 2932 and gpu-supply line 3421).
 * gates_after_on: an ON from OFF reads the PPU clock alone and the gates are
 * required only while the domain is ON (domain 5, below). Domain 2's master
 * gates (0x5c0 bit 0, 0x5e0 bit 14) are CLK_IS_CRITICAL (ccu-sun60iw2.c lines
 * 622 and 663) and belong to the decoder, so its masks are empty; its supply,
 * VDD-VE, is DCDC2 (schematic v1.2, sheets 2 and 6). Slots keep their order:
 * domain 2 was added after them and domain 3 last. Domain 3, VE_ENC, is the video encoder's, with the
 * same supply (VDD-VE on DCDC2) and, like domain 2, critical master gates that its consumer opens.
 * Domains 0 (VI: CSI and ISP) and 10 (VO1: HDMI, eDP and the TCON TV top) came after them. Their master gates are
 * also CLK_IS_CRITICAL (ccu-sun60iw2.c lines 602-615 and 648: VI 0x5c0 bit 2 and 0x5e0 bit 24, VO1 0x5c0 bit 4,
 * with no VO1 MBUS gate), and their consumers handle them after ON, as the HDMI image opened the VO1 gate after the
 * domain's status read ON (hdmi_native.c at 6da3eb2aa, CCU_PREPARE after POWER_WAIT), so their masks are empty. Their
 * logic supply is VDD-SYS, which DCDC2 feeds (schematic v1.2 power tree, "VDD-SYS/.../VDD08-HDMI 0.8V DCDC2"); the
 * schematic names no other core supply for VI or VO1, so the switched islands are on it. The HDMI PHY's 1.8 V IO
 * supply, CLDO2 (VCC18-HDMI), is not switched by domain 10; its consumer checks it. */
struct profile { unsigned id; uint32_t ahb, mbus; enum a733_rail rail; unsigned verified, fault, gates_after_on; };
static const struct profile profiles[A733_POWER_DOMAINS]={
    {1,BIT(5),BIT(11),A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN1_FAULT,0},
    {4,BIT(6),BIT(18),A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN4_FAULT,0},
    {5,BIT(7),BIT(16),A733_RAIL_DCDC4,A733_POWER_DCDC4_VERIFIED,A733_POWER_DOMAIN5_FAULT,1},
    {2,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN2_FAULT,0},
    {3,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN3_FAULT,0},
    {0,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN0_FAULT,0},
    {10,0,0,A733_RAIL_DCDC2,A733_POWER_DCDC2_VERIFIED,A733_POWER_DOMAIN10_FAULT,0},
};
static int slot(unsigned id)
{return id==1 ? 0 : id==4 ? 1 : id==5 ? 2 : id==2 ? 3 : id==3 ? 4 : id==0 ? 5 : id==10 ? 6 : -1;}
static struct a733_power_authority *word(const struct a733_power_domains *d)
{return &d->pmic->rails->authority;}
static int clock(struct a733_power_domains *d,uint64_t *now)
{
    uint64_t t;
    if(a733_pmic_now(d->pmic,&t)!=1 || !a733_monotonic_advance(t,&d->last_now))return 0;
    *now=t;return 1;
}
static int rd(const struct a733_power_domains *d,uintptr_t a,uint32_t *v)
{return SS_STACK_CALL(a733_power_domain_ops.read, d->ops.read)(d->context,a,v)==1;}
static int wr(struct a733_power_domains *d,uintptr_t a,uint32_t v)
{return SS_STACK_CALL(a733_power_domain_ops.write, d->ops.write)(d->context,a,v)==1;}
static int bits(const struct a733_power_domains *d,uintptr_t a,uint32_t mask,uint32_t expected)
{uint32_t v;return rd(d,a,&v) && (v&mask)==expected;}
/* A row's wake, kept out of line: inlined into the service step's loops, the compiler duplicated the call and one
 * copy lost its slot record, which the stack analysis then could not resolve. One call site, one record. */
__attribute__((noinline)) static void wake_row(const struct a733_power_domain_row *r)
{if(r->wake)SS_STACK_CALL(a733_power_domain_row.wake, r->wake)(r->wake_context);}
static void publish(struct a733_power_domain_row *r,unsigned generation,enum a733_power_row_state s)
{
    const int k=slot(r->domain);
    if(k>=0)r->transition=r->domains->transition[k];
    atomic_store_explicit(&r->state,generation<<3|s,memory_order_release);
    wake_row(r);
}
/* After the authority word changes: every row's consumer may be waiting on it. */
static void wake_rows(const struct a733_power_domains *d)
{
    for(const struct a733_power_domain_row *r=d->rows;r;r=r->next)wake_row(r);
}
static unsigned answered(const struct a733_power_domain_row *r)
{return atomic_load_explicit(&r->state,memory_order_relaxed)>>3;}

/* Domain-level reads: both MBUS gates and the PPU bus clock (R_CCU 0x1ac
 * bit 0). Domain 5 changes with the GPU clocked and out of reset, as the
 * vendor's later power-ons and power-offs do (BXM rgx_sunxi
 * sunxiPrePowerState and sunxiPostPowerState); its GPU-local clock and reset
 * belong to the GPU controller (docs/designs/gpu-vendor-default.md). */
static int gates(const struct a733_power_domains *d,const struct profile *f)
{return (!f->ahb || bits(d,CCU+0x5c0,f->ahb,f->ahb)) && (!f->mbus || bits(d,CCU+0x5e0,f->mbus,f->mbus));}
static int level(const struct a733_power_domains *d,const struct profile *f)
{return gates(d,f) && bits(d,R_CCU+0x1ac,1,1);}
/* A TOP5 OFF closed the GPU AHB master gate, which took no write while
 * TOP5 was OFF (board-session-20261025-7, s11-gpo-run), and the vendor
 * never reads it or the MBUS gate. Domain 5 therefore requires them only while it is ON; an ON from
 * OFF reads the PPU clock alone, and the GPU controller requires the gates
 * after TOP5 ON. Domains 1 and 4 keep the full domain-level reads;
 * their physical OFF requests are unsupported. Domain 2 has no gate reads:
 * its master gates are critical clocks that the decoder opens. */
static int level_before(const struct a733_power_domains *d,const struct profile *f)
{return f->gates_after_on ? bits(d,R_CCU+0x1ac,1,1) : level(d,f);}
/* Policy (+0x0) and status (+0x8) bits 3:0 must agree at OFF (0) or ON (8).
 * Other bits, bit 8 among them, are recorded and never refused. */
static int coherent(const struct a733_power_domains *d,unsigned id,uint32_t *policy,struct a733_power_transition *t)
{
    uint32_t status;const uintptr_t base=A733_POWER_PCK_DOMAIN(id);
    if(!rd(d,base,policy) || !rd(d,base+8,&status))return -1;
    if(t){t->policy_before=*policy;t->status_before=status;}
    if((*policy&15)!=(status&15))return -1;
    return (status&15)==0 ? 0 : (status&15)==8 ? 8 : -1;
}
/* Class 3: the domain is uncertain. Its counted rows, their rail pins and
 * the domain stay retained; later requests are refused. */
static void fail_domain(struct a733_power_domains *d,struct a733_power_domain *m)
{
    const struct profile *f=&profiles[slot(m->id)];
    m->state=A733_POWER_DOMAIN_FAILED;a733_power_authority_set(word(d),f->fault);
    for(struct a733_power_domain_row *r=d->rows;r;r=r->next) {
        const unsigned g=(atomic_load_explicit(&r->request,memory_order_acquire)>>1)&GENERATION_MASK;
        if(r->domain==m->id && r->counted && answered(r)!=g)publish(r,g,A733_POWER_ROW_FAILED);
    }
}
static void fail_service(struct a733_power_domains *d)
{
    d->failed=1;
    for(unsigned i=0;i<A733_POWER_DOMAINS;++i)
        if(d->domain[i].state==A733_POWER_DOMAIN_ON_WAIT || d->domain[i].state==A733_POWER_DOMAIN_OFF_WAIT)
            fail_domain(d,&d->domain[i]);
}
/* A transition reached its target. ON answers every counted row waiting for
 * ON; OFF leaves the row to release its pin in the row pass. */
static void reached(struct a733_power_domains *d,struct a733_power_domain *m)
{
    const int on=m->state==A733_POWER_DOMAIN_ON_WAIT;
    m->state=on ? A733_POWER_DOMAIN_ON : A733_POWER_DOMAIN_OFF;
    if(!on)return;
    for(struct a733_power_domain_row *r=d->rows;r;r=r->next) {
        const unsigned q=atomic_load_explicit(&r->request,memory_order_acquire),g=(q>>1)&GENERATION_MASK;
        if(r->domain==m->id && r->counted && (q&1) && answered(r)!=g)publish(r,g,A733_POWER_ROW_ON);
    }
}
/* One status check of a transition: 1 reached, 0 still pending, -1 failed.
 * Status may read the starting value or the target, nothing else. Each read
 * goes into the transition record. */
static int status(struct a733_power_domains *d,struct a733_power_domain *m,uint64_t now,int spin)
{
    if(now>=m->deadline)return -1;
    uint32_t v;const unsigned target=m->state==A733_POWER_DOMAIN_ON_WAIT ? 8 : 0;
    if(m->id==4)sunstone_crumb(SUNSTONE_CRUMB_NPU_PPU_STATUS,target);
    if(!rd(d,A733_POWER_PCK_DOMAIN(m->id)+8,&v))return -1;
    struct a733_power_transition *t=&d->transition[slot(m->id)];
    if(!t->reads++){t->first_at=now;t->first_word=v;t->all_and=t->all_or=v;}
    t->spin_reads+=spin!=0;t->all_and&=v;t->all_or|=v;
    const int r=(v&15)==target ? 1 : (v&15)==(8-target) ? 0 : -1;
    /* A read that ends the transition, at the target or failed, is its last. */
    if(r){t->reached_at=now;t->reached_word=v;}
    else {t->pending_at=now;t->pending_word=v;}
    return r;
}
/* Spin on status for up to A733_POWER_PCK_SPIN_US after the command; the
 * spin bound is timed from the command, which the write accessor has
 * completed with DSB SY. Afterwards one check per step. With
 * measure_transitions the spin lasts until the target or the deadline. */
static void advance(struct a733_power_domains *d,struct a733_power_domain *m,int spin)
{
    for(unsigned n=0;;++n) {
        uint64_t now;
        if(!clock(d,&now)){fail_service(d);return;}
        int r=status(d,m,now,spin);
        if(r>0) {
            /* The status read can cross the bound. Never publish a late
             * acknowledgement or release the rail pin on a late OFF. */
            if(!clock(d,&now)){fail_service(d);return;}
            if(now>=m->deadline){fail_domain(d,m);return;}
            reached(d,m);return;
        }
        if(r<0){fail_domain(d,m);return;}
        if(!spin || n>=SPIN_READS || (!d->measure_transitions && now-m->command_at>=A733_POWER_PCK_SPIN_US))return;
    }
}
static void command(struct a733_power_domains *d,struct a733_power_domain *m,uint32_t policy,unsigned on)
{
    uint64_t now;
    if(!clock(d,&now)){fail_service(d);fail_domain(d,m);return;}
    /* The service deadline is also an admission bound. An expired session
     * cannot program delays or request another power transition. */
    if(now>=d->config.deadline){fail_domain(d,m);return;}
    const uintptr_t base=A733_POWER_PCK_DOMAIN(m->id);
    if(on || !m->delays_ready) {
        /* The pinned delay row, each word read back (pck600_domains.c lines
         * 126-142 and 547-569). The reference initializes it at registration
         * (line 269), even for an inherited ON domain, and never reads it
         * back. Initialize before its first OFF too, while keeping adoption
         * read-only and the existing per-ON writes. 0xc00-0xc10 are absent
         * from the PCK-600 TRM. After a domain OFF, 0xc10 reads bits 23:16
         * set, 0x00ff0008, in TOP5's and CORE6's rows alike, and a write
         * does not clear them (board-session-20261025-9, s12-gpo-run), so
         * its readback compares the low 16 bits that hold the delay. */
        static const unsigned offsets[]={0x170,0x174,0xc00,0xc04,0xc10};
        static const uint32_t values[]={0x1f1f1f,0x1f1f,0x08080808,0x0808,8};
        static const uint32_t masks[]={UINT32_MAX,UINT32_MAX,UINT32_MAX,UINT32_MAX,0xffff};
        for(unsigned i=0;i<5;++i) {
            uint32_t v;
            if(m->id==4)sunstone_crumb(SUNSTONE_CRUMB_NPU_PPU_DELAY_WRITE,i);
            if(!wr(d,base+offsets[i],values[i]) || !rd(d,base+offsets[i],&v) || (v&masks[i])!=values[i]){fail_domain(d,m);return;}
        }
        m->delays_ready=1;
        if(!clock(d,&now)){fail_service(d);fail_domain(d,m);return;}
        if(now>=d->config.deadline){fail_domain(d,m);return;}
    }
    if(m->id==4)sunstone_crumb(SUNSTONE_CRUMB_NPU_PPU_POLICY,on);
    if(!wr(d,base,(policy&~UINT32_C(15))|(on ? 8 : 0)) || !clock(d,&now) ||
       !a733_deadline_after(now,A733_POWER_PCK_BOUND_US,&m->deadline)){fail_domain(d,m);return;}
    if(m->deadline>d->config.deadline)m->deadline=d->config.deadline;
    m->command_at=now;m->state=on ? A733_POWER_DOMAIN_ON_WAIT : A733_POWER_DOMAIN_OFF_WAIT;
    struct a733_power_transition *t=&d->transition[slot(m->id)];
    *t=(struct a733_power_transition){.policy_before=t->policy_before,.status_before=t->status_before,
        .policy_written=(policy&~UINT32_C(15))|(on ? 8 : 0),.commands=t->commands+1,.command_at=now};
    advance(d,m,1);
}

/* Row admission, returning 1 when the service must run again within a tick. */
static int admit(struct a733_power_domains *d,struct a733_power_domain_row *r,unsigned g)
{
    struct a733_power_domain *m=&d->domain[slot(r->domain)];const struct profile *f=&profiles[slot(r->domain)];
    if(r->counted) {
        if(m->state==A733_POWER_DOMAIN_ON_WAIT || m->state==A733_POWER_DOMAIN_OFF_WAIT)return 1;
        /* FAILED, or OFF for a row whose pin a failed unpin left counted. */
        publish(r,g,m->state==A733_POWER_DOMAIN_ON ? A733_POWER_ROW_ON : A733_POWER_ROW_FAILED);
        return 0;
    }
    if(d->failed || m->state==A733_POWER_DOMAIN_FAILED){publish(r,g,A733_POWER_ROW_REFUSED);return 0;}
    if(m->state==A733_POWER_DOMAIN_OFF_WAIT)return 1;
    const unsigned w=a733_power_authority_load(word(d));
    /* The step waits for verification: the done bit, or for a settled supply
     * the domain's own verified bit, which is published as soon as its rail
     * is verified. */
    if(!(w&(A733_POWER_SUPPLY_DONE|f->verified)))return 0;
    const struct a733_rail_token *t=r->rail;
    if((w&(A733_POWER_PMIC_TRANSFER|f->fault)) || !(w&f->verified) || !t || t->owner!=r->owner ||
       !((t->shared|t->exclusive)&A733_RAIL_BIT(f->rail)) || !level_before(d,f)){publish(r,g,A733_POWER_ROW_REFUSED);return 0;}
    uint32_t policy=0;
    if(m->state!=A733_POWER_DOMAIN_ON_WAIT) {
        const int ppu=coherent(d,m->id,&policy,&d->transition[slot(m->id)]);
        if(m->state==A733_POWER_DOMAIN_UNKNOWN && ppu>=0)m->state=ppu ? A733_POWER_DOMAIN_ON : A733_POWER_DOMAIN_OFF;
        else if(ppu<0 || (ppu==8)!=(m->state==A733_POWER_DOMAIN_ON)) {
            /* Adoption of an incoherent domain writes nothing; a domain that
             * changed under its owner is uncertain. Either refuses later rows. */
            m->state=A733_POWER_DOMAIN_FAILED;a733_power_authority_set(word(d),f->fault);
            publish(r,g,A733_POWER_ROW_REFUSED);return 0;
        }
    }
    /* A domain whose gates follow it (5) found ON still needs them open. */
    if(f->gates_after_on && m->state==A733_POWER_DOMAIN_ON && !gates(d,f)){publish(r,g,A733_POWER_ROW_REFUSED);return 0;}
    enum a733_rail_result p=a733_rail_pin(d->pmic->rails,t,A733_RAIL_BIT(f->rail));
    if(p==A733_RAIL_BUSY)return 1;
    if(p!=A733_RAIL_READY){publish(r,g,A733_POWER_ROW_REFUSED);return 0;}
    r->counted=1;++m->count;
    if(m->state==A733_POWER_DOMAIN_ON)publish(r,g,A733_POWER_ROW_ON);
    else if(m->state==A733_POWER_DOMAIN_OFF)command(d,m,policy,1);
    return m->state==A733_POWER_DOMAIN_ON_WAIT;
}
/* Only domain 5 release: power-off at count zero, after the domain-level reads;
 * the pin is dropped once the domain is OFF. */
static int release(struct a733_power_domains *d,struct a733_power_domain_row *r,unsigned g)
{
    struct a733_power_domain *m=&d->domain[slot(r->domain)];const struct profile *f=&profiles[slot(r->domain)];
    if(r->domain!=5){publish(r,g,A733_POWER_ROW_REFUSED);return 0;}
    if(!r->counted){publish(r,g,A733_POWER_ROW_OFF);return 0;}
    if(m->state==A733_POWER_DOMAIN_FAILED){publish(r,g,A733_POWER_ROW_FAILED);return 0;}
    if(m->state==A733_POWER_DOMAIN_ON_WAIT || m->state==A733_POWER_DOMAIN_OFF_WAIT)return 1;
    if(m->state==A733_POWER_DOMAIN_ON && m->count==1) {
        uint32_t policy;
        if(!level(d,f) || coherent(d,m->id,&policy,&d->transition[slot(m->id)])!=8){fail_domain(d,m);return 0;}
        command(d,m,policy,0);
        if(m->state!=A733_POWER_DOMAIN_OFF)return m->state==A733_POWER_DOMAIN_OFF_WAIT;
    }
    enum a733_rail_result p=a733_rail_unpin(d->pmic->rails,r->rail);
    if(p==A733_RAIL_BUSY)return 1;
    /* An unpin that fails leaves the row counted and its pin uncertain. */
    if(p!=A733_RAIL_READY){publish(r,g,A733_POWER_ROW_FAILED);return 0;}
    r->counted=0;--m->count;publish(r,g,A733_POWER_ROW_OFF);return 0;
}

/* Supply verification once per boot: snapshots of DCDC2 and DCDC4. It may
 * start A733_POWER_SUPPLY_SETTLE_US after the service's first step, or at
 * that step for a settled supply, and its
 * A733_POWER_SUPPLY_BUDGET_US starts when it may start and the provider is
 * READY; before READY the provider's startup deadline bounds it. Any failure
 * sets the done bit at once, so waiting rows are refused within a bounded
 * time. Without a settled supply no verified bit is set then. With one, a
 * rail verified before the failure keeps its published bit, because its own
 * snapshot was correct, and rows on that rail stay admissible; a PMIC
 * transfer fault still refuses every row through its own bit. A request whose result is certain (complete
 * or expired) is then reaped; the token is released after success, or after
 * a failure that leaves no request outstanding. An uncertain request keeps
 * its request and the token, which it may still borrow. Returns 1 while it
 * needs the next tick. */
enum { V_TOKEN, V_SUBMIT2, V_RESULT2, V_SUBMIT4, V_RESULT4, V_RELEASE, V_DONE, V_REAP };
static void verified(struct a733_power_domains *d,unsigned ok)
{
    a733_power_authority_set(word(d),A733_POWER_SUPPLY_DONE|(ok ? d->supply_verified : 0));
    wake_rows(d);
    d->supply_stage=ok ? V_RELEASE : d->supply_request.id ? V_REAP : d->supply_stage>V_TOKEN ? V_RELEASE : V_DONE;
}
/* DCDC2 at its power-on 800 mV. DCDC4 at its power-on 800 mV or at the GPU
 * operating point's 960 mV, which the GPU platform sets before the GPU's
 * first ON and an earlier image of the same power lifetime may have left. */
static int correct(const struct a733_pmic_snapshot *s,enum a733_rail rail)
{
    const unsigned code=s->selector&127;
    return s->rail==rail && !s->page_before && s->chip==3 && !s->revision && !s->page_after &&
        s->enabled==1 && s->decoded==1 && ((s->programmed_uv==800000 && code==30) ||
        (rail==A733_RAIL_DCDC4 && s->programmed_uv==A733_GPU_SUPPLY_UV && code==A733_GPU_DCDC4_SELECTOR));
}
static int verify(struct a733_power_domains *d,uint64_t now)
{
    if(d->supply_stage==V_DONE)return 0;
    struct a733_pmic *p=d->pmic;
    if(d->supply_stage==V_REAP) {
        /* After a failure: a complete or expired request ends its borrow. */
        enum a733_pmic_status r=a733_pmic_reap(p,&d->supply_request);
        if(r==A733_PMIC_BUSY)return 1;
        /* A queued or active request ends at its deadline while the provider
         * runs; after a provider fault it stays uncertain. */
        if(r==A733_PMIC_PENDING && !(a733_power_authority_load(word(d))&A733_POWER_PMIC_TRANSFER))return 1;
        if(r!=A733_PMIC_COMPLETE){d->supply_stage=V_DONE;return 0;}
        d->supply_request=(struct a733_pmic_request){0};d->supply_stage=V_RELEASE;return 1;
    }
    if(d->supply_stage==V_RELEASE) {
        enum a733_rail_result r=a733_rail_release(p->rails,&d->supply_token,d->config.deadline);
        if(r==A733_RAIL_BUSY)return 1;
        d->supply_stage=V_DONE;return 0;
    }
    const unsigned w=a733_power_authority_load(word(d));
    if(w&A733_POWER_PMIC_TRANSFER){verified(d,0);return 0;}
    if(!(w&A733_POWER_PROVIDER_READY) || now<d->verify_at)return 0;
    if(!d->verify_deadline && !a733_deadline_after(now,A733_POWER_SUPPLY_BUDGET_US,&d->verify_deadline)){verified(d,0);return 0;}
    if(now>=d->verify_deadline){verified(d,0);return 0;}
    const unsigned rail4=d->supply_stage>=V_SUBMIT4;const enum a733_rail rail=rail4 ? A733_RAIL_DCDC4 : A733_RAIL_DCDC2;
    switch(d->supply_stage) {
    case V_TOKEN: {
        enum a733_rail_result r=a733_rail_acquire(p->rails,d->config.owner,
            A733_RAIL_BIT(A733_RAIL_DCDC2)|A733_RAIL_BIT(A733_RAIL_DCDC4),0,d->verify_deadline,&d->supply_token);
        if(r==A733_RAIL_BUSY)return 1;
        if(r!=A733_RAIL_PENDING){verified(d,0);return 0;}
        ++d->supply_stage;return 1;
    }
    case V_SUBMIT2:case V_SUBMIT4: {
        enum a733_pmic_status r=a733_pmic_submit(p,d->config.owner,&d->supply_token,rail,d->verify_deadline,&d->supply_request);
        if(r==A733_PMIC_BUSY)return 1;
        if(r!=A733_PMIC_PENDING || !d->supply_request.id){d->supply_request=(struct a733_pmic_request){0};verified(d,0);return 0;}
        ++d->supply_stage;return 1;
    }
    case V_RESULT2:case V_RESULT4: {
        struct a733_pmic_snapshot s;
        enum a733_pmic_status r=a733_pmic_result(p,&d->supply_request,&s);
        if(r==A733_PMIC_BUSY || r==A733_PMIC_PENDING)return 1;
        if(r!=A733_PMIC_COMPLETE){verified(d,0);return 1;}
        if(correct(&s,rail)) {
            if(rail4)d->dcdc4=s;
            d->supply_verified|=rail4 ? A733_POWER_DCDC4_VERIFIED : A733_POWER_DCDC2_VERIFIED;
            /* A settled supply publishes each verified rail at once, so its
             * consumers need not wait for the other rail's snapshot. */
            if(d->settled_supply) {
                if(!rail4)d->verified_at=now; /* before the release store that publishes DCDC2 */
                a733_power_authority_set(word(d),rail4 ? A733_POWER_DCDC4_VERIFIED : A733_POWER_DCDC2_VERIFIED);
                wake_rows(d);
            }
        }
        r=a733_pmic_reap(p,&d->supply_request);
        if(r==A733_PMIC_BUSY)return 1;
        if(r!=A733_PMIC_COMPLETE){verified(d,0);d->supply_stage=V_DONE;return 0;}
        d->supply_request=(struct a733_pmic_request){0};
        if(++d->supply_stage==V_RELEASE) {
            /* Without a settled supply, verified(d,1) first publishes DCDC2. */
            if(!d->settled_supply && (d->supply_verified&A733_POWER_DCDC2_VERIFIED))d->verified_at=now;
            verified(d,1);
        }
        return 1;
    }
    default:verified(d,0);return 0;
    }
}

/* Every queued PMIC request and provider startup. A bus phase is waited for
 * by spinning on the raw counter without the provider object until the time
 * a733_pmic_work() gives, then polling once, for at most
 * A733_POWER_PMIC_SPIN_US in one step. A selector write with a slow bus
 * needs about 56 polls plus re-spins, within PMIC_POLLS_PER_STEP. After a
 * fault latched while this task holds the I2C mutex, one poll marks the
 * mutex retained. Returns 1 while the service must run again within a
 * tick. */
static int pmic(struct a733_power_domains *d,uint64_t start)
{
    struct a733_pmic *p=d->pmic;
    for(unsigned n=0;n<PMIC_POLLS_PER_STEP;++n) {
        unsigned work=a733_pmic_work(p,0,NULL);
        if(work&A733_PMIC_WORK_FAILED)return (work&A733_PMIC_WORK_RETAIN) && a733_pmic_poll(p)==A733_PMIC_BUSY;
        if(!(work&(A733_PMIC_WORK_STARTUP|A733_PMIC_WORK_QUEUED|A733_PMIC_WORK_ACTIVE)))return 0;
        enum a733_pmic_status r=a733_pmic_poll(p);
        if(r==A733_PMIC_BUSY)return 1;
        if(r==A733_PMIC_RETAINED || r==A733_PMIC_INVALID)return 0;
        uint64_t now,until;if(!clock(d,&now))return 1;
        work=a733_pmic_work(p,now,&until);
        if(!(work&A733_PMIC_WORK_WAITING))continue;
        for(unsigned i=0;now<until;++i) {
            if(now-start>=A733_POWER_PMIC_SPIN_US || i>=SPIN_READS || !clock(d,&now))return 1;
        }
        if(now-start>=A733_POWER_PMIC_SPIN_US)return 1;
    }
    return 1;
}

uint32_t a733_power_service_step(struct a733_power_domains *d)
{
    if(!d || d->self!=d)return UINT32_MAX;
    uint64_t now;
    if(!clock(d,&now)){fail_service(d);return UINT32_MAX;}
    if(!d->running) {
        /* An image with no row needs no supply record and makes no bus read. */
        d->running=1;d->started_at=now;
        if(!d->rows || !a733_deadline_after(now,d->settled_supply ? 0 : A733_POWER_SUPPLY_SETTLE_US,
           &d->verify_at))verified(d,0);
    }
    const uint64_t start=now;
    int tick=0;
    /* Verification submits, the PMIC pass runs the transfer, and the next
     * verification call collects it, within one step when the bus allows. */
    for(unsigned round=0;round<3;++round) {
        const int v=verify(d,now),busy=pmic(d,start);
        tick|=busy;
        if(!clock(d,&now)){fail_service(d);return UINT32_MAX;}
        if(!v || busy)break;
    }
    tick|=verify(d,now);
    for(unsigned i=0;i<A733_POWER_DOMAINS;++i) {
        struct a733_power_domain *m=&d->domain[i];
        if(m->state==A733_POWER_DOMAIN_ON_WAIT || m->state==A733_POWER_DOMAIN_OFF_WAIT)advance(d,m,0);
    }
    for(struct a733_power_domain_row *r=d->rows;r;r=r->next) {
        const unsigned q=atomic_load_explicit(&r->request,memory_order_acquire),g=(q>>1)&GENERATION_MASK;
        if(answered(r)==g)continue;
        if(d->failed && !r->counted){publish(r,g,A733_POWER_ROW_REFUSED);continue;}
        tick|=q&1 ? admit(d,r,g) : release(d,r,g);
    }
    for(unsigned i=0;i<A733_POWER_DOMAINS;++i)
        tick|=d->domain[i].state==A733_POWER_DOMAIN_ON_WAIT || d->domain[i].state==A733_POWER_DOMAIN_OFF_WAIT;
    const unsigned work=a733_pmic_work(d->pmic,0,NULL);
    if(work&A733_PMIC_WORK_FAILED ? work&A733_PMIC_WORK_RETAIN :
       d->pmic->held || (work&(A733_PMIC_WORK_STARTUP|A733_PMIC_WORK_QUEUED|A733_PMIC_WORK_ACTIVE)))tick=1;
    if(!clock(d,&now)){fail_service(d);return UINT32_MAX;}
    if(tick)return 1;
    uint64_t until=UINT64_MAX;
    if(d->supply_stage!=V_DONE)until=d->verify_at>now ? d->verify_at : now+d->config.tick_us;
    if(d->config.deadline>now && d->config.deadline<until)until=d->config.deadline;
    if(d->config.idle_us && now+d->config.idle_us<until)until=now+d->config.idle_us;
    if(until==UINT64_MAX)return UINT32_MAX;
    const uint64_t ticks=(until-now+d->config.tick_us-1)/d->config.tick_us;
    return ticks<1 ? 1 : ticks>=UINT32_MAX ? UINT32_MAX-1 : (uint32_t)ticks;
}

int a733_power_domains_init(struct a733_power_domains *d,struct a733_pmic *p,
    const struct a733_power_domain_ops *o,void *context,const struct a733_power_service_config *c)
{
    if(!d || d->self || !p || p->self!=p || !o || !o->read || !o->write || !o->notify || !c ||
       !c->owner || !c->deadline || !c->tick_us || !a733_ranges_disjoint(d,sizeof(*d),p,sizeof(*p)) ||
       !a733_ranges_disjoint(d,sizeof(*d),o,sizeof(*o)) || !a733_ranges_disjoint(d,sizeof(*d),c,sizeof(*c)))return 0;
    const struct a733_power_domain_ops ops=*o;const struct a733_power_service_config config=*c;
    *d=(struct a733_power_domains){.pmic=p,.ops=ops,.context=context,.config=config};
    for(unsigned i=0;i<A733_POWER_DOMAINS;++i)d->domain[i].id=profiles[i].id;
    if(!a733_pmic_bind_service(p,ops.notify,context,d))return 0;
    d->self=d;return 1;
}
int a733_power_domains_settled_supply(struct a733_power_domains *d)
{
    if(!d || d->self!=d || d->running)return 0;
    d->settled_supply=1;return 1;
}
int a733_power_domains_measure_transitions(struct a733_power_domains *d)
{
    if(!d || d->self!=d || d->running)return 0;
    d->measure_transitions=1;return 1;
}
int a733_power_service_idle(const struct a733_power_domains *d)
{
    if(!d || d->self!=d)return 0;
    const unsigned work=a733_pmic_work(d->pmic,0,NULL);
    if(d->pmic->held || (work&(A733_PMIC_WORK_QUEUED|A733_PMIC_WORK_ACTIVE)) ||
       (d->supply_stage!=V_DONE && d->supply_request.id))return 0;
    for(unsigned i=0;i<A733_POWER_DOMAINS;++i)
        if(d->domain[i].state==A733_POWER_DOMAIN_ON_WAIT || d->domain[i].state==A733_POWER_DOMAIN_OFF_WAIT)return 0;
    for(const struct a733_power_domain_row *r=d->rows;r;r=r->next)
        if(answered(r)!=((atomic_load_explicit(&r->request,memory_order_acquire)>>1)&GENERATION_MASK))return 0;
    return 1;
}
int a733_power_service_ready(const struct a733_power_domains *d)
{
    if(!d || d->self!=d)return -1;
    const unsigned w=a733_power_authority_load(word(d));
    return w&A733_POWER_PMIC_TRANSFER ? -1 : w&A733_POWER_PROVIDER_READY ? 1 : 0;
}
int a733_power_domain_check(struct a733_power_domains *d,unsigned domain,unsigned *state)
{
    uint32_t policy;
    if(!d || d->self!=d || slot(domain)<0)return 0;
    const struct profile *f=&profiles[slot(domain)];
    if(!gates(d,f) || !bits(d,R_CCU+0x1ac,1,1))return 0;
    /* Any task may call the check, so it leaves the service's record alone. */
    const int status=coherent(d,domain,&policy,NULL);
    if(status<0)return 0;
    if(state)*state=(unsigned)status;
    return 1;
}
