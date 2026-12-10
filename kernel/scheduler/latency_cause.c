/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "latency_cause.h"
#include "sunstone_percpu.h"
#ifdef SUNSTONE_LATENCY_CAUSE
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
extern void *memset(void *,int,size_t);
extern void *memcpy(void *,const void *,size_t);

#define READ(reg) ({ uint64_t v; __asm__ volatile("mrs %0, " #reg : "=r"(v) :: "memory"); v; })
#define WRITE(reg,v) __asm__ volatile("msr " #reg ", %0" :: "r"((uint64_t)(v)) : "memory")
#define ISB() __asm__ volatile("isb" ::: "memory")
#define CC_ENABLE (UINT64_C(1) << 31)
#define DEPTHS (configUNIQUE_INTERRUPT_PRIORITIES + 1u)
#define EVENTS SS_LATENCY_CAUSE_EVENTS
#define EVENT_ENABLE ((UINT64_C(1) << EVENTS) - 1)
#ifndef portSGI1R_VALUE
#ifdef SUNSTONE_LATENCY_MODEL
/* The QEMU port addresses Aff0 through the target list. A733 requires its
 * platform macro because its CPU index occupies Aff1. */
#define portSGI1R_VALUE(interrupt, core) \
    ((uint64_t)(((1UL << (core)) & 0xFFFFu) | (((uint64_t)(interrupt) & 0xFu) << 24u)))
#else
#error "Latency cause capture requires the native platform SGI encoding"
#endif
#endif
_Static_assert(configNUMBER_OF_CORES == SS_LATENCY_CAUSE_CORES, "cause topology");
_Static_assert(portTASK_REGISTER_EL1_BIT == 56, "cause task tag");
struct sgi_scope {
    uint64_t begin, irq, sends;
    unsigned nesting, target;
};
struct cause_state {
    _Atomic unsigned ready, frozen;
    unsigned depth, tick_depth, release_depth, release_target, phase;
    unsigned state_depth, state_target, mask_depth;
    struct ss_latency_cause_tick tick;
    uint64_t ev_tick_begin[EVENTS], ev_begin[EVENTS], ev_tick[EVENTS];
    uint64_t ev_release[SS_LATENCY_CAUSE_CORES][EVENTS], ev_scan[SS_LATENCY_CAUSE_CORES][EVENTS];
    struct sgi_scope sgi[DEPTHS];
};
SS_CPU_DEFINE(static, struct cause_state, ssCauseState, SS_LATENCY_CAUSE_CORES, 2);
#define cause_state(core) SS_CPU_AT(ssCauseState, core)
static struct ss_latency_cause_report report;
#ifdef SS_PERCPU_SHIFT
SS_CPU_DEFINE(static, struct ss_latency_cause_core, ssCauseCore, SS_LATENCY_CAUSE_CORES, 2);
#define CAUSE_CORE(core) SS_CPU_AT(ssCauseCore, core)
#else
#define CAUSE_CORE(core) (report.core[core])
#endif
struct ss_latency_cause_dsu ss_latency_cause_dsu_boot[SS_LATENCY_CAUSE_CORES];
static _Atomic unsigned armed, initialized, bench_requested, bench_completed;
static _Alignas(64) uint64_t bench_store;
static uint64_t bench_irq_before;
static uint64_t observer_sample[SS_LATENCY_CAUSE_SAMPLES];
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
/* CR and ER: the woken task reads the cycle and event counters at EL0 (latency_cause.h, wake segments). */
#define USERENR UINT64_C(12)
#else
#define USERENR UINT64_C(4)
#endif
/* The CPUs CPU0's tick releases (apps/latency/workload.c). */
#ifndef SUNSTONE_LATENCY_RELEASE_MASK
#define SUNSTONE_LATENCY_RELEASE_MASK 0xffu
#endif

static unsigned own(void)
{ return (unsigned)((READ(tpidrro_el0) >> 48) & 255); }
static bool own_el1(unsigned core)
{
    uint64_t tag=READ(tpidrro_el0);
    return core<SS_LATENCY_CAUSE_CORES && ((tag>>56)&1) &&
        ((tag>>48)&255)==core && (READ(tpidr_el1)&255)==core;
}
static bool active(unsigned core)
{
    return core<SS_LATENCY_CAUSE_CORES && atomic_load_explicit(&armed,memory_order_acquire) &&
        atomic_load_explicit(&cause_state(core).ready,memory_order_acquire) &&
        !atomic_load_explicit(&cause_state(core).frozen,memory_order_acquire);
}
static uint64_t cycles(void)
{ ISB(); return READ(pmccntr_el0); }
static const uint64_t event_types[EVENTS] = {SS_LATENCY_CAUSE_EVENT_TYPES};
static void events_now(uint64_t e[EVENTS])
{
    e[0]=READ(pmevcntr0_el0);e[1]=READ(pmevcntr1_el0);e[2]=READ(pmevcntr2_el0);
    e[3]=READ(pmevcntr3_el0);e[4]=READ(pmevcntr4_el0);
}
/* Event counters are 32 bits wide; differences are modular. */
static void events_since(uint64_t out[EVENTS], const uint64_t begin[EVENTS])
{
    uint64_t now[EVENTS];events_now(now);
    for (unsigned i=0;i<EVENTS;++i) out[i]=(now[i]-begin[i])&UINT32_MAX;
}
static void add(uint64_t *p,uint64_t v)
{ __atomic_fetch_add(p,v,__ATOMIC_RELAXED); }
static void maximum(uint64_t *p,uint64_t v)
{ __asm__ volatile("ldumax %x0, xzr, [%1]" :: "r"(v),"r"(p) : "memory"); }

