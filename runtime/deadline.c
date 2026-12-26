#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_deadline.h"
#include "sunstone_deadline_slot.h"
#include "sunstone_task_self.h"
#include <stdatomic.h>
#include <stdbool.h>
/* One slot for each registering task. Task handles remain valid for this image's lifetime. Each wait uses its owner's
 * slot even when the scheduler migrates the task to another CPU. The OS image's tables allocate the slots and give their
 * count (SUNSTONE_DEADLINE_IMAGE_SLOTS, sunstone_deadline.h); other builds size a static table by SUNSTONE_DEADLINE_SLOTS. */
#ifdef SUNSTONE_DEADLINE_IMAGE_SLOTS
extern struct sunstone_deadline_slot sunstone_deadline_slots[];
extern const unsigned sunstone_deadline_slot_count;
extern atomic_uint_fast64_t sunstone_deadline_published[];
#define slots sunstone_deadline_slots
#define published sunstone_deadline_published
#define DEADLINE_SLOTS sunstone_deadline_slot_count
#else
static struct sunstone_deadline_slot slots[SUNSTONE_DEADLINE_SLOTS];
static atomic_uint_fast64_t published[(SUNSTONE_DEADLINE_SLOTS+63u)/64u];
#define DEADLINE_SLOTS SUNSTONE_DEADLINE_SLOTS
#endif
/* The kernel puts a precise wait on a CPU with a local deadline timer in that CPU's deadline heap
 * (kernel/scheduler/freertos.c, ss_kernel_notify_take_until). The recorded fallback for a CPU
 * without a local deadline timer publishes its slot: bit i of
 * `published` is set while slot i waits on this path, CPU0 programs its deadline timer for the earliest published slot,
 * and sunstone_deadline_irq notifies it. CPU0 reads only the published slots, so it never reads the line of a wait that
 * its own CPU's timer ends. A published wait stays published if its task moves to another CPU; a wait in a CPU's heap
 * moves with its task (ssKernelDetachMasked). */
extern bool ss_kernel_own_deadlines(void) __attribute__((weak));
/* 0: this path does not apply; 1: a notification ended the wait; 2: the kernel timed it out at the key. */
extern int ss_kernel_notify_take_until(UBaseType_t index,uint64_t until) __attribute__((weak));
/* Host fixtures link this file with a backend of their own and no kernel wait. */
__attribute__((weak)) uint64_t sunstone_deadline_counter(uint64_t until){(void)until;return UINT64_MAX;}
static void publish_slot(const struct sunstone_deadline_slot *s,bool on)
{
    const unsigned i=(unsigned)(s-slots);const uint64_t bit=UINT64_C(1)<<(i%64u);
    if(on)atomic_fetch_or_explicit(&published[i/64u],bit,memory_order_release);
    else atomic_fetch_and_explicit(&published[i/64u],~bit,memory_order_release);
}
/* The notification index that the calling task's deadline wait uses. The default is index 0, the task's own; the OS
 * returns SS_NOTIFY_DEADLINE for a task of an application, whose index 0 is the application's (include/sunstone_notify.h). */
__attribute__((weak)) unsigned sunstone_deadline_notify_index(void){return 0;}
static atomic_uint rearm_requested;
#if configNUM_THREAD_LOCAL_STORAGE_POINTERS <= SUNSTONE_DEADLINE_TLS
#error "the deadline runtime keeps each owner's slot in task-local pointer SUNSTONE_DEADLINE_TLS"
#endif
/* A host check names a function that refuses a scan inside a critical section (checks/deadline.py). */
#ifdef SUNSTONE_DEADLINE_SCAN_CHECK
void SUNSTONE_DEADLINE_SCAN_CHECK(void);
#endif
/* Another task's slot: a scan, off every wait path and outside every critical section. */
static struct sunstone_deadline_slot *find(TaskHandle_t owner)
{
#ifdef SUNSTONE_DEADLINE_SCAN_CHECK
    SUNSTONE_DEADLINE_SCAN_CHECK();
#endif
    for(unsigned i=0;i<DEADLINE_SLOTS;++i)
        if(atomic_load_explicit(&slots[i].owner,memory_order_acquire)==owner)return &slots[i];
    return NULL;
}
/* The calling task's slot through its task-local pointer, or NULL when there is no current task, the task has not
 * registered, or the pointer names a slot that the task does not own. Only the task itself writes the pointer, once, in
 * bind (sunstone_deadline_register or sunstone_deadline_register_index), before its first wait, so one read of the current task gives both the task and its
 * pointer (include/sunstone_task_self.h). own sets *self to the calling task, or NULL when there is none. */
