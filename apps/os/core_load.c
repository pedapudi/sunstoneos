/* Read the radio timeline's projection of the system counters: core 0's tasks and interrupts, and the radio's interrupt
 * where it is routed. */
#include "core_load.h"
#include "ss_account.h"
#include "os_obs_memory.h"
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
/* The radio module's interrupt (INTID 194) is counted on whichever core it is routed to, so that the report reads the
 * same whether the line is on the radio owner's core or on core 0 (SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE). */
#define RADIO_INTID "194"
static bool counted(const char *path)
{
    if (!strncmp(path,"irq/0/",6)) return true;
    const char *intid=strchr(path+4,'/');
    return intid && !strcmp(intid+1,RADIO_INTID);
}
static uint32_t microseconds(uint64_t ticks, uint64_t frequency)
{
    return (uint32_t)((ticks / frequency) * 1000000 +
                      (ticks % frequency) * 1000000 / frequency);
}
static void forget_before(struct core_load_item **at, uint64_t id, uint32_t *taken)
{
    while (*at && (!id || (*at)->id < id)) {
        struct core_load_item *old = *at;
        *at = old->next;
        if (old->slot < CORE_LOAD_TASKS-1) *taken &= ~(UINT32_C(1) << old->slot);
        os_obs_free(old);
    }
}
void core_load_close(struct core_load_cursor *cursor)
{
    uint32_t unused=0;
    forget_before(&cursor->task,0,&unused);
    forget_before(&cursor->irq,0,&unused);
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
        if (irq && !counted(path)) continue;
        forget_before(head,e.id,&taken);
        struct core_load_item *p=*head;
        if (!p || p->id!=e.id) {
            p=os_obs_calloc(1,sizeof(*p));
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
    if (rc==0) forget_before(head,0,&taken);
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
