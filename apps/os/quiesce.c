#include "quiesce.h"
#include "sunstone_stack_callbacks.h"
#include "a733_fault_order.h"
#include "os-services.h"

extern int os_stop_requested(void);
/* Weak: the host checks of the quiesce classes link no stop. */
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
/* Weak: the host checks of the registry link neither the services (apps/os/services.c) nor the board's note (main.c). */
extern void os_service_absent(enum os_service) __attribute__((weak));
extern void board_fail_note(uint32_t,uint32_t,const void *) __attribute__((weak));
/* Fault numbers 1 to 64 that an owner has recorded, bit n - 1 for number n. A boot's first faults are what the record
 * is for, so later numbers are not tracked: a fault numbered above 64 waits only for the first 64. */
static atomic_uint_fast64_t recorded_orders;
static void order_recorded(uint32_t order)
{if(order&&order<=64)atomic_fetch_or_explicit(&recorded_orders,UINT64_C(1)<<(order-1),memory_order_acq_rel);}
static int earlier_recorded(uint32_t order)
{
    const unsigned below=order>65?64:order-1;
    const uint64_t want=below==64?UINT64_MAX:(UINT64_C(1)<<below)-1;
    return (atomic_load_explicit(&recorded_orders,memory_order_acquire)&want)==want;
}