#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
unsigned ss_band_switch_shift(void);
#endif
/* The chain in progress on each core and the last completed one, written only by that core. */
struct chain_state {
    unsigned stage, nested, part_open;
    uint64_t entry_tick, switch_tick;
    struct ss_wake_seg_values point[SS_WAKE_POINTS], part[SS_WAKE_PARTS], part_begin;
};
/* generation counts the chains started on the core (point 0). The woken task reads the chains at EL0 with interrupts
 * open, so an interrupt on its core can restart cur, and move a completed chain to held, while the task copies one; the
 * task copies again when generation moved during its copy. */
struct wake_chain { struct chain_state cur, held; struct ss_wake_seg_values running; bool marked; unsigned generation; };
struct ss_wake_chain_state { _Alignas(64) struct wake_chain c; };
#ifdef SS_PERCPU_SHIFT
SS_CPU_DEFINE(static, struct ss_wake_chain_state, ssWakeChain, SS_LATENCY_CAUSE_CORES, 2);
#define WAKE_CHAIN(core) SS_CPU_AT(ssWakeChain, core).c
#else
static struct ss_wake_chain_state chain[SS_LATENCY_CAUSE_CORES];
#define WAKE_CHAIN(core) chain[core].c
#endif
static struct ss_wake_seg_report wake_report;
static uint64_t busy_complete_ticks;
static void values_now(struct ss_wake_seg_values *v)
{ v->cycles=cycles();events_now(v->events); }
static void values_diff(struct ss_wake_seg_values *out,const struct ss_wake_seg_values *a,const struct ss_wake_seg_values *b)
{
    out->cycles=b->cycles-a->cycles;
    for (unsigned i=0;i<EVENTS;++i) out->events[i]=(b->events[i]-a->events[i])&UINT32_MAX;
}
static void values_add(struct ss_wake_seg_values *sum,const struct ss_wake_seg_values *v)
{
    sum->cycles+=v->cycles;
    for (unsigned i=0;i<EVENTS;++i) sum->events[i]+=v->events[i];
}
/* Point 0 starts a chain at each outermost interrupt, keeping a completed
 * chain whose task has not yet run; every later point advances the chain only
 * from the point before. Points 2-5 out of order break the chain; selections
 * outside a chain (voluntary switches) leave it alone. */
