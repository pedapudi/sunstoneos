/* Read the radio timeline's core-0 projection of the system counters. */
#ifdef SUNSTONE_SYSINFO_ACCOUNT
#include "core_load.h"
#include "ss_account.h"
#include "sunstone_obs.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct core_load_item {
    struct core_load_item *next;
    uint64_t id, ticks, count;
    unsigned slot;
    bool named;
};
static uint32_t microseconds(uint64_t ticks, uint64_t frequency)
{
    return (uint32_t)((ticks / frequency) * 1000000 +
                      (ticks % frequency) * 1000000 / frequency);
}
static void forget_before(struct core_load_item **at, uint64_t id, uint32_t *taken)
{
    while (*at && (*at)->id < id) {
        struct core_load_item *old = *at;
        *at = old->next;
        if (old->slot < CORE_LOAD_TASKS-1) *taken &= ~(UINT32_C(1) << old->slot);
        free(old);
    }
}
void core_load_close(struct core_load_cursor *cursor)
{
    uint32_t unused=0;
    forget_before(&cursor->task,UINT64_MAX,&unused);
    forget_before(&cursor->irq,UINT64_MAX,&unused);
    cursor->at=0;
}
/* Enumeration and the previous observations both follow boot ID order. Rows
 * retired since the last span release their storage and timeline name slot. */
static void scan(struct core_load_item **head, struct core_load_report *out,
                 bool irq, uint64_t frequency)
{
    uint32_t taken = 0;
    _Static_assert(CORE_LOAD_TASKS==32,"radio task slots fit a word");
    for (struct core_load_item *p=*head; !irq && p; p=p->next)
        if (p->slot < CORE_LOAD_TASKS-1) taken |= UINT32_C(1) << p->slot;
    struct ss_obs_cursor cursor = {0};
    char path[sizeof("task/18446744073709551615")];
    struct ss_obs_entry e = {.path={.data=path,.capacity=sizeof(path)}};
    uint64_t overflow_ticks=0, overflow_count=0;
    bool overflow=false, overflow_name=false;
    int rc;
    while ((rc=ss_obs_next(&cursor,irq ? "irq":"task",&e))==1) {
        if (irq && strncmp(path,"irq/0/",6)) continue;
        forget_before(head,e.id,&taken);
        struct core_load_item *p=*head;
        if (!p || p->id!=e.id) {
            p=calloc(1,sizeof(*p));
            if (!p) return;
            p->id=e.id;
            p->next=*head;
            p->slot=CORE_LOAD_TASKS-1;
            if (!irq && ~(taken|UINT32_C(0x80000000))) {
                p->slot=(unsigned)__builtin_ctz(~(taken|UINT32_C(0x80000000)));
                taken |= UINT32_C(1) << p->slot;
            }
            *head=p;
        }
        head=&p->next;
        struct ss_obs_reader reader={0};
        if (ss_obs_open(e.id,&reader)) continue;
        uint64_t t=0, count=0;
        const char *name=NULL;
        int sampled=irq ? ss_account_radio_irq(&reader,&count,&t) : ss_account_radio_task(&reader,&name,&t);
        if (!sampled) {
            uint64_t delta=t-p->ticks;
            if (irq && count!=p->count) {
                if (out->irqs < CORE_LOAD_IRQS-1) {
                    unsigned n=out->irqs++;
                    out->irq[n].id=(uint32_t)strtoul(path+6,NULL,10);
                    out->irq[n].us=microseconds(delta,frequency);
                    out->irq[n].count=(uint32_t)(count-p->count);
                } else {
                    overflow=true;
                    overflow_ticks+=delta;
                    overflow_count+=count-p->count;
                }
            } else if (!irq) {
                if (p->slot < CORE_LOAD_TASKS-1) {
                    unsigned n=out->tasks++;
                    out->task[n].index=p->slot;
                    out->task[n].us=microseconds(delta,frequency);
                    out->task[n].first=!p->named;
                    if (!p->named) strncpy(out->task[n].name,name,CORE_LOAD_NAME);
                } else {
                    overflow=true;
                    overflow_name |= !p->named;
                    overflow_ticks+=delta;
                }
                p->named=true;
            }
            p->ticks=t; p->count=count;
        }
        ss_obs_close(&reader);
    }
    if (rc==0) forget_before(head,UINT64_MAX,&taken);
    if (!overflow) return;
    if (irq) {
        unsigned n=out->irqs++;
        out->irq[n].id=UINT32_MAX;
        out->irq[n].us=microseconds(overflow_ticks,frequency);
        out->irq[n].count=(uint32_t)overflow_count;
    } else {
        unsigned n=out->tasks++;
        out->task[n].index=CORE_LOAD_TASKS-1;
        out->task[n].us=microseconds(overflow_ticks,frequency);
        out->task[n].first=overflow_name;
        memcpy(out->task[n].name,"(others)",sizeof("(others)"));
    }
}
void core_load_take(struct core_load_cursor *cursor, struct core_load_report *out)
{
    memset(out,0,sizeof(*out));
    struct ss_account_cpu sample;
    if (ss_account_cpu(0,&sample)) return;
    uint64_t frequency=sample.frequency;
    uint64_t start=cursor->at ? cursor->at : ss_account_first_tick();
    out->span_us=start ? microseconds(sample.ticks-start,frequency) : 0;
    cursor->at=sample.ticks;
    scan(&cursor->task,out,false,frequency);
    scan(&cursor->irq,out,true,frequency);
}
#else
/* Core 0's load per task and per interrupt (include/core_load.h). The image links it with vTaskSwitchContext and
 * vApplicationIRQHandler wrapped (cmake/a733-os.cmake, radio-scan).
 *
 * Core 0 alone writes the totals, in its context switch and its interrupts, with interrupts masked. They only grow. Each
 * update is bracketed by a sequence count, odd while it runs, so core_load_take can copy them from any core: the radio
 * owner that takes the reports runs on the network core (A733_SMP_NETWORK_CORE), which may be core 0. The taker keeps what it
 * reported last and reports the difference. */
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#include <string.h>
#include "core_load.h"