static struct sunstone_deadline_slot *held(TaskHandle_t self,void *local)
{
    struct sunstone_deadline_slot *s=local;
    if(!self||!s)return NULL;
    if(s<slots||s>=slots+DEADLINE_SLOTS||atomic_load_explicit(&s->owner,memory_order_relaxed)!=self)return NULL;
    return s;
}
static struct sunstone_deadline_slot *own(TaskHandle_t *self)
{
    void *local;
    *self=sunstone_task_self_local(SUNSTONE_DEADLINE_TLS,&local);
    return held(*self,local);
}
static int bind(unsigned index,bool use_default)
{
    void *local;
    TaskHandle_t owner=sunstone_task_self_local(SUNSTONE_DEADLINE_TLS,&local);
    if(!owner)return 0;
    /* Bound once. Several owners call this from one task (a service loop, then its retirement callback), so a task that
     * holds its slot gets 1 at once; a pointer at a slot it does not own is refused, and so is a second registration
     * that names another index than the first. */
    if(local){
        const struct sunstone_deadline_slot *slot=held(owner,local);
        return slot&&(use_default||slot->own_index==index);
    }
    /* The OS assigns the application tag before the task runs. Resolve it
     * once, outside the slot lock, and keep the index across migrations. */
    if(use_default)index=sunstone_deadline_notify_index();
    if(index>=configTASK_NOTIFICATION_ARRAY_ENTRIES)return 0;
    struct sunstone_deadline_slot *s=NULL;
    taskENTER_CRITICAL();
    for(unsigned i=0;i<DEADLINE_SLOTS;++i)
        if(!atomic_load_explicit(&slots[i].owner,memory_order_relaxed)){
            s=&slots[i];s->own_index=index;atomic_store_explicit(&s->owner,owner,memory_order_release);break;
        }
    taskEXIT_CRITICAL();
    if(!s)return 0;
    vTaskSetThreadLocalStoragePointer(NULL,SUNSTONE_DEADLINE_TLS,s);
    /* The setter returns nothing and stores nothing when the kernel cannot pin the task. Release the slot then, so a
     * retry does not claim another one. */
    if(pvTaskGetThreadLocalStoragePointer(NULL,SUNSTONE_DEADLINE_TLS)!=s){
        atomic_store_explicit(&s->owner,NULL,memory_order_release);
        return 0;
    }
    return 1;
}
int sunstone_deadline_register(void){return bind(0,true);}
/* The slots that hold an owner. A slot is never given back while its task lives (include/sunstone_deadline.h), so the
 * count grows with each task that registers: a long run's leak check reads it (apps/os/pools.c). */