void ss_wake_seg_point(unsigned core,unsigned point)
{
    if (!active(core) || !own_el1(core) || point>=SS_WAKE_POINTS-1) return;
    struct wake_chain *w=&WAKE_CHAIN(core);
    struct chain_state *c=&w->cur;
    if (!point) {
        __atomic_store_n(&w->generation,w->generation+1u,__ATOMIC_RELAXED);
        if (c->stage==SS_WAKE_POINTS-1) w->held=*c;
        c->stage=1;c->nested=0;c->part_open=0;c->entry_tick=READ(cntvct_el0);c->switch_tick=0;
        memset(c->part,0,sizeof(c->part));
        values_now(&c->point[0]);
        return;
    }
    if (c->stage==point) {
        values_now(&c->point[point]);c->stage=point+1;
        if (point==SS_WAKE_POINTS-2) c->switch_tick=READ(cntvct_el0);
    }
    else if (point<6) c->stage=0;
}
/* An owner exit with no work: its work and restore segments are empty. */
void ss_wake_seg_fast(unsigned core)
{
    if (!active(core) || !own_el1(core)) return;
    struct chain_state *c=&WAKE_CHAIN(core).cur;
    if (c->stage!=3) { c->stage=0;return; }
    values_now(&c->point[3]);c->point[4]=c->point[3];c->point[5]=c->point[3];c->stage=6;
}
void ss_wake_seg_part_begin(unsigned core)
{
    if (!active(core) || !own_el1(core)) return;
    struct chain_state *c=&WAKE_CHAIN(core).cur;
    if (c->stage!=4) return;
    values_now(&c->part_begin);c->part_open=1;
}
void ss_wake_seg_part_end(unsigned core,unsigned part)
{
    if (!active(core) || !own_el1(core) || part>=SS_WAKE_PARTS) return;
    struct chain_state *c=&WAKE_CHAIN(core).cur;
    if (c->stage!=4 || !c->part_open) return;
    struct ss_wake_seg_values now,d;values_now(&now);values_diff(&d,&c->part_begin,&now);
    values_add(&c->part[part],&d);c->part_open=0;
}
/* Whether a completed chain carried the wake due at deadline and released at release. */
static bool chain_links(unsigned core,const struct chain_state *c,uint64_t deadline,uint64_t release,uint64_t running)
{
    return c->stage==SS_WAKE_POINTS-1 && deadline<=release && deadline<=c->entry_tick &&
        c->entry_tick<=running && release<=c->switch_tick &&
        (core ? release<=c->entry_tick : c->entry_tick<=release);
}
/* The woken task, right after its running stamp: the end of the last segment. */
void ss_wake_seg_mark(unsigned core)
{
    if (core>=SS_LATENCY_CAUSE_CORES || !active(core) || own()!=core) return;
    struct wake_chain *w=&WAKE_CHAIN(core);
    values_now(&w->running);w->marked=true;
}
/* One span's cycles into a cell's three largest, largest first, and its smallest. */
static void span_rank(uint64_t top[SS_WAKE_WORST],uint64_t *least,uint64_t count,uint64_t v)
{
    if (count==1 || v<*least) *least=v;
    for (unsigned i=0;i<SS_WAKE_WORST;++i)
        if (v>top[i]) { for (unsigned j=SS_WAKE_WORST-1;j>i;--j) top[j]=top[j-1];top[i]=v;return; }
}
static uint64_t wake_ticks(const struct ss_wake_seg_sample *x)
{ return x->running-x->deadline; }
void ss_wake_seg_running(unsigned core,uint64_t deadline,uint64_t release,uint64_t running,uint64_t index,unsigned setting)
{
    if (core>=SS_LATENCY_CAUSE_CORES || !active(core) || own()!=core) return;
    struct wake_chain *w=&WAKE_CHAIN(core);
    if (!w->marked) { w->cur.stage=0;w->held.stage=0;++wake_report.core[core].unlinked;return; }
    const struct ss_wake_seg_values now=w->running;w->marked=false;
    struct ss_wake_seg_core *r=&wake_report.core[core];
    /* Take the linked chain whole: copy it again when an interrupt started a chain during the copy, and file nothing
     * from a wake whose every copy was torn (SS_WAKE_SEG_COPIES, latency_cause.h). */
    struct chain_state linked;const struct chain_state *c=NULL;bool interrupted=false,torn=true;unsigned stage=0;
    for (unsigned copy=0;copy<SS_WAKE_SEG_COPIES && torn;++copy) {
        const unsigned generation=__atomic_load_n(&w->generation,__ATOMIC_RELAXED);
        __asm__ volatile("" ::: "memory");
        c=NULL;interrupted=false;stage=w->cur.stage;
        if (chain_links(core,&w->cur,deadline,release,running)) { linked=w->cur;c=&linked; }
        else if (chain_links(core,&w->held,deadline,release,running)) { linked=w->held;c=&linked;interrupted=true; }
        __asm__ volatile("" ::: "memory");
        torn=__atomic_load_n(&w->generation,__ATOMIC_RELAXED)!=generation;
    }
    if (!index)
        r->first_state=(r->first_state&~UINT64_C(0xffffffff))|UINT64_C(1)<<16|(uint64_t)torn<<10|
            (uint64_t)(c!=NULL)<<8|(uint64_t)interrupted<<9|stage;
    if (torn) { w->cur.stage=0;w->held.stage=0;r->first_state+=UINT64_C(1)<<32;return; }
    if (!c) { w->cur.stage=0;w->held.stage=0;++r->unlinked;return; }
    ++r->linked;
    if (c->nested) ++r->nested;
    if (interrupted) ++r->interrupted;
    struct ss_wake_seg_sample x={.deadline=deadline,.release=release,.entry_tick=c->entry_tick,.running=running,
        .index=(index&UINT32_MAX)|(uint64_t)interrupted<<32|(uint64_t)(c->nested!=0)<<33};
    for (unsigned k=0;k<SS_WAKE_SEGMENTS-1;++k) values_diff(&x.segment[k],&c->point[k],&c->point[k+1]);
    values_diff(&x.segment[SS_WAKE_SEGMENTS-1],&c->point[SS_WAKE_SEGMENTS-1],&now);
    memcpy(x.part,c->part,sizeof(x.part));
    w->cur.stage=0;w->held.stage=0;
    if (!index) { r->first=x;return; }
    struct ss_wake_seg_cell *cell=&r->cell[setting&1u];
    ++cell->count;cell->pre_ticks+=x.entry_tick-deadline;
    cell->whole_ticks+=running-deadline;cell->release_ticks+=running-release;
    for (unsigned k=0;k<SS_WAKE_SEGMENTS;++k) {
        values_add(&cell->segment[k],&x.segment[k]);
        span_rank(cell->top[k],&cell->least[k],cell->count,x.segment[k].cycles);
    }
    for (unsigned k=0;k<SS_WAKE_PARTS;++k) {
        values_add(&cell->part[k],&x.part[k]);
        span_rank(cell->top[SS_WAKE_SEGMENTS+k],&cell->least[SS_WAKE_SEGMENTS+k],cell->count,x.part[k].cycles);
    }
    struct ss_wake_seg_sample *m=r->worst[setting&1u];
    for (unsigned i=0;i<SS_WAKE_WORST;++i)
        if (!m[i].running || wake_ticks(&x)>wake_ticks(&m[i])) {
            for (unsigned j=SS_WAKE_WORST-1;j>i;--j) m[j]=m[j-1];
            m[i]=x;return;
        }
}
bool ss_wake_seg_snapshot(struct ss_wake_seg_report *out)
{
    for (unsigned c=0;c<SS_LATENCY_CAUSE_CORES;++c)
        if (!atomic_load_explicit(&cause_state(c).frozen,memory_order_acquire)) return false;
    wake_report.magic=SS_WAKE_SEG_MAGIC;wake_report.version=SS_WAKE_SEG_VERSION;
    wake_report.bytes=sizeof(wake_report);wake_report.cores=SS_LATENCY_CAUSE_CORES;
    wake_report.points=SS_WAKE_POINTS;wake_report.parts=SS_WAKE_PARTS;
    wake_report.release_mask=SUNSTONE_LATENCY_RELEASE_MASK;wake_report.scan_mask=ss_kernel_tick_scan_mask();
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
    wake_report.switch_shift=ss_band_switch_shift();
#endif
    wake_report.complete=1;
    memcpy(out,&wake_report,sizeof(wake_report));
    return true;
}
void ss_wake_seg_arm_begin(unsigned core,uint64_t stamp[2])
{
    if (!active(core) || !own_el1(core)) { stamp[0]=stamp[1]=0;return; }
    stamp[0]=cycles();stamp[1]=cycles();
}
void ss_wake_seg_arm_end(unsigned core,const uint64_t stamp[2])
{
    if (!stamp[1] || !active(core) || !own_el1(core)) return;
    const uint64_t end=cycles(),empty=stamp[1]-stamp[0],span=end-stamp[1];
    const uint64_t net=span>empty ? span-empty : 0;
    struct ss_wake_seg_core *r=&wake_report.core[core];
    ++r->arms;r->arm_cycles+=net;if (net>r->arm_max) r->arm_max=net;
}
static void wake_tick_add(struct ss_wake_seg_tick *t,const struct cause_state *s,uint64_t end,
                          uint64_t outside,const uint64_t outside_ev[EVENTS])
{
    ++t->count;t->cycles+=end-s->tick.begin_cycles;t->outside_cycles+=outside;
    for (unsigned i=0;i<EVENTS;++i) { t->events[i]+=s->ev_tick[i];t->outside_events[i]+=outside_ev[i]; }
    for (unsigned x=0;x<SS_LATENCY_CAUSE_CORES;++x) {
        t->release_cycles[x]+=s->tick.target[x].release_end-s->tick.target[x].release_begin;
        for (unsigned i=0;i<EVENTS;++i) t->release_events[x][i]+=s->ev_release[x][i];
    }
}
/* A busy complete tick, filed by the band setting at its start. */
static void wake_tick(const struct cause_state *s,uint64_t end,uint64_t outside,const uint64_t outside_ev[EVENTS])
{
    unsigned setting=1;bool crossed=false;
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
    const unsigned shift=ss_band_switch_shift();
    setting=(unsigned)(s->tick.begin_tick>>shift)&1u;
    crossed=((s->tick.end_tick>>shift)&1u)!=setting;
#endif
    wake_tick_add(&wake_report.tick[setting],s,end,outside,outside_ev);
    if (crossed) ++wake_report.tick[setting].crossed;
    ++busy_complete_ticks;
    if (busy_complete_ticks==1) wake_tick_add(&wake_report.first,s,end,outside,outside_ev);
    else if (busy_complete_ticks==2) wake_tick_add(&wake_report.second,s,end,outside,outside_ev);
}
#endif