extern void __real_vTaskSwitchContext(BaseType_t core);
extern void __real_vApplicationIRQHandler(uint64_t interrupt);
extern void *volatile pxCurrentTCBs[];

static uint64_t ticks(void){uint64_t v;__asm__ volatile("isb\n mrs %0,cntvct_el0":"=r"(v)::"memory");return v;}
#define TICKS_PER_US 24u /* the A733's generic timer runs at 24 MHz */
/* Written by core 0 only, between the two increments of seq. */
static struct {
    atomic_uint seq;
    struct { const void *tcb; uint64_t ticks; } task[CORE_LOAD_TASKS];
    unsigned tasks;
    struct { uint32_t id, count; uint64_t ticks; } irq[CORE_LOAD_IRQS];
    unsigned irqs;
    const void *current;          /* the task core 0 runs, as of the last switch */
    uint64_t in_at, irq_in_current; /* when it was switched in; interrupt time since */
    unsigned depth; uint64_t irq_at;
    uint64_t start_at;            /* core 0's first switch */
} L;
/* The taker's own state: what each slot had when it was last reported. */
static struct {
    uint64_t task[CORE_LOAD_TASKS], irq[CORE_LOAD_IRQS]; uint32_t irq_count[CORE_LOAD_IRQS];
    uint8_t named[CORE_LOAD_TASKS]; uint64_t at;
} T;

