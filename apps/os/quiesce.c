#include "quiesce.h"
#include "sunstone_stack_callbacks.h"

extern int os_stop_requested(void);
extern int os_cpu_return_failing(void);
/* Weak: the host checks of the returning lifetime link no resident stop. */
extern int os_stop_resident(void) __attribute__((weak));
static struct os_quiesce *owners;
static atomic_flag registration = ATOMIC_FLAG_INIT;
static unsigned sealed;
static atomic_uint armed_classes;
/* Owners a stop leaves running (1 << owner): a resident stop keeps USB0, which carries the command's reply and, in halt,
 * the host's next command (os_stop_request). Set by the supervisor before its first pass; never requested or stepped,
 * and counted as drained. */
static atomic_uint excluded;
void os_quiesce_exclude(unsigned owners){atomic_store_explicit(&excluded,owners,memory_order_release);}
static int skipped(const struct os_quiesce *p)
{return (atomic_load_explicit(&excluded,memory_order_acquire)>>p->owner)&1u;}
static int resident_stop(void){return os_stop_resident&&os_stop_resident();}

int os_quiesce_register(struct os_quiesce *q)
{
    if(!q||!q->step||q->order>OS_QUIESCE_TERMINALS)return 0;
    if(atomic_flag_test_and_set_explicit(&registration,memory_order_acquire))return 0;
    int ok=!sealed&&!os_stop_requested()&&!q->registered;
    for(struct os_quiesce *p=owners;ok&&p;p=p->next)if(p->owner==q->owner)ok=0;
    if(ok){q->next=owners;owners=q;q->registered=1;}
    atomic_flag_clear_explicit(&registration,memory_order_release);
    return ok;
}
int os_quiesce_requested(const struct os_quiesce *q)
{
    return (atomic_load_explicit(&armed_classes,memory_order_acquire)&(1u<<q->order))&&
        atomic_load_explicit(&q->requested,memory_order_acquire)!=0;
}
enum os_quiesce_result os_quiesce_result(const struct os_quiesce *q)
{return (enum os_quiesce_result)atomic_load_explicit(&q->result,memory_order_acquire);}
void os_quiesce_complete(struct os_quiesce *q)
{
    unsigned expected=OS_QUIESCE_PENDING;
    (void)atomic_compare_exchange_strong_explicit(&q->result,&expected,OS_QUIESCE_DONE,memory_order_acq_rel,memory_order_acquire);
}
int os_quiesce_fault(struct os_quiesce *q,uint32_t site,uint32_t value,const void *caller)
{
    /* A resident stop holds every owner's failure for its record and goes on to its ending (apps/os/cpu-return.c), except
     * an owner it leaves running (os_quiesce_exclude), whose failure is the board's as outside a stop. */
    if(!os_cpu_return_failing()&&!os_quiesce_requested(q)&&(!resident_stop()||skipped(q)))return 0;
    unsigned none=0;
    if(atomic_compare_exchange_strong_explicit(&q->fault_state,&none,1,memory_order_acq_rel,memory_order_acquire)){
        q->site=site;q->value=value;q->caller=caller;
        atomic_store_explicit(&q->fault_state,2,memory_order_release);
    }
    atomic_store_explicit(&q->result,OS_QUIESCE_FAULT,memory_order_release);
    return 1;
}
int os_quiesce_drained_before(enum os_quiesce_order order)
{
    /* Supervisor only, after registration is sealed. */
    for(struct os_quiesce *p=owners;p;p=p->next)
        if(p->order<order&&!skipped(p)&&os_quiesce_result(p)!=OS_QUIESCE_DONE)return 0;
    return 1;
}
void os_quiesce_expire(void)
{
    if(!sealed)return;
    for(struct os_quiesce *p=owners;p;p=p->next)
        if(p->expired&&os_quiesce_result(p)==OS_QUIESCE_PENDING)SS_STACK_CALL(os_quiesce.expired, p->expired)(p);
}
void os_quiesce_note_faults(void (*note)(uint32_t,uint32_t,const void *))
{
    /* The list is immutable after the supervisor seals registration. Report
     * faults even when an earlier class still has a pending operation. */
    if(!sealed)return;
    for(struct os_quiesce *p=owners;p;p=p->next)
        if(!p->visited&&atomic_load_explicit(&p->fault_state,memory_order_acquire)==2){
            uint32_t site=(p->site&0x80000fffu)|SUNSTONE_CRUMB_FAIL_QUIESCE<<12|
                (uint32_t)p->owner<<16|((p->site>>12)&15u)<<24;
            if(note)SS_STACK_CALL(os_quiesce.note, note)(site,p->value,p->caller);
            p->visited=1;
        }
}
uint64_t os_quiesce_class_bound(enum os_quiesce_order order,uint64_t shared_us)
{
    uint64_t bound=0;
    for(struct os_quiesce *p=owners;p;p=p->next){
        if(p->order!=order||skipped(p))continue;
        const uint64_t own=p->bound_us?p->bound_us:shared_us;
        if(own>bound)bound=own;
    }
    return bound?bound:shared_us;
}
void os_quiesce_overrun(enum os_quiesce_order order,uint32_t site)
{
    if(!sealed)return;
    for(struct os_quiesce *p=owners;p;p=p->next){
        if(p->order!=order||skipped(p)||os_quiesce_result(p)!=OS_QUIESCE_PENDING)continue;
        if(p->expired)SS_STACK_CALL(os_quiesce.expired, p->expired)(p);
        if(os_quiesce_result(p)==OS_QUIESCE_PENDING)(void)os_quiesce_fault(p,site,p->owner,SUNSTONE_CRUMB_HERE());
    }
}
uint32_t os_quiesce_faulted(void)
{
    uint32_t owners_mask=0;
    for(struct os_quiesce *p=owners;p;p=p->next)
        if(os_quiesce_result(p)==OS_QUIESCE_FAULT&&p->owner<32)owners_mask|=1u<<p->owner;
    return owners_mask;
}
enum os_quiesce_result os_quiesce_step_to(void (*note)(uint32_t,uint32_t,const void *),enum os_quiesce_order ceiling,
    unsigned *at)
{
    if(at)*at=OS_QUIESCE_WORK;
    if(!os_stop_requested())return OS_QUIESCE_PENDING;
    if(atomic_flag_test_and_set_explicit(&registration,memory_order_acquire))return OS_QUIESCE_PENDING;
    sealed=1;
    atomic_flag_clear_explicit(&registration,memory_order_release);
    os_quiesce_note_faults(note);
    unsigned faults=0;
    for(unsigned order=OS_QUIESCE_WORK;order<=ceiling&&order<=OS_QUIESCE_TERMINALS;++order){
        unsigned pending=0;
        if(at)*at=order;
        /* Peers can share an owner task (the radio and the Bluetooth controller). Publish the
         * whole class before one callback can park that task. */
        for(struct os_quiesce *p=owners;p;p=p->next)
            if(p->order==order&&!skipped(p))atomic_store_explicit(&p->requested,1,memory_order_release);
        atomic_fetch_or_explicit(&armed_classes,1u<<order,memory_order_release);
        for(struct os_quiesce *p=owners;p;p=p->next){
            if(p->order!=order||skipped(p))continue;
            enum os_quiesce_result r=os_quiesce_result(p);
            if(r!=OS_QUIESCE_FAULT){
                unsigned previous=r;
                atomic_store_explicit(&p->requested,1,memory_order_release);
                r=SS_STACK_CALL(os_quiesce.step, p->step)(p);
                /* An interrupt may have published a fault during this pass. */
                if(os_quiesce_result(p)==OS_QUIESCE_FAULT&&r==OS_QUIESCE_PENDING)r=OS_QUIESCE_FAULT;
                if(r!=OS_QUIESCE_PENDING){
                    unsigned expected=previous;
                    (void)atomic_compare_exchange_strong_explicit(&p->result,&expected,r,memory_order_acq_rel,memory_order_acquire);
                }
                r=os_quiesce_result(p);
            }
            pending|=r==OS_QUIESCE_PENDING;faults|=r==OS_QUIESCE_FAULT;
        }
        os_quiesce_note_faults(note);
        if(pending)return OS_QUIESCE_PENDING;
    }
    if(at)*at=ceiling+1u;
    return faults?OS_QUIESCE_FAULT:OS_QUIESCE_DONE;
}
enum os_quiesce_result os_quiesce_step(void (*note)(uint32_t,uint32_t,const void *))
{return os_quiesce_step_to(note,OS_QUIESCE_TERMINALS,NULL);}