void ss_latency_cause_arm(void)
{
    unsigned expected=0;
    if (!atomic_compare_exchange_strong_explicit(&initialized,&expected,1,memory_order_acq_rel,memory_order_acquire)) return;
    report=(struct ss_latency_cause_report){.magic=SS_LATENCY_CAUSE_MAGIC,
        .version=SS_LATENCY_CAUSE_VERSION,.bytes=sizeof(report),.cores=SS_LATENCY_CAUSE_CORES,
        .phases=SS_LATENCY_CAUSE_PHASES,.cases=SS_CAUSE_CASES,.samples=SS_LATENCY_CAUSE_SAMPLES,
        .flags=SS_CAUSE_RAW|SS_CAUSE_COMPONENT_OBSERVER_INCLUDED|SS_CAUSE_BENCH_IRQ_MASKED};
    for (unsigned c=0;c<SS_LATENCY_CAUSE_CORES;++c)
        CAUSE_CORE(c)=(struct ss_latency_cause_core){.status=SS_CAUSE_UNARMED};
    for (unsigned i=0;i<EVENTS;++i) report.events.types[i]=event_types[i];
    atomic_store_explicit(&armed,1,memory_order_release);
}
bool ss_latency_cause_core_ready(unsigned core)
{
    return core<SS_LATENCY_CAUSE_CORES && atomic_load_explicit(&cause_state(core).ready,memory_order_acquire) &&
        !atomic_load_explicit(&cause_state(core).frozen,memory_order_acquire);
}
uint64_t ss_latency_cause_irq_count(unsigned core)
{ return core<SS_LATENCY_CAUSE_CORES?__atomic_load_n(&CAUSE_CORE(core).irq_count,__ATOMIC_RELAXED):0; }
void ss_latency_cause_bench_request(void)
{ atomic_store_explicit(&bench_requested,1,memory_order_release); }
bool ss_latency_cause_bench_done(void)
{ return atomic_load_explicit(&bench_completed,memory_order_acquire)!=0; }
void ss_latency_cause_freeze(unsigned core)
{
    if (core>=SS_LATENCY_CAUSE_CORES || own()!=core) return;
    CAUSE_CORE(core).frozen=1;
    atomic_store_explicit(&cause_state(core).frozen,1,memory_order_release);
}
bool ss_latency_cause_snapshot(void *out,size_t bytes)
{
    if (bytes<sizeof(report)) return false;
    for (unsigned c=0;c<SS_LATENCY_CAUSE_CORES;++c) {
        if (!atomic_load_explicit(&cause_state(c).frozen,memory_order_acquire)) {
            struct ss_latency_cause_report *r=out;
            memset(r,0,sizeof(*r));
            r->magic=SS_LATENCY_CAUSE_MAGIC;r->version=SS_LATENCY_CAUSE_VERSION;r->bytes=sizeof(*r);
            r->cores=SS_LATENCY_CAUSE_CORES;r->phases=SS_LATENCY_CAUSE_PHASES;
            r->cases=SS_CAUSE_CASES;r->samples=SS_LATENCY_CAUSE_SAMPLES;
            r->flags=SS_CAUSE_SNAPSHOT_INCOMPLETE;
            return false;
        }
    }
    atomic_store_explicit(&armed,0,memory_order_release);
#ifdef SS_PERCPU_SHIFT
    for (unsigned c=0;c<SS_LATENCY_CAUSE_CORES;++c) report.core[c]=CAUSE_CORE(c);
#endif
    memcpy(report.dsu,ss_latency_cause_dsu_boot,sizeof(report.dsu));
    memcpy(out,&report,sizeof(report));
    return true;
}
static void configure(unsigned core)
{
    struct ss_latency_cause_core *r=&CAUSE_CORE(core);
    uint64_t saved=READ(daif);__asm__ volatile("msr daifset, #2" ::: "memory");
    uint64_t pmcr=READ(pmcr_el0),n=(pmcr>>11)&31;
    uint64_t all=((UINT64_C(1)<<n)-1)|CC_ENABLE;
    WRITE(pmcntenclr_el0,all);WRITE(pmintenclr_el1,all);WRITE(pmovsclr_el0,all);
    WRITE(pmccfiltr_el0,0);WRITE(pmuserenr_el0,USERENR);
    if (n>=EVENTS) {
        /* Count at EL0 and EL1 (filter bits zero), as the cycle counter does. */
        WRITE(pmevtyper0_el0,event_types[0]);WRITE(pmevtyper1_el0,event_types[1]);
        WRITE(pmevtyper2_el0,event_types[2]);WRITE(pmevtyper3_el0,event_types[3]);
        WRITE(pmevtyper4_el0,event_types[4]);
    }
    WRITE(pmcr_el0,(pmcr|UINT64_C(0x43))&~UINT64_C(0x0c));
    WRITE(pmccntr_el0,0);WRITE(pmcntenset_el0,CC_ENABLE|(n>=EVENTS?EVENT_ENABLE:0));ISB();
    report.events.pmceid0[core]=READ(pmceid0_el0);
    r->midr=READ(midr_el1);r->mpidr=READ(mpidr_el1);r->pmcr=READ(pmcr_el0);
    r->userenr=READ(pmuserenr_el0);r->filter=READ(pmccfiltr_el0);
    r->enabled=READ(pmcntenset_el0);r->overflow=READ(pmovsclr_el0);
    r->icc_ctlr=READ(icc_ctlr_el1);r->pmr=READ(icc_pmr_el1);
    r->status=(n>=EVENTS && (r->pmcr&0x4f)==0x41 && r->userenr==USERENR && !r->filter &&
        (r->enabled&all)==(CC_ENABLE|EVENT_ENABLE) && !(READ(pmintenset_el1)&all) && !(r->overflow&all))?
        SS_CAUSE_OK:SS_CAUSE_CONFIG;
    if (r->status==SS_CAUSE_OK) {
        r->cycle_begin=cycles();r->tick_begin=READ(cntpct_el0);r->ready=1;
        atomic_store_explicit(&cause_state(core).ready,1,memory_order_release);
    }
    WRITE(daif,saved);
}
void ss_latency_cause_irq_begin(unsigned core,unsigned interrupt)
{
    if (!atomic_load_explicit(&armed,memory_order_acquire) || !own_el1(core) ||
        atomic_load_explicit(&cause_state(core).frozen,memory_order_acquire)) return;
    if (!atomic_load_explicit(&cause_state(core).ready,memory_order_acquire)) {
        if (CAUSE_CORE(core).status==SS_CAUSE_CONFIG) return;
        configure(core);
    }
    if (!active(core)) return;
    ++cause_state(core).depth;
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
    if (cause_state(core).depth==1) ss_wake_seg_point(core,0);
    else WAKE_CHAIN(core).cur.nested=1;
#endif
    add(&CAUSE_CORE(core).irq_count,1);
    if (!interrupt) add(&CAUSE_CORE(core).sgi_irq_count,1);
}
void ss_latency_cause_irq_end(unsigned core)
{
    if (!active(core) || !own_el1(core) || !cause_state(core).depth) return;
    uint64_t saved=READ(daif);__asm__ volatile("msr daifset, #2" ::: "memory");
    CAUSE_CORE(core).cycle_end=cycles();CAUSE_CORE(core).tick_end=READ(cntpct_el0);
    /* Only the 64-bit cycle counter must not wrap; event differences are modular. */
    CAUSE_CORE(core).overflow=READ(pmovsclr_el0)&CC_ENABLE;
    if (CAUSE_CORE(core).overflow&CC_ENABLE) CAUSE_CORE(core).status=SS_CAUSE_CONFIG;
    --cause_state(core).depth;
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
    if (!cause_state(core).depth) ss_wake_seg_point(core,1);
#endif
    WRITE(daif,saved);
}
void ss_latency_cause_tick_begin(void)
{
    if (!active(0) || !own_el1(0) || cause_state(0).depth!=1 || cause_state(0).tick_depth) return;
    struct cause_state *s=&cause_state(0);
    s->tick=(struct ss_latency_cause_tick){0};s->phase=SS_LATENCY_CAUSE_PHASES;
    s->tick_depth=s->depth;
    uint64_t saved=READ(daif);__asm__ volatile("msr daifset, #2" ::: "memory");
    s->tick.interrupted=ss_latency_cause_irq_count(0);
    events_now(s->ev_tick_begin);
    s->tick.begin_tick=READ(cntpct_el0);s->tick.begin_cycles=cycles();
    WRITE(daif,saved);
}
void ss_latency_cause_release_begin(unsigned target,unsigned phase)
{
    struct cause_state *s=&cause_state(0);
    if (target>=SS_LATENCY_CAUSE_CORES || !active(0) || own()!=0 ||
        !s->tick_depth || s->depth!=s->tick_depth || s->release_depth) return;
    s->phase=phase;s->release_target=target;s->release_depth=s->depth;
    events_now(s->ev_begin);
    s->tick.target[target].release_begin=cycles();
}
void ss_latency_cause_release_end(unsigned target)
{
    uint64_t end;
    struct cause_state *s=&cause_state(0);
    if (target>=SS_LATENCY_CAUSE_CORES || !active(0) || own()!=0 ||
        s->release_depth!=s->depth || !s->release_depth || s->release_target!=target) return;
    end=cycles();events_since(s->ev_release[target],s->ev_begin);
    struct ss_latency_cause_tick_target *t=&s->tick.target[target];
    t->release_end=end;s->tick.release_mask|=UINT64_C(1)<<target;
    if (s->phase<SS_LATENCY_CAUSE_PHASES) {
        struct ss_latency_cause_target *r=&report.target[s->phase][target];
        uint64_t span=end-t->release_begin;
        add(&r->release_count,1);add(&r->release_total,span);maximum(&r->release_max,span);
        add(&r->release_sgi_total,t->release_sgi_cycles);maximum(&r->release_sgi_max,t->release_sgi_cycles);
        add(&r->release_sends,t->release_sends);
    }
    s->release_depth=0;
}
void ss_latency_cause_state_begin(unsigned target)
{
    struct cause_state *s=&cause_state(0);
    if (target>=SS_LATENCY_CAUSE_CORES || !active(0) || own()!=0 ||
        !s->tick_depth || s->depth!=s->tick_depth || s->state_depth) return;
    s->state_target=target;s->state_depth=s->depth;
    events_now(s->ev_begin);
    s->tick.target[target].state_begin=cycles();
}
void ss_latency_cause_state_end(unsigned target,unsigned ds,uint64_t deadline,uint64_t slice,bool due)
{
    uint64_t end;
    struct cause_state *s=&cause_state(0);
    if (target>=SS_LATENCY_CAUSE_CORES || !active(0) || own()!=0 ||
        !s->state_depth || s->state_depth!=s->depth || target!=s->state_target) return;
    end=cycles();events_since(s->ev_scan[target],s->ev_begin);
    struct ss_latency_cause_tick_target *t=&s->tick.target[target];
    t->state_end=end;t->deadline_state=ds;t->deadline=deadline;t->slice_deadline=slice;t->due=due;
    s->tick.state_mask|=UINT64_C(1)<<target;
    if (s->phase<SS_LATENCY_CAUSE_PHASES) {
        struct ss_latency_cause_target *r=&report.target[s->phase][target];uint64_t span=end-t->state_begin;
        add(&r->state_count,1);add(&r->state_total,span);maximum(&r->state_max,span);
        add(&r->state_sgi_total,t->state_sgi_cycles);maximum(&r->state_sgi_max,t->state_sgi_cycles);
        add(&r->state_sends,t->state_sends);
    }
    s->state_depth=0;
}
void ss_latency_cause_mask_tail_begin(void)
{
    struct cause_state *s=&cause_state(0);
    if (!active(0) || own()!=0 || !s->release_depth || s->depth!=s->release_depth || s->mask_depth) return;
    s->mask_depth=s->depth;s->tick.target[s->release_target].mask_tail_begin=cycles();
}
void ss_latency_cause_mask_tail_end(void)
{
    struct cause_state *s=&cause_state(0);
    if (!active(0) || own()!=0 || !s->mask_depth || s->depth!=s->mask_depth) return;
    uint64_t end=cycles();
    struct ss_latency_cause_tick_target *t=&s->tick.target[s->release_target];t->mask_tail_end=end;
    if (s->phase<SS_LATENCY_CAUSE_PHASES) {
        struct ss_latency_cause_target *r=&report.target[s->phase][s->release_target];
        add(&r->mask_tail_total,end-t->mask_tail_begin);maximum(&r->mask_tail_max,end-t->mask_tail_begin);
    }
    s->mask_depth=0;
}
void ss_latency_cause_sgi_begin(unsigned target)
{
    unsigned core=own();
    if (!active(core) || target>=SS_LATENCY_CAUSE_CORES || cause_state(core).depth>=DEPTHS) return;
    struct sgi_scope *p=&cause_state(core).sgi[cause_state(core).depth];
    if (p->nesting++) return;
    p->target=target;p->sends=0;p->irq=ss_latency_cause_irq_count(core);p->begin=cycles();
}
void ss_latency_cause_sgi_sent(unsigned target)
{
    unsigned core=own();
    if (!active(core) || target>=SS_LATENCY_CAUSE_CORES || cause_state(core).depth>=DEPTHS) return;
    struct sgi_scope *p=&cause_state(core).sgi[cause_state(core).depth];
    if (p->nesting && p->target==target) ++p->sends;
}
void ss_latency_cause_sgi_end(unsigned target)
{
    unsigned core=own();
    if (!active(core) || target>=SS_LATENCY_CAUSE_CORES || cause_state(core).depth>=DEPTHS) return;
    struct cause_state *s=&cause_state(core);struct sgi_scope *p=&s->sgi[s->depth];
    if (!p->nesting) return;
    if (--p->nesting || p->target!=target) return;
    uint64_t end=cycles(),span=end-p->begin;
    if (!p->sends) return;
    struct ss_latency_cause_sgi *r=&report.sgi[core][target];
    add(&r->count,p->sends);add(&r->total_cycles,span);maximum(&r->max_cycles,span);
    if (p->irq!=ss_latency_cause_irq_count(core)) add(&r->interrupted,1);
    if (core || !s->tick_depth || s->depth!=s->tick_depth) return;
    if (s->release_depth && s->release_target==target) {
        s->tick.target[target].release_sgi_cycles+=span;s->tick.target[target].release_sends+=p->sends;
    } else if (s->state_depth && s->state_target==target) {
        s->tick.target[target].state_sgi_cycles+=span;s->tick.target[target].state_sends+=p->sends;
    }
}