static void update_begin(void)
{
    atomic_store_explicit(&L.seq,atomic_load_explicit(&L.seq,memory_order_relaxed)+1u,memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
}
static void update_end(void)
{atomic_store_explicit(&L.seq,atomic_load_explicit(&L.seq,memory_order_relaxed)+1u,memory_order_release);}
static unsigned slot(const void *tcb)
{
    for(unsigned i=0;i<L.tasks;++i)if(L.task[i].tcb==tcb)return i;
    if(L.tasks<CORE_LOAD_TASKS-1u){L.task[L.tasks].tcb=tcb;return L.tasks++;}
    return CORE_LOAD_TASKS-1u; /* every further task, unnamed */
}
void __wrap_vTaskSwitchContext(BaseType_t core)
{
    const void *before=portCURRENT_TCB(core);
    __real_vTaskSwitchContext(core);
    const void *after=portCURRENT_TCB(core);
    if(after==before&&(core!=0||L.current))return;
    const uint64_t now=ticks();
    if(core!=0)return;
    update_begin();
    if(L.current)L.task[slot(L.current)].ticks+=now-L.in_at-L.irq_in_current;
    else L.start_at=now;
    L.current=after;L.in_at=now;L.irq_in_current=0;
    update_end();
}
void __wrap_vApplicationIRQHandler(uint64_t interrupt)
{
    if(portGET_CORE_ID()!=0){__real_vApplicationIRQHandler(interrupt);return;}
    const uint64_t start=ticks();
    if(!L.depth){update_begin();L.irq_at=start;L.depth=1;update_end();}
    else ++L.depth;
    __real_vApplicationIRQHandler(interrupt);
    if(L.depth>1){--L.depth;return;} /* a nested interrupt is charged to the one it interrupted */
    const uint64_t spent=ticks()-L.irq_at;
    update_begin();
    L.depth=0;L.irq_in_current+=spent;
    unsigned i=0;
    while(i<L.irqs&&L.irq[i].id!=(uint32_t)interrupt)++i;
    if(i==L.irqs){if(L.irqs<CORE_LOAD_IRQS-1u)L.irq[L.irqs++].id=(uint32_t)interrupt;else i=CORE_LOAD_IRQS-1u;}
    if(i==CORE_LOAD_IRQS-1u)L.irq[i].id=UINT32_MAX; /* every further interrupt number */
    L.irq[i].ticks+=spent;++L.irq[i].count;
    update_end();
}

static uint32_t us(uint64_t t){return (uint32_t)(t/TICKS_PER_US);}
/* A copy of core 0's totals as of one instant, with the slice of the task it runs charged up to that instant: up to now
 * when core 0 runs the task, and up to the interrupt's entry when it is in one. */
static struct {
    const void *tcb[CORE_LOAD_TASKS]; uint64_t task[CORE_LOAD_TASKS];
    uint32_t id[CORE_LOAD_IRQS], count[CORE_LOAD_IRQS]; uint64_t irq[CORE_LOAD_IRQS];
    unsigned tasks; uint64_t now, start_at;
} S;
static void snapshot(void)
{
    for(;;){
        const unsigned seq=atomic_load_explicit(&L.seq,memory_order_acquire);
        if(seq&1u)continue; /* core 0 is in an update, which runs to its end with interrupts masked */
        S.now=ticks();S.start_at=L.start_at;S.tasks=L.tasks;
        for(unsigned i=0;i<CORE_LOAD_TASKS;++i){S.tcb[i]=L.task[i].tcb;S.task[i]=L.task[i].ticks;}
        for(unsigned i=0;i<CORE_LOAD_IRQS;++i){S.id[i]=L.irq[i].id;S.count[i]=L.irq[i].count;S.irq[i]=L.irq[i].ticks;}
        const void *current=L.current;const uint64_t in_at=L.in_at,irq_in=L.irq_in_current,irq_at=L.irq_at;
        const unsigned depth=L.depth;
        atomic_thread_fence(memory_order_acquire);
        if(atomic_load_explicit(&L.seq,memory_order_relaxed)!=seq)continue;
        if(current){
            const uint64_t end=depth?irq_at:S.now;
            unsigned i=0;
            while(i<S.tasks&&S.tcb[i]!=current)++i;
            /* A task that core 0 has not yet switched out has no slot while the table has room: its slice is reported
             * once the switch gives it one. When the table is full, it shares the last slot. */
            if(i==S.tasks&&S.tasks==CORE_LOAD_TASKS-1u)i=CORE_LOAD_TASKS-1u;
            if((i<S.tasks||i==CORE_LOAD_TASKS-1u)&&end>in_at+irq_in)S.task[i]+=end-in_at-irq_in;
        }
        return;
    }
}
void core_load_take(struct core_load_cursor *cursor, struct core_load_report *out)
{
    (void)cursor;
    memset(out,0,sizeof(*out));
    snapshot();
    out->span_us=T.at?us(S.now-T.at):S.start_at?us(S.now-S.start_at):0u;T.at=S.now;
    for(unsigned i=0;i<CORE_LOAD_TASKS;++i){
        /* Every task with a slot, and the shared last slot when it has time to report. */
        if(i>=S.tasks&&!(i==CORE_LOAD_TASKS-1u&&S.task[i]!=T.task[i]))continue;
        const unsigned k=out->tasks++;
        out->task[k].index=(uint8_t)i;out->task[k].us=us(S.task[i]-T.task[i]);out->task[k].first=!T.named[i];
        if(!T.named[i])
            strncpy(out->task[k].name,S.tcb[i]?pcTaskGetName((TaskHandle_t)(uintptr_t)S.tcb[i]):"(others)",CORE_LOAD_NAME);
        T.named[i]=1;T.task[i]=S.task[i];
    }
    for(unsigned i=0;i<CORE_LOAD_IRQS;++i){
        if(S.count[i]==T.irq_count[i])continue;
        const unsigned k=out->irqs++;
        out->irq[k].id=S.id[i];out->irq[k].us=us(S.irq[i]-T.irq[i]);out->irq[k].count=S.count[i]-T.irq_count[i];
        T.irq[i]=S.irq[i];T.irq_count[i]=S.count[i];
    }
}

void core_load_close(struct core_load_cursor *cursor) { (void)cursor; }
#endif
