/* Core 0's load per task and per interrupt (include/core_load.h). The image links it with vTaskSwitchContext and
 * vApplicationIRQHandler wrapped (cmake/a733-os.cmake, radio-scan). Every update runs on core 0
 * with interrupts masked: in the switch, in the interrupt, or in the callers below, which mask them. */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include <string.h>
#include "core_load.h"

extern void __real_vTaskSwitchContext(BaseType_t core);
extern void __real_vApplicationIRQHandler(uint64_t interrupt);
extern void *volatile pxCurrentTCBs[];

static uint64_t ticks(void){uint64_t v;__asm__ volatile("isb\n mrs %0,cntvct_el0":"=r"(v)::"memory");return v;}
#define TICKS_PER_US 24u /* the A733's generic timer runs at 24 MHz */
static struct {
    struct { const void *tcb; uint64_t ticks; uint8_t reported; } task[CORE_LOAD_TASKS];
    unsigned tasks;
    struct { uint32_t id, count; uint64_t ticks; } irq[CORE_LOAD_IRQS];
    unsigned irqs;
    const void *current;          /* the task core 0 runs, as of the last switch */
    uint64_t in_at, irq_in_current; /* when it was switched in; interrupt time since */
    unsigned depth; uint64_t irq_at;
    uint64_t span_at;
} L;

static unsigned slot(const void *tcb)
{
    for(unsigned i=0;i<L.tasks;++i)if(L.task[i].tcb==tcb)return i;
    if(L.tasks<CORE_LOAD_TASKS-1u){L.task[L.tasks].tcb=tcb;return L.tasks++;}
    return CORE_LOAD_TASKS-1u; /* every further task, unnamed */
}
static void charge(uint64_t now)
{
    if(!L.current)return;
    const uint64_t ran=now-L.in_at-L.irq_in_current;
    L.task[slot(L.current)].ticks+=ran;
    L.in_at=now;L.irq_in_current=0;
}
void __wrap_vTaskSwitchContext(BaseType_t core)
{
    const void *before=portCURRENT_TCB(core);
    __real_vTaskSwitchContext(core);
    const void *after=portCURRENT_TCB(core);
    if(after==before&&(core!=0||L.current))return;
    const uint64_t now=ticks();
    if(core!=0)return;
    if(L.current)charge(now);else L.span_at=now;
    L.current=after;L.in_at=now;L.irq_in_current=0;
}
void __wrap_vApplicationIRQHandler(uint64_t interrupt)
{
    if(portGET_CORE_ID()!=0){__real_vApplicationIRQHandler(interrupt);return;}
    const uint64_t start=ticks();
    if(!L.depth++)L.irq_at=start;
    __real_vApplicationIRQHandler(interrupt);
    if(--L.depth)return; /* a nested interrupt is charged to the one it interrupted */
    const uint64_t spent=ticks()-L.irq_at;
    L.irq_in_current+=spent;
    unsigned i=0;
    while(i<L.irqs&&L.irq[i].id!=(uint32_t)interrupt)++i;
    if(i==L.irqs){if(L.irqs<CORE_LOAD_IRQS-1u)L.irq[L.irqs++].id=(uint32_t)interrupt;else i=CORE_LOAD_IRQS-1u;}
    if(i==CORE_LOAD_IRQS-1u)L.irq[i].id=UINT32_MAX; /* every further interrupt number */
    L.irq[i].ticks+=spent;++L.irq[i].count;
}
static uint32_t us(uint64_t t){return (uint32_t)(t/TICKS_PER_US);}
void core_load_take(struct core_load_report *out)
{
    memset(out,0,sizeof(*out));
    const UBaseType_t mask=portSET_INTERRUPT_MASK_FROM_ISR();
    const uint64_t now=ticks();
    charge(now);
    out->span_us=L.span_at?us(now-L.span_at):0u;L.span_at=now;
    for(unsigned i=0;i<CORE_LOAD_TASKS;++i){
        if(i>=L.tasks&&!(i==CORE_LOAD_TASKS-1u&&L.task[i].ticks))continue;
        const unsigned k=out->tasks++;
        out->task[k].index=(uint8_t)i;out->task[k].us=us(L.task[i].ticks);out->task[k].first=!L.task[i].reported;
        if(!L.task[i].reported)
            strncpy(out->task[k].name,L.task[i].tcb?pcTaskGetName((TaskHandle_t)(uintptr_t)L.task[i].tcb):"(others)",
                CORE_LOAD_NAME);
        L.task[i].reported=1;L.task[i].ticks=0;
    }
    for(unsigned i=0;i<CORE_LOAD_IRQS;++i){
        if(!L.irq[i].count)continue;
        const unsigned k=out->irqs++;
        out->irq[k].id=L.irq[i].id;out->irq[k].us=us(L.irq[i].ticks);out->irq[k].count=L.irq[i].count;
        L.irq[i].ticks=0;L.irq[i].count=0;
    }
    portCLEAR_INTERRUPT_MASK_FROM_ISR(mask);
}