unsigned sunstone_deadline_owners(void)
{
    unsigned owners=0;
    for(unsigned i=0;i<DEADLINE_SLOTS;++i)owners+=atomic_load_explicit(&slots[i].owner,memory_order_relaxed)!=NULL;
    return owners;
}
int sunstone_deadline_registered(void){TaskHandle_t self;return own(&self)!=NULL;}
int sunstone_deadline_register_index(unsigned index){return bind(index,false);}
/* The published slot with the earliest deadline, and that deadline in *first (0 when none is armed). */
static struct sunstone_deadline_slot *earliest(uint64_t *first)
{
    struct sunstone_deadline_slot *slot=NULL;
    *first=0;
    for(unsigned w=0;w<(DEADLINE_SLOTS+63u)/64u;++w)
        for(uint64_t bits=atomic_load_explicit(&published[w],memory_order_acquire);bits;bits&=bits-1){
            struct sunstone_deadline_slot *s=&slots[w*64u+(unsigned)__builtin_ctzll(bits)];
            uint64_t d=atomic_load_explicit(&s->deadline,memory_order_acquire);
            if(d&&(!*first||d<*first)){*first=d;slot=s;}
        }
    return slot;
}
/* The fallback publishes the slot while holding the critical section. CPU0 programs the shared compare. */
static void publish(struct sunstone_deadline_slot *s)
{
    publish_slot(s,true);
    atomic_store_explicit(&rearm_requested,1,memory_order_release);
    /* Publish before the SGI. A concurrent CPU0 scan may write an older
     * compare, but this pending SGI then observes the newly published slot. */
    sunstone_deadline_kick();
}
void sunstone_deadline_rearm(void)
{
    uint64_t first;
    if(atomic_exchange_explicit(&rearm_requested,0,memory_order_acquire)){
        (void)earliest(&first);
        sunstone_deadline_program(first);
    }
}
static int precise_take(unsigned index,uint64_t key)
{
    return ss_kernel_notify_take_until&&key!=UINT64_MAX?ss_kernel_notify_take_until(index,key):0;
}
static int wait_recorded(struct sunstone_deadline_slot *s,uint64_t until,unsigned index)
{
    if(!until||until==UINT64_MAX){
        taskENTER_CRITICAL();s->failed=1;taskEXIT_CRITICAL();
        return SUNSTONE_DEADLINE_ERROR;
    }
    /* The critical section lets another task read a whole record (sunstone_deadline_slot_record). Measured under full load
     * with 2,100 to 8,300 waits a second on a core, it takes 0.4 us on an A76 and 0.7 to 0.9 us on an A55: at most 0.3 % of a core. */
    taskENTER_CRITICAL();
    if(atomic_load_explicit(&s->deadline,memory_order_relaxed)){
        s->failed=1;taskEXIT_CRITICAL();return SUNSTONE_DEADLINE_ERROR;
    }
    if(s->sequence==UINT64_MAX){
        s->failed=1;taskEXIT_CRITICAL();return SUNSTONE_DEADLINE_ERROR;
    }
    const uint64_t now=sunstone_deadline_now_us();
    const uint64_t key=until>now?sunstone_deadline_counter(until):UINT64_MAX;
    if(!key){
        s->failed=1;taskEXIT_CRITICAL();return SUNSTONE_DEADLINE_ERROR;
    }
    ++s->sequence;s->last_deadline=until;s->woken_us=0;
    s->index=index;
    if(now>=until){
        /* A matured hold still creates an observation certificate. There is
         * no hardware alarm, and real progress must follow the caller's check. */
        s->woken_us=now;taskEXIT_CRITICAL();return SUNSTONE_DEADLINE_EXPIRED;
    }
    atomic_store_explicit(&s->deadline,until,memory_order_release);
    /* The fallback publishes inside the critical section that arms the slot, so it takes the shared kernel lock once.
     * The critical section keeps the task on its CPU while this decides. */
    const bool own=ss_kernel_own_deadlines&&key!=UINT64_MAX&&ss_kernel_own_deadlines();
    if(!own)publish(s);
    taskEXIT_CRITICAL();
    const int outcome=own?precise_take(index,key):0;
    /* Only this task writes its slot on the kernel's path, and the kernel decided timeout against notification on
     * the notification word, so no timer hint can follow and the end takes no global lock. A device hint given
     * after the wait returned stays for the next wait, which the public recheck rule admits. An expired wait woke when
     * the counter reached its key, the first counter value at which now_us reaches until, so it woke at until; only a
     * notified wait reads the counter. woken_us is stored before the release that disarms the slot, so a record that
     * reads the slot disarmed also reads its wake time (sunstone_deadline_slot_record). */
    if(__builtin_expect(outcome==2,1)){
        __atomic_store_n(&s->woken_us,until,__ATOMIC_RELAXED);
        atomic_store_explicit(&s->deadline,0,memory_order_release);
        return SUNSTONE_DEADLINE_EXPIRED;
    }
    if(outcome){
        __atomic_store_n(&s->woken_us,sunstone_deadline_now_us(),__ATOMIC_RELAXED);
        atomic_store_explicit(&s->deadline,0,memory_order_release);
        return SUNSTONE_DEADLINE_NOTIFIED;
    }
    /* Migration may have taken the task to a CPU without a local deadline timer. */
    if(own){taskENTER_CRITICAL();publish(s);taskEXIT_CRITICAL();}
    (void)ulTaskNotifyTakeIndexed(index,pdTRUE,portMAX_DELAY);
    taskENTER_CRITICAL();
    int expired=sunstone_deadline_now_us()>=until;
    atomic_store_explicit(&s->deadline,0,memory_order_release);
    publish_slot(s,false);
    if(!s->woken_us)s->woken_us=sunstone_deadline_now_us();
    /* The ISR notifies while holding this same recursive kernel lock. Thus
     * cancellation cannot leave a late timer hint for the next operation.
     * Device hints consumed here are safe only under the public recheck rule. */
    (void)ulTaskNotifyTakeIndexed(index,pdTRUE,0);
    taskEXIT_CRITICAL();
    return expired?SUNSTONE_DEADLINE_EXPIRED:SUNSTONE_DEADLINE_NOTIFIED;
}
int sunstone_deadline_wait_until(uint64_t until)
{
    TaskHandle_t self;
    struct sunstone_deadline_slot *s=own(&self);
    return s?wait_recorded(s,until,s->own_index):SUNSTONE_DEADLINE_ERROR;
}
/* Keep the tick loop's saved registers out of the precise wait's stack frame. */
static __attribute__((noinline)) int wait_ticks(uint64_t until,unsigned index)
{
    /* Round past the next tick boundary. Recheck a long deadline after each
     * finite wait because portMAX_DELAY is the wait-forever value. */
    const TickType_t limit=portMAX_DELAY-1u;
    for(uint64_t now=sunstone_deadline_now_us();now<until;now=sunstone_deadline_now_us()){
        const uint64_t us=until-now,seconds=us/1000000u;
        TickType_t wait=limit;
        if(seconds<=limit/configTICK_RATE_HZ){
            const uint64_t whole=seconds*configTICK_RATE_HZ;
            const uint64_t fractional=((us%1000000u)*configTICK_RATE_HZ+999999u)/1000000u+1u;
            if(fractional<=limit-whole)wait=(TickType_t)(whole+fractional);
        }
        if(ulTaskNotifyTakeIndexed(index,pdTRUE,wait))return SUNSTONE_DEADLINE_NOTIFIED;
    }
    return SUNSTONE_DEADLINE_EXPIRED;
}
int sunstone_deadline_task_wait_until(uint64_t until,unsigned index)
{
    TaskHandle_t self;
    struct sunstone_deadline_slot *s=own(&self);
    if(!self||!until||until==UINT64_MAX||index>=configTASK_NOTIFICATION_ARRAY_ENTRIES)
        return SUNSTONE_DEADLINE_ERROR;
    if(s)return wait_recorded(s,until,index);
    if(sunstone_deadline_now_us()>=until)return SUNSTONE_DEADLINE_EXPIRED;
    const uint64_t key=sunstone_deadline_counter(until);
    if(!key)return SUNSTONE_DEADLINE_ERROR;
    const int outcome=precise_take(index,key);
    if(outcome)return outcome==2?SUNSTONE_DEADLINE_EXPIRED:SUNSTONE_DEADLINE_NOTIFIED;
    return wait_ticks(until,index);
}
void sunstone_deadline_irq(void)
{
    uint64_t now=sunstone_deadline_now_us(),first;
    /* The earliest published deadline is due when any is. */
    struct sunstone_deadline_slot *due=earliest(&first);
    BaseType_t woken=pdFALSE;
    if(due&&first<=now){
        UBaseType_t mask=taskENTER_CRITICAL_FROM_ISR();
        uint64_t d=atomic_load_explicit(&due->deadline,memory_order_relaxed);
        if(d&&d<=now){
            due->woken_us=now;
            atomic_store_explicit(&due->deadline,0,memory_order_release);
            publish_slot(due,false);
            vTaskNotifyGiveIndexedFromISR(atomic_load_explicit(&due->owner,memory_order_relaxed),due->index,&woken);
        }
        taskEXIT_CRITICAL_FROM_ISR(mask);
    }
    /* One notification per IRQ bounds the added kernel critical section.
     * Further due slots keep the level-sensitive compare pending. A remote
     * arm racing this scan also sends SGI0, which will correct a stale min. */
    (void)earliest(&first);
    sunstone_deadline_program(first);
    portYIELD_FROM_ISR(woken);
}
const struct sunstone_deadline_slot *sunstone_deadline_owner_slot(void *owner)
{
    return owner?find(owner):NULL;
}
const struct sunstone_deadline_slot *sunstone_deadline_self_slot(void)
{
    TaskHandle_t self;
    return own(&self);
}
int sunstone_deadline_slot_record(const struct sunstone_deadline_slot *s,struct sunstone_deadline_record *out)
{
    if(!s||!out)return 0;
    taskENTER_CRITICAL();
    /* The end of a wait that its own CPU's timer ends takes no lock: it stores woken_us, then disarms with a release.
     * Read armed first, with an acquire, so a disarmed record carries that wait's wake time. */
    out->armed=atomic_load_explicit(&s->deadline,memory_order_acquire)!=0;
    out->sequence=s->sequence;out->deadline_us=s->last_deadline;
    out->woken_us=__atomic_load_n(&s->woken_us,__ATOMIC_RELAXED);out->failed=s->failed;
    taskEXIT_CRITICAL();return 1;
}
int sunstone_deadline_owner_record(void *owner,struct sunstone_deadline_record *out)
{
    return sunstone_deadline_slot_record(sunstone_deadline_owner_slot(owner),out);
}
void sunstone_deadline_owner_progress(void *owner)
{
    TaskHandle_t self;
    struct sunstone_deadline_slot *s=own(&self);
    if(owner!=self)return;
    taskENTER_CRITICAL();
    if(s)s->failed=0;
    taskEXIT_CRITICAL();
}
