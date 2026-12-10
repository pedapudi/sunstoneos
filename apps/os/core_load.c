/* Core 0's load per task and per interrupt (include/core_load.h). The image links it with vTaskSwitchContext,
 * vApplicationIRQHandler and xCalculateSleepTime wrapped (cmake/a733-os.cmake, radio-scan).
 *
 * Core 0 alone writes the totals, in its context switch and its interrupts, with interrupts masked. They only grow. Each
 * update is bracketed by a sequence count, odd while it runs, so core_load_take can copy them from any core: the radio
 * owner that takes the reports runs on core 0 or on the network core (A733_SMP_RADIO_CORE). The taker keeps what it
 * reported last and reports the difference. */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include <stdatomic.h>
#include <string.h>
#include "core_load.h"

extern void __real_vTaskSwitchContext(BaseType_t core);
extern void __real_vApplicationIRQHandler(uint64_t interrupt);
extern TickType_t __real_xCalculateSleepTime(void);
extern TaskHandle_t FreeRTOS_GetIPTaskHandle(void);
extern QueueHandle_t xNetworkEventQueue;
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
/* The IP task, on whichever core it runs: its event wait (set before the wait, cleared when the wait returns), its state
 * (0 running, 1 ready, 2 blocked, 3 not yet seen) and since when, and its time in each state. The state changes only in its
 * own core's switch. */
static struct { volatile uint8_t waiting, state; volatile uint64_t since, t[3]; } ip={.state=3};
/* The taker's own state: what each slot had when it was last reported. */
static struct {
    uint64_t task[CORE_LOAD_TASKS], irq[CORE_LOAD_IRQS]; uint32_t irq_count[CORE_LOAD_IRQS];
    uint8_t named[CORE_LOAD_TASKS]; uint64_t at; uint32_t ip[3];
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
/* The IP task leaves or takes a core: its time in the state it leaves. Off the core it is blocked when it waits in its
 * event wait with nothing queued, and ready otherwise: preempted, or woken and not yet run. Its running time includes
 * the interrupts taken on its core. */
static void ip_switch(const void *before,const void *after,uint64_t now)
{
    const void *task=FreeRTOS_GetIPTaskHandle();
    if(!task||before==after||(before!=task&&after!=task))return;
    const unsigned state=after==task?0u:
        ip.waiting&&xNetworkEventQueue&&!uxQueueMessagesWaitingFromISR(xNetworkEventQueue)?2u:1u;
    if(ip.state<3u)ip.t[ip.state]+=now-ip.since;
    ip.since=now;ip.state=(uint8_t)state;
}
void __wrap_vTaskSwitchContext(BaseType_t core)
{
    const void *before=portCURRENT_TCB(core);
    __real_vTaskSwitchContext(core);
    const void *after=portCURRENT_TCB(core);
    if(after==before&&(core!=0||L.current))return;
    const uint64_t now=ticks();
    ip_switch(before,after,now);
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
TickType_t __wrap_xCalculateSleepTime(void)
{
    ip.waiting=1;
    return __real_xCalculateSleepTime();
}
void core_load_ip_event(void){ip.waiting=0;}

static uint32_t us(uint64_t t){return (uint32_t)(t/TICKS_PER_US);}
void core_load_ip(uint32_t out[3])
{
    /* The IP task's core may change its state meanwhile: a read torn across that change is diagnostic error only. */
    const unsigned state=ip.state;const uint64_t since=ip.since,now=ticks();
    uint64_t t[3]={ip.t[0],ip.t[1],ip.t[2]};
    if(state<3u&&now>since)t[state]+=now-since;
    for(unsigned i=0;i<3u;++i)out[i]=us(t[i]);
}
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
void core_load_take(struct core_load_report *out)
{
    memset(out,0,sizeof(*out));
    snapshot();
    uint32_t ipus[3];core_load_ip(ipus);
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
    out->ip_run_us=ipus[0]-T.ip[0];out->ip_ready_us=ipus[1]-T.ip[1];out->ip_blocked_us=ipus[2]-T.ip[2];
    for(unsigned i=0;i<3u;++i)T.ip[i]=ipus[i];
}