int os_quiesce_register(struct os_quiesce *q)
{
    if(!q||!q->step||q->order>OS_QUIESCE_PMIC)return 0;
    if(atomic_flag_test_and_set_explicit(&registration,memory_order_acquire))return 0;
    int ok=!sealed&&!os_stop_requested()&&!q->registered;
    for(struct os_quiesce *p=owners;ok&&p;p=p->next)if(p->owner==q->owner)ok=0;
    /* Published with release order: os_quiesce_note_recorded walks the list on any core before the seal. */
    if(ok){q->next=owners;q->registered=1;__atomic_store_n(&owners,q,__ATOMIC_RELEASE);}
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
/* A stop holds every owner's failure for its record and goes on to its ending (apps/os/cpu-return.c), except an owner
 * it leaves running (os_quiesce_exclude), whose failure is as outside a stop. */
int os_quiesce_stopping(const struct os_quiesce *q)
{return os_quiesce_requested(q)||(resident_stop()&&!skipped(q));}
int os_quiesce_recorded(const struct os_quiesce *q)
{return atomic_load_explicit(&q->fault_state,memory_order_acquire)==2;}
/* The first fault's record; a later one is still marked recorded, so it leaves no gap in the numbers. own_site: note
 * the site as given (the device's own note) rather than as the stop's owner (group QUIESCE). */
static void record(struct os_quiesce *q,uint32_t order,uint32_t site,uint32_t value,const void *caller,unsigned own_site)
{
    if(!order)order=a733_fault_order_next();
    order_recorded(order);
    unsigned none=0;
    if(atomic_compare_exchange_strong_explicit(&q->fault_state,&none,1,memory_order_acq_rel,memory_order_acquire)){
        q->site=site;q->value=value;q->caller=caller;q->fault_order=order;q->own_site=own_site;
        atomic_store_explicit(&q->fault_state,2,memory_order_release);
    }
}
/* Outside a stop: note what is due now. An owner that never registered is not in the list the notes walk, so its
 * own record is noted at once, out of number order. */
static void note_due(struct os_quiesce *q)
{
    if(!board_fail_note)return;
    if(!__atomic_load_n(&q->registered,__ATOMIC_ACQUIRE)&&os_quiesce_recorded(q)&&!__atomic_exchange_n(&q->visited,1u,__ATOMIC_ACQ_REL))
        board_fail_note(q->site,q->value,q->caller);
    os_quiesce_note_recorded(board_fail_note,0);
}
int os_quiesce_fault_at(struct os_quiesce *q,uint32_t order,uint32_t site,uint32_t value,const void *caller)
{
    const int stopping=os_quiesce_stopping(q);
    if(!stopping&&!q->device)return 0;
    record(q,order,site,value,caller,!stopping);
    if(stopping){atomic_store_explicit(&q->result,OS_QUIESCE_FAULT,memory_order_release);return 1;}
    /* A device fault outside a stop: the device's driver has contained it to its own block, so its service reports
     * "no device" to its callers and the OS runs on. The result stays as it was, so a later stop still steps the owner
     * (a close, the CE's wipe). */
    if(q->device!=OS_QUIESCE_DEVICE_ONLY&&os_service_absent)os_service_absent((enum os_service)(q->device-1u));
    note_due(q);
    return 2;
}
void os_quiesce_record(struct os_quiesce *q,uint32_t order,uint32_t site,uint32_t value,const void *caller)
{
    record(q,order,site,value,caller,1);
    if(!os_quiesce_stopping(q))note_due(q);
}
void os_quiesce_order_noted(uint32_t order){order_recorded(order);}
int os_quiesce_fault(struct os_quiesce *q,uint32_t site,uint32_t value,const void *caller)
{return os_quiesce_fault_at(q,0,site,value,caller);}
void os_quiesce_contained(struct os_quiesce *q){atomic_store_explicit(&q->contained,1,memory_order_release);}
/* A device fault is contained to that device (include/a733_fault_block.h), so a contained owner has finished as surely
 * as a DONE one: it stays reported, and it does not hold the later classes back. */
static int owner_finished(const struct os_quiesce *p)
{
    const enum os_quiesce_result r=os_quiesce_result(p);
    return r==OS_QUIESCE_DONE||(r==OS_QUIESCE_FAULT&&atomic_load_explicit(&p->contained,memory_order_acquire));
}
int os_quiesce_drained_before(enum os_quiesce_order order)
{
    /* Supervisor only, after registration is sealed. */
    for(struct os_quiesce *p=owners;p;p=p->next)
        if(p->order<order&&!skipped(p)&&!owner_finished(p))return 0;
    return 1;
}
void os_quiesce_expire(void)
{
    if(!sealed)return;
    for(struct os_quiesce *p=owners;p;p=p->next)
        if(p->expired&&os_quiesce_result(p)==OS_QUIESCE_PENDING)SS_STACK_CALL(os_quiesce.expired, p->expired)(p);
}
/* Lowest number first. Each fault is claimed once (visited), so the supervisor and an owner noting on another core
 * never note one twice. A device's own note, and a fault recorded outside a stop, is noted with its own site, as its owner
 * noted it before faults were ordered; a fault a stop held names the stop's owner (group QUIESCE). */
void os_quiesce_note_recorded(void (*note)(uint32_t,uint32_t,const void *),int all)
{
    for(;;){
        struct os_quiesce *first=NULL;
        for(struct os_quiesce *p=__atomic_load_n(&owners,__ATOMIC_ACQUIRE);p;p=p->next)
            if(!__atomic_load_n(&p->visited,__ATOMIC_ACQUIRE)&&atomic_load_explicit(&p->fault_state,memory_order_acquire)==2&&
               (!first||p->fault_order<first->fault_order))first=p;
        if(!first||(!all&&!earlier_recorded(first->fault_order)))return;
        if(__atomic_exchange_n(&first->visited,1u,__ATOMIC_ACQ_REL))continue;
        const uint32_t site=first->own_site?first->site:(first->site&0x80000fffu)|SUNSTONE_CRUMB_FAIL_QUIESCE<<12|
            (uint32_t)first->owner<<16|((first->site>>12)&15u)<<24;
        if(note)SS_STACK_CALL(os_quiesce.note, note)(site,first->value,first->caller);
    }
}
void os_quiesce_note_faults(void (*note)(uint32_t,uint32_t,const void *))
{
    /* The list is immutable after the supervisor seals registration. Report
     * faults even when an earlier class still has a pending operation. */
    if(!sealed)return;
    os_quiesce_note_recorded(note,1);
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
unsigned os_quiesce_overrun(enum os_quiesce_order order,uint64_t elapsed_us,uint64_t shared_us,uint32_t site)
{
    unsigned count=0;
    if(!sealed)return 0;
    for(struct os_quiesce *p=owners;p;p=p->next){
        if(p->order!=order||skipped(p)||os_quiesce_result(p)!=OS_QUIESCE_PENDING)continue;
        if(elapsed_us<(p->bound_us?p->bound_us:shared_us))continue;
        ++count;
        if(p->expired)SS_STACK_CALL(os_quiesce.expired, p->expired)(p);
        if(os_quiesce_result(p)==OS_QUIESCE_PENDING)(void)os_quiesce_fault(p,site,p->owner,SUNSTONE_CRUMB_HERE());
    }
    return count;
}
uint32_t os_quiesce_faulted(void)
{
    uint32_t owners_mask=0;
    for(struct os_quiesce *p=owners;p;p=p->next)
        if((os_quiesce_result(p)==OS_QUIESCE_FAULT||os_quiesce_recorded(p))&&p->owner<32)owners_mask|=1u<<p->owner;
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
    for(unsigned order=OS_QUIESCE_WORK;order<=ceiling&&order<=OS_QUIESCE_PMIC;++order){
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