/* x0 selects the case, x1 the resident Normal-memory line, x2 the production
 * SGI value, x3 the PMR value to write: the unchanged PMR for cases 10 and 14,
 * a different value for cases 15 and 16 (the band build's PMR change cases),
 * after which the entry PMR is restored outside the measured interval. Every
 * body shares the same ISB endpoints. No stack or report store occurs between
 * the two PMCCNTR reads. Raw SGI+DSB does not have the preceding context
 * synchronization of the SYNC cases. */
__attribute__((naked,noinline)) uint64_t ss_latency_cause_bench_leaf(unsigned which,uint64_t *line,uint64_t sgi,uint64_t pmr)
{
    __asm__ volatile(
        "mrs x4, daif\n msr daifset, #2\n mrs x8, icc_pmr_el1\n ldr x5, [x1]\n add x5, x5, #1\n dsb sy\n isb\n dsb ishst\n"
        "adr x7, 80f\n ldrsw x6, [x7, w0, uxtw #2]\n add x7, x7, x6\n br x7\n"
        ".macro CASE label, body:vararg\n \\label:\n isb\n mrs x6, pmccntr_el0\n \\body\n b 90f\n .endm\n"
        "CASE 1, nop\n CASE 2, isb\n CASE 3, dsb ish\n CASE 4, dsb sy\n"
        "CASE 5, str x5, [x1]\n"
        "6: isb\n mrs x6, pmccntr_el0\n str x5, [x1]\n dsb ish\n b 90f\n"
        "7: isb\n mrs x6, pmccntr_el0\n str x5, [x1]\n dsb sy\n b 90f\n"
        "CASE 8, msr icc_sgi1r_el1, x2\n"
        "9: isb\n mrs x6, pmccntr_el0\n msr icc_sgi1r_el1, x2\n dsb ish\n b 90f\n"
        "10: isb\n mrs x6, pmccntr_el0\n msr icc_sgi1r_el1, x2\n dsb sy\n b 90f\n"
        "CASE 11, msr icc_pmr_el1, x3\n"
        "12: isb\n mrs x6, pmccntr_el0\n msr icc_sgi1r_el1, x2\n isb\n b 90f\n"
        "13: isb\n mrs x6, pmccntr_el0\n msr icc_sgi1r_el1, x2\n isb\n dsb ish\n b 90f\n"
        "14: isb\n mrs x6, pmccntr_el0\n msr icc_sgi1r_el1, x2\n isb\n dsb sy\n b 90f\n"
        "15: isb\n mrs x6, pmccntr_el0\n msr icc_pmr_el1, x3\n dsb sy\n b 90f\n"
        "CASE 16, msr icc_pmr_el1, x3\n"
        "17: isb\n mrs x6, pmccntr_el0\n msr icc_pmr_el1, x3\n dsb sy\n isb\n b 90f\n"
        "90: isb\n mrs x7, pmccntr_el0\n sub x0, x7, x6\n msr icc_pmr_el1, x8\n dsb sy\n isb\n msr daif, x4\n ret\n"
        ".purgem CASE\n .balign 4\n 80:\n"
        ".word 1b-80b,2b-80b,3b-80b,4b-80b,5b-80b,6b-80b,7b-80b\n"
        ".word 8b-80b,9b-80b,10b-80b,11b-80b,12b-80b,13b-80b,14b-80b,15b-80b\n"
        ".word 16b-80b,17b-80b\n");
}
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
/* The band build's PMR change cases (leaf cases 15 and 16): a write that
 * changes the mask alone, and the context restore's write, DSB SY and ISB.
 * The written value alternates between 0xd0 and 0xf0, the band 3 mask and the
 * open mask, and is 0xe0 when that equals the entry PMR, so every write
 * changes the mask. */
#define SS_BAND_PMR_CASES 2u
static struct { uint64_t count[SS_BAND_PMR_CASES], cycles[SS_BAND_PMR_CASES][SS_LATENCY_CAUSE_SAMPLES]; } band_pmr;
bool ss_band_pmr_snapshot(uint64_t count[2], uint64_t cycles[2][SS_LATENCY_CAUSE_SAMPLES])
{
    if (!atomic_load_explicit(&bench_completed,memory_order_acquire)) return false;
    memcpy(count,band_pmr.count,sizeof(band_pmr.count));
    memcpy(cycles,band_pmr.cycles,sizeof(band_pmr.cycles));
    return true;
}
#else
#define SS_BAND_PMR_CASES 0u
#endif
static void bench_step(void)
{
    if (!atomic_load_explicit(&bench_requested,memory_order_acquire) ||
        atomic_load_explicit(&bench_completed,memory_order_acquire)) return;
    report.bench.requested=1;
    if (report.bench.pending) {
        uint64_t observed=__atomic_load_n(&CAUSE_CORE(1).sgi_irq_count,__ATOMIC_ACQUIRE);
        if (observed==bench_irq_before) { ++report.bench.delivery_wait_ticks;return; }
        report.bench.sgi_observed+=observed-bench_irq_before;report.bench.pending=0;
    }
    for (unsigned c=0;c<SS_CAUSE_CASES;++c) {
        unsigned sample=(unsigned)report.bench.count[c];
        if (sample>=SS_LATENCY_CAUSE_SAMPLES) continue;
#ifdef SUNSTONE_LATENCY_BAND_SWITCH
        /* The PMR change samples interleave with the last case's. */
        if (c+1==SS_CAUSE_CASES) {
            for (unsigned k=0;k<SS_BAND_PMR_CASES;++k) {
                unsigned n=(unsigned)band_pmr.count[k];
                if (n>sample) continue;
                uint64_t entry=READ(icc_pmr_el1),change=(n&1u)?0xd0u:0xf0u;
                if (change==entry) change=0xe0u;
                band_pmr.cycles[k][n]=ss_latency_cause_bench_leaf(SS_CAUSE_CASES+k,&bench_store,portSGI1R_VALUE(0,1),change);
                band_pmr.count[k]=n+1;
                return;
            }
        }
#endif
        if (c==SS_CAUSE_BLANK) {
            /* The real empty release hooks retain their begin store and call
             * overhead. No notification or SGI runs between them. The measured
             * workload already stopped, and no phase aggregate is changed. */
            cause_state(0).tick_depth=cause_state(0).depth;
            ss_latency_cause_release_begin(0,SS_LATENCY_CAUSE_PHASES);
            ss_latency_cause_release_end(0);
            cause_state(0).tick_depth=0;
            observer_sample[sample]=cause_state(0).tick.target[0].release_end-cause_state(0).tick.target[0].release_begin;
            ++report.bench.observer_count;
        }
        bool sends=c==SS_CAUSE_SGI || c==SS_CAUSE_SGI_ISH || c==SS_CAUSE_SGI_SY ||
            c==SS_CAUSE_SGI_SYNC || c==SS_CAUSE_SGI_SYNC_ISH || c==SS_CAUSE_SGI_SYNC_SY;
        if (sends) bench_irq_before=__atomic_load_n(&CAUSE_CORE(1).sgi_irq_count,__ATOMIC_ACQUIRE);
        uint64_t value=ss_latency_cause_bench_leaf(c,&bench_store,portSGI1R_VALUE(0,1),READ(icc_pmr_el1));
        if (sends) { ++report.bench.sgi_sends;report.bench.pending=1; }
        report.bench.cycles[c][sample]=value;report.bench.count[c]=sample+1;
        if (c+1==SS_CAUSE_CASES && sample+1==SS_LATENCY_CAUSE_SAMPLES) {
            for (unsigned i=1;i<SS_LATENCY_CAUSE_SAMPLES;++i) {
                uint64_t v=observer_sample[i];unsigned j=i;
                while (j && observer_sample[j-1]>v) { observer_sample[j]=observer_sample[j-1];--j; }
                observer_sample[j]=v;
            }
            report.bench.observer_min=observer_sample[0];
            report.bench.observer_median=observer_sample[SS_LATENCY_CAUSE_SAMPLES/2-1];
            report.bench.observer_max=observer_sample[SS_LATENCY_CAUSE_SAMPLES-1];
            report.bench.done=1;atomic_store_explicit(&bench_completed,1,memory_order_release);
        }
        return;
    }
}
void ss_latency_cause_tick_end(void)
{
    struct cause_state *s=&cause_state(0);
    if (!active(0) || !own_el1(0) || !s->tick_depth || s->depth!=s->tick_depth) return;
    uint64_t saved=READ(daif);__asm__ volatile("msr daifset, #2" ::: "memory");
    uint64_t end=cycles(),tick=READ(cntpct_el0);
    events_since(s->ev_tick,s->ev_tick_begin);
    s->tick.end_cycles=end;s->tick.end_tick=tick;
    s->tick.interrupted=ss_latency_cause_irq_count(0)-s->tick.interrupted;
    WRITE(daif,saved);
    uint64_t count=report.tick.count+1;
    if (s->tick.release_mask==SUNSTONE_LATENCY_RELEASE_MASK && s->tick.state_mask==ss_kernel_tick_scan_mask()) {
        struct ss_latency_cause_events *e=&report.events;
        if (end-s->tick.begin_cycles>report.tick.end_cycles-report.tick.begin_cycles) {
            report.tick=s->tick;
            memcpy(e->tick,s->ev_tick,sizeof(e->tick));
            memcpy(e->release,s->ev_release,sizeof(e->release));
            memcpy(e->scan,s->ev_scan,sizeof(e->scan));
        }
        report.tick.count=count;
        if (s->phase<SS_LATENCY_CAUSE_PHASES) {
            unsigned p=s->phase;
            uint64_t outside=end-s->tick.begin_cycles,outside_ev[EVENTS];
            memcpy(outside_ev,s->ev_tick,sizeof(outside_ev));
            for (unsigned t=0;t<SS_LATENCY_CAUSE_CORES;++t) {
                const struct ss_latency_cause_tick_target *x=&s->tick.target[t];
                uint64_t rel=x->release_end-x->release_begin,scan=x->state_end-x->state_begin;
                outside-=rel+scan;
                e->phase_release_cycles[p][t]+=rel;e->phase_scan_cycles[p][t]+=scan;
                for (unsigned i=0;i<EVENTS;++i) {
                    e->phase_release[p][t][i]+=s->ev_release[t][i];e->phase_scan[p][t][i]+=s->ev_scan[t][i];
                    outside_ev[i]-=s->ev_release[t][i]+s->ev_scan[t][i];
                }
            }
            ++e->phase_ticks[p];e->phase_cycles[p]+=end-s->tick.begin_cycles;e->phase_outside_cycles[p]+=outside;
            for (unsigned i=0;i<EVENTS;++i) { e->phase_events[p][i]+=s->ev_tick[i];e->phase_outside[p][i]+=outside_ev[i]; }
#ifdef SUNSTONE_LATENCY_WAKE_SEGMENTS
            if (p==1) wake_tick(s,end,outside,outside_ev);
#endif
        }
    }
    s->tick_depth=0;
    bench_step();
}
#endif
