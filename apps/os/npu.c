#include "sunstone_accel_obs.h"
#include "quiesce.h"
#include "os-task.h"
#include "os_priority_order.h"
#include "sunstone_task_capacity.h"
/* The NPU service, an optional service (OS_SERVICE_NPU). Its two tasks exist from boot and wait. The application opens it
 * with ss_npu_open and its declaration; the bootstrap task then takes the runtime's memory from the ledger, constructs the
 * runtime and starts the NPU. The board owns every power and clock provider; this consumer owns its reservation, its
 * startup row and its client slot. Nothing of the NPU is powered, clocked or mapped before the open. */
#include "os.h"
#include "a733_rt_partition.h"
#include "perf.h"
#include "npu.h"
#include "board.h"
#include "a733_mapping_check.h"
#include "aarch64_device_memory.h"
#include "umem.h"
#include "owner-memory.h"
#include "app_large.h"
#include "application.h"
#include "cpu-return.h"
#include "sunstone_crumb.h"
#include "boot.h"
#include "sunstone_npu_service.h"
#include "sunstone_npu_queue.h"
#include "npu-graph-index.h"
#include "npu_construct.h"
#include "sunstone_deadline.h"
#include <string.h>
#define ALLOW UINT64_C(1)
#define ACCEPTED UINT64_C(2)
#define STOP UINT64_C(4)
#define STACK 4096u
/* The device state of an open NPU: the runtime with its service. It comes from the ledger at the open (device_take), so
 * an image that never opens the NPU holds only the pointer.
 * The application's task reads none of it: the words its retirement wait reads (ss_finish waits on
 * os_npu_retirement_check) are the runtime's signals, which stay in the image below. */
struct os_npu_device {
    struct npu_runtime runtime;
};
/* The startup, in image memory: its domain-4 row must be registered before the power service first runs, which is at
 * boot (os_npu_start), long before the open constructs the rest. */
static struct a733_npu_startup npu_startup;
/* The bootstrap and client tasks, created at boot. */
static StaticTask_t npu_tasks[2];
static struct os_npu_application {
    struct os_npu_device *device; /* NULL until the open takes it */
    /* The runtime's interrupt, park and failure words (struct npu_service_signals), in image memory that the application's
     * tables map, so that its task reads them at EL0. The runtime's service points to them (device_take). */
    struct npu_service_signals signals;
    void *pool;
    /* The open's result when it failed before the NPU answered (the hardware is absent or the declaration does not
     * fit): nothing is retained, the service reports absent and the stop path has nothing to wait for. */
    atomic_uint absent;
    TaskHandle_t bootstrap,client;
    atomic_uint_fast64_t gate;
    atomic_uint active,closed,stopped,failed;
    /* The deadline of the transition under way: a CLOSE's local stop, or a restart and its OPEN (zero when none). The client
     * sets it, the bootstrap clears it when the stop or the restart completes; watch() fails the NPU at it. */
    atomic_uint_fast64_t transition_by;
    /* When the terminal STOP was set and by whom (os_npu_thermal), for the record of a refusal at its cutoff. */
    atomic_uint_fast64_t stop_at;
    atomic_uint stop_issuer;
    /* A restart the client asks for (os_npu_reopen) and the bootstrap's answer. */
    atomic_uint restart;
    uint64_t initial_deadline,end;
    unsigned attempted;
    atomic_uint started,opened;
    unsigned jobs;
    uint32_t window_ms; /* the reply wait window of the last call */
} npu;
SS_LINKED_TASKS(npu_boot_and_client, npu_tasks);
SS_LINKED_TASKS(npu_service, npu.device->runtime.service.worker_state);
/* The runtime and its service: EL1 code only (the NPU's own tasks and the queue's supervisor call). */
/* The owner while it constructs (include/npu_construct.h). */
TaskHandle_t npu_constructor;
#define RT (npu.device->runtime)
/* The EL1-private metadata of the runtime, the service and the queue adapter (include/npu_pool.h, struct npu_meta): memory that
 * no EL0 table maps and that the NPU's page tables do not map. It comes from kernel-owned ledger chunks, taken when a table is
 * asked for: at the open for the declaration's tables, and later for run-time links. A chunk starts with a header (the chunk
 * before it and its ledger handle). A block released last is given back to its chunk, and an empty chunk goes back to the
 * ledger. A rejected graph may have needed a chunk of its own before decoding. */
struct meta_chunk { struct meta_chunk *previous; struct umem_buf buffer; size_t used; uint64_t padding[2]; };
_Static_assert(sizeof(struct meta_chunk)==64,"a chunk's blocks start on a 64-byte line");
static struct { struct npu_meta meta; struct umem *ledger; struct meta_chunk *newest; } meta_state;
static void *meta_allocate(struct npu_meta *m,size_t bytes)
{
    (void)m;
    bytes=(bytes+63u)&~(size_t)63;
    if(!meta_state.ledger||!bytes)return NULL;
    struct meta_chunk *c=meta_state.newest;
    if(!c||c->buffer.bytes-sizeof(*c)-c->used<bytes){
        /* A new chunk: the request plus the header, in whole pages, and at least 64 KiB so that many small tables share it. */
        size_t want=(bytes+sizeof(struct meta_chunk)+4095u)&~(size_t)4095u;
        if(want<65536u)want=65536u;
        struct umem_buf b;
        struct umem_request r={.bytes=want,.align=4096,.owner=UMEM_OWNER_KERNEL,.flags=UMEM_RAW};
        if(umem_alloc(meta_state.ledger,&r,&b)!=UMEM_OK)return NULL;
        if(umem_touch(meta_state.ledger,&b)!=UMEM_OK){
            (void)umem_free(meta_state.ledger,&b);
            return NULL;
        }
        c=(struct meta_chunk *)(uintptr_t)b.base;
        c->previous=meta_state.newest;c->buffer=b;c->used=0;
        meta_state.newest=c;
    }
    void *block=(uint8_t *)c+sizeof(struct meta_chunk)+c->used;
    memset(block,0,bytes);
    c->used+=bytes;
    return block;
}
static void meta_release(struct npu_meta *m,void *block,size_t bytes)
{
    (void)m;
    bytes=(bytes+63u)&~(size_t)63;
    struct meta_chunk *c=meta_state.newest;
    if(!c||bytes>c->used||(uint8_t *)block!=(uint8_t *)c+sizeof(*c)+c->used-bytes)return;
    c->used-=bytes;
    if(!c->used){
        const struct umem_buf buffer=c->buffer;
        struct meta_chunk *const previous=c->previous;
        if(umem_free(meta_state.ledger,&buffer)==UMEM_OK)meta_state.newest=previous;
    }
}
static struct npu_meta *meta_init(struct umem *ledger)
{
    meta_state.meta.allocate=meta_allocate;
    meta_state.meta.release=meta_release;
    meta_state.ledger=ledger;meta_state.newest=NULL;
    return &meta_state.meta;
}
static atomic_uint bootstrap_ran; /* The bootstrap task has run: the service may have powered or submitted. */
/* The application's declaration, kept from the first ss_npu_open: 0 none, 1 being written, 2 complete. */
static struct ss_npu_config declared;
static atomic_uint declared_state;
static int clock_now(uint64_t *now)
{return a733_counter_clock_now(&providers.shared.counter,now);}
static int fail(void);
/* Bootstrap and mailbox wait telemetry. Only the named task writes its row. */
struct npu_service_wake_record os_npu_owner_wakes[2];
enum { RESTART_NONE, RESTART_ASKED, RESTART_DONE, RESTART_REFUSED };
/* The NPU's end: none of its own (npu.end is OS_NO_DEADLINE_US less the 10 ms the other owners keep), or the stop's
 * deadline once a stop has published one (os_stop_deadline_us, the QUEUES class's bound). Every reader of the end comes
 * here. */
static uint64_t end(void)
{
    const uint64_t stop=os_stop_deadline_us();
    return stop&&stop<npu.end?stop:npu.end;
}
static uint64_t wait_limit(void)
{
    const uint64_t gate=atomic_load_explicit(&npu.gate,memory_order_acquire),last=end();
    uint64_t limit=(gate&STOP)&&(gate>>3)<last?gate>>3:last;
    const uint64_t transition=atomic_load_explicit(&npu.transition_by,memory_order_acquire);
    return transition&&transition<limit?transition:limit;
}
static int wait_until(uint64_t until,unsigned owner,int idle)
{
    struct npu_service_wake_record *r=&os_npu_owner_wakes[owner];
    const uint64_t start=sunstone_deadline_now_us(),limit=wait_limit();
    if(until>limit)until=limit;
    if(owner==1&&!board_service_blocked_wait(OS_TASK_NPU,until,limit))return fail();
    ++r->waits;
    const int result=sunstone_deadline_wait_until(until);
    if(result==SUNSTONE_DEADLINE_ERROR)return fail();
    if(result==SUNSTONE_DEADLINE_EXPIRED)++r->deadlines;else ++r->events;
    if(idle){
        r->idle_us+=sunstone_deadline_now_us()-start;
        if(result==SUNSTONE_DEADLINE_EXPIRED)++r->idle_deadlines;else ++r->idle_events;
    }
    return 1;
}
int os_npu_wait(void)
{return wait_until(wait_limit(),1,1);}
/* Weak: the NPU's host checks link no application. */
extern int os_application_stopped(void) __attribute__((weak)),os_application_finished(void) __attribute__((weak));
static enum os_quiesce_result npu_quiesce_step(struct os_quiesce *q)
{
    if(os_npu_retirement_check())return OS_QUIESCE_DONE;
    /* The stop's application step has parked the application (os_application_stopped), so it closes nothing; the OS
     * owns its queue. The step asks the NPU's own terminal STOP, the one a CRITICAL reading asks (os_npu_thermal): the
     * worker lets an admitted job finish if it ends a cancel interval before the cutoff and otherwise cancels it in
     * hardware (npu_service.c runtime_thermal_stop, a733_npu_cancel), and the client, the queue's sole owner, then
     * fails and closes the application's queue and stops the NPU (npu-client.c). No queue is closed under an
     * outstanding completion, which is why a cooperating application used to close its producer itself. The cutoff is
     * the stop's own QUEUES deadline (end, os_stop_deadline_us). A finished application closed it in ss_finish. */
    uint64_t now;
    if(os_application_stopped&&os_application_stopped()&&!os_application_finished()&&clock_now(&now))os_npu_thermal(0,1,0,now,OS_NPU_STOP_QUEUES);
    /* A failed client can already be parked with its buffers retained.
     * Still signal STOP above, but never wait for this owner to close. */
    if(atomic_load_explicit(&npu.failed,memory_order_acquire))return OS_QUIESCE_FAULT;
    return os_quiesce_result(q);
}
/* The longest a transition of the NPU (its start, close or STOP) may take before the NPU refuses it itself (capped). */
#define NPU_TRANSITION_US 5000000u
/* The stop's bound leaves that refusal, which names what was missed, 100 ms (chosen) to be recorded first. */
static struct os_quiesce npu_quiesce={.owner=OS_QUIESCE_NPU,.bound_us=NPU_TRANSITION_US+100000u,
    .order=OS_QUIESCE_QUEUES,.step=npu_quiesce_step,.device=OS_QUIESCE_DEVICE(OS_SERVICE_NPU)};
int os_npu_quiesce_fault(uint32_t site,uint32_t value,const void *caller)
{
    const int held=os_quiesce_fault_at(&npu_quiesce,npu_startup.fault_order,site,value,caller);
    /* Both the resident client and synchronous requests publish failure
     * after recording its cause. Neither path proves DMA has stopped. */
    atomic_store_explicit(&npu.failed,1,memory_order_release);
    /* A mask the interrupt controller never confirmed ends the boot, even outside a stop, as the GPU's unmaskable
     * interrupt does (os_gpu_queue_irq). Retaining the NPU does not contain it: the GIC is shared by every core and
     * device, so a source it still delivers takes the core it is routed to, and a distributor that does not answer
     * a mask is not the NPU's to hold. In a stop (held is 1) the stop holds the fault, as for the GPU. */
    if(held!=1 && atomic_load_explicit(&npu.signals.irq_mask_lost,memory_order_acquire))board_fail_at(site,value,caller);
    return held;
}
struct os_npu_failure os_npu_first_failure;
struct os_npu_fault_info os_npu_last_fault;
#ifdef SUNSTONE_NPU_FAULT_HOOK
/* NEGATIVE-TEST IMAGES ONLY ("NPU MMU exceptions" in docs/reference-backsolve-npu.md). A DRAM buffer that this image
 * owns, that the NPU page tables do not map, and that holds a known pattern. The test hook in nbg_assembly.c aims one
 * descriptor pointer 64 KiB into it, so an NPU access that bypasses the MMU reads the pattern or changes the buffer.
 * The failure record's caller word carries the CRC-32 of the whole buffer at that moment. The pattern word i is
 * i * 0x9e3779b1 xor 0xc0ffee11. */
#define CANARY_BYTES (1u<<20)
unsigned char sunstone_npu_canary[CANARY_BYTES] __attribute__((aligned(4096)));
static uint32_t crc32_of(const unsigned char *p,size_t n)
{
    uint32_t crc=UINT32_MAX;
    while(n--){crc^=*p++;for(unsigned i=0;i<8;++i)crc=crc>>1^(UINT32_C(0xedb88320)&(0u-(crc&1u)));}
    return ~crc;
}
static void canary_prepare(void)
{
    for(uint32_t i=0;i<CANARY_BYTES/4;++i){
        const uint32_t v=i*UINT32_C(0x9e3779b1)^UINT32_C(0xc0ffee11);
        memcpy(sunstone_npu_canary+4*(size_t)i,&v,4);
    }
    (void)aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE,(uintptr_t)sunstone_npu_canary,CANARY_BYTES);
}
static uint32_t canary_crc(void)
{
    (void)aarch64_device_cache(AARCH64_CACHE_INVALIDATE,(uintptr_t)sunstone_npu_canary,CANARY_BYTES);
    return crc32_of(sunstone_npu_canary,CANARY_BYTES);
}
#define RECORD_WHERE() ((const void *)(uintptr_t)canary_crc())
/* The test case of the next LOAD (read by the assembler, drivers/npu/nbg_assembly.c): a descriptor pointer slot
 * (1 first input, 2 output; negative for none) and a device address (0: 64 KiB into the canary). An image that lists
 * its cases fixes one for each catalogue entry; the host checks set the pair themselves. */
int sunstone_npu_hook_slot=-1;
uint32_t sunstone_npu_hook_address;
#ifdef SUNSTONE_NPU_CASE_SLOTS
static const int case_slots[]={SUNSTONE_NPU_CASE_SLOTS};
static const uint32_t case_addresses[]={SUNSTONE_NPU_CASE_ADDRESSES};
#endif
#else
#define RECORD_WHERE() SUNSTONE_CRUMB_HERE()
#endif
struct watch_failure {
    uint32_t line;
    uint64_t expected,observed,now,end,gate;
    const void *where;
};
static int fail_at(uint32_t line,enum npu_service_operation op,unsigned model,uint64_t ticket,
                   const struct npu_service_reply *reply,uint64_t expected,uint64_t observed,const void *where,
                   const struct watch_failure *watch)
{
    const uint32_t site=SUNSTONE_CRUMB_FAIL_NPU<<12|(line&0xfffu)|SUNSTONE_CRUMB_NPU_REQUEST|
        ((uint32_t)op&7u)<<24|((uint32_t)ticket&255u)<<16;
    /* First-note ownership belongs to the existing board latch. In particular,
     * a native register or startup failure must survive this caller's refusal. A stop holds the fault (1); outside one
     * it is the NPU's "no device" (2), recorded in fault order, and the board runs on. */
    const int returning_fault=os_npu_quiesce_fault(site,(uint32_t)observed,where);
    if(!returning_fault)board_fail_note(site,(uint32_t)observed,where);
    unsigned empty=0;
    if(atomic_compare_exchange_strong_explicit(&os_npu_first_failure.ready,&empty,1,
            memory_order_acq_rel,memory_order_acquire)) {
        struct os_npu_failure *f=&os_npu_first_failure;
        f->site=site;f->operation=op;f->model=model;f->ticket=ticket;
        f->expected=expected;f->observed=observed;f->caller=(uintptr_t)where;
        f->reply_valid=reply!=NULL;if(reply)f->reply=*reply;
        if(watch){f->watch_valid=1;f->now=watch->now;f->end=watch->end;f->gate=watch->gate;}
        /* Retirement can report a late failure from EL0. Only the published
         * signals are mapped there, never the runtime's slot table. */
        f->runtime_failed=atomic_load_explicit(&npu.signals.runtime_failed,memory_order_acquire);
        f->irq_pending=atomic_load_explicit(&npu.signals.irq_pending,memory_order_acquire);
        f->irq_stopped=atomic_load_explicit(&npu.signals.irq_stopped,memory_order_acquire);
        atomic_store_explicit(&f->ready,2,memory_order_release);
    }
    if(!returning_fault)board_fail_at(site,(uint32_t)observed,where);return -1;
}
#define FAIL_REQUEST(op,model,ticket,reply,expected,observed) \
    fail_at(__LINE__,(op),(model),(ticket),(reply),(uint64_t)(expected),(uint64_t)(observed),SUNSTONE_CRUMB_HERE(),NULL)
static int fail_watch(enum npu_service_operation op,unsigned model,uint64_t ticket,
                      const struct npu_service_reply *reply,const struct watch_failure *watch)
{return fail_at(watch->line,op,model,ticket,reply,watch->expected,watch->observed,watch->where,watch);}
static void sdk_notify(void *unused)
{(void)unused;if(npu.client)xTaskNotifyGive(npu.client);}
void os_npu_queue_notify(void){sdk_notify(NULL);}
static int fail(void)
{sdk_notify(NULL);return FAIL_REQUEST(NPU_SERVICE_STATUS,UINT32_MAX,0,NULL,0,npu.device?RT.native.failed:0);}
static void fatal(void *v)
{
    (void)v;(void)fail();
    /* The native adapter traps if this callback returns. Its caller is a task of the NPU service; it stays parked with
     * its resources retained, and the OS runs on without the NPU, in a stop and outside one. */
    for(;;)vTaskSuspend(NULL);
}
static int live(void)
{return npu.started&&board_live(NULL)&&!atomic_load_explicit(&npu.failed,memory_order_acquire);}
static uint64_t capped(uint64_t now)
{const uint64_t last=end();return now>last||last-now<NPU_TRANSITION_US?last:now+NPU_TRANSITION_US;}
void os_npu_thermal(int allow,int stop,uint64_t until,uint64_t now,enum os_npu_stop_issuer issuer)
{
    if(!npu.started)return;
    uint64_t old=atomic_load_explicit(&npu.gate,memory_order_acquire),next;
    do {
        if(old&STOP)return;
        uint64_t end=stop?capped(now):until;
        if(end>UINT64_MAX>>3)return;
        next=(end<<3)|(old&ACCEPTED)|(stop?STOP:allow?ALLOW:0);
    } while(!atomic_compare_exchange_weak_explicit(&npu.gate,&old,next,memory_order_acq_rel,memory_order_acquire));
    if(!((old^next)&(STOP|ALLOW)))return;
    if(stop){atomic_store_explicit(&npu.stop_at,now,memory_order_relaxed);
        atomic_store_explicit(&npu.stop_issuer,issuer,memory_order_release);}
    /* Fresh readings update admission time. Policy changes wake the owners.
     * A terminal STOP also wakes the worker to drain an outstanding job. */
    if(stop&&npu.device)npu_service_runtime_stop(&RT.service,next>>3);
    if(npu.client)xTaskNotifyGive(npu.client);
    if(npu.bootstrap)xTaskNotifyGive(npu.bootstrap);
}
/* Same packed publication/claim ordering as the NPU board client: no mixed
 * generation timestamp, STOP survives completion and a preempted claim must
 * recheck time before issuing work. */
static void complete(void){atomic_fetch_and_explicit(&npu.gate,~ACCEPTED,memory_order_release);}
/* An open direct queue already holds ACCEPTED across its lifetime. Its
 * dispatches check the same deadline without taking a second claim. */
static int admit(int held)
{
    uint64_t word=atomic_load_explicit(&npu.gate,memory_order_acquire),now;
    for(unsigned i=0;i<8;++i) {
        if(!(word&ALLOW))return 0;
        if((word&7)!=(held?ALLOW|ACCEPTED:ALLOW)||!clock_now(&now))return -1;
        if(now<word>>3){
            if(held)return 1;
            if(!atomic_compare_exchange_weak_explicit(&npu.gate,&word,word|ACCEPTED,
                memory_order_acq_rel,memory_order_acquire))continue;
            if(!clock_now(&now)){complete();return -1;}
            if(now<word>>3)return 1;
            complete();
        }
        /* Retire only the expired publication. A subsequent ALLOW wakes
         * both waiters. A concurrent refresh or STOP wins and is rechecked. */
        if(atomic_compare_exchange_strong_explicit(&npu.gate,&word,word&~ALLOW,
            memory_order_acq_rel,memory_order_acquire))return 0;
    }
    return -1;
}
static int claim(void){return admit(0)==1;}
/* The refusal at the STOP's cutoff: its value names the STOP's issuer, its cutoff and the refusal in ms after the
 * STOP (SUNSTONE_CRUMB_NPU_STOP_CUTOFF). */
static uint32_t stop_cutoff_value(uint64_t now,uint64_t cutoff)
{
    const unsigned issuer=atomic_load_explicit(&npu.stop_issuer,memory_order_acquire);
    const uint64_t at=atomic_load_explicit(&npu.stop_at,memory_order_relaxed);
    const uint64_t granted=cutoff>at?(cutoff-at)/1000:0,after=now>at?(now-at)/1000:0;
    return (uint32_t)(issuer&15)<<28|(uint32_t)(granted<16383?granted:16383)<<14|(uint32_t)(after<16383?after:16383);
}
#define WATCH_REFUSE_AT(site,want,got) do { \
    *why=(struct watch_failure){.line=(site),.expected=(uint64_t)(want),.observed=(uint64_t)(got), \
        .now=sampled,.end=end(),.gate=gate_sampled?word:atomic_load_explicit(&npu.gate,memory_order_acquire), \
        .where=SUNSTONE_CRUMB_HERE()};return 0; \
} while(0)
#define WATCH_REFUSE(want,got) WATCH_REFUSE_AT(__LINE__,want,got)
static int watch(uint64_t *now,struct watch_failure *why)
{
    uint64_t sampled=0,word=0;unsigned gate_sampled=0;
    if(!npu.started)WATCH_REFUSE(1,0);
    const unsigned failed=atomic_load_explicit(&npu.failed,memory_order_acquire);
    if(failed)WATCH_REFUSE(0,failed);
    if(!board_live(NULL))WATCH_REFUSE(1,0);
    if(!clock_now(now))WATCH_REFUSE(1,0);
    sampled=*now;
    if(*now>=end())WATCH_REFUSE(end(),*now);
    word=atomic_load_explicit(&npu.gate,memory_order_acquire);gate_sampled=1;
    const uint64_t until=word>>3;
    if(!(word&STOP)&&*now>=until&&*now-until>=4000000) {
        os_npu_thermal(0,1,0,*now,OS_NPU_STOP_STALE);
        word=atomic_load_explicit(&npu.gate,memory_order_acquire);
    }
    if((word&STOP)&&*now>=word>>3)WATCH_REFUSE_AT(SUNSTONE_CRUMB_NPU_STOP_CUTOFF,word>>3,stop_cutoff_value(*now,word>>3));
    const uint64_t transition=atomic_load_explicit(&npu.transition_by,memory_order_acquire);
    if(transition&&*now>=transition)WATCH_REFUSE(transition,*now);
    return 1;
}
#undef WATCH_REFUSE
#undef WATCH_REFUSE_AT
static int progress(uint64_t *now)
{
    struct watch_failure why;
    if(!watch(now,&why))return fail_watch(NPU_SERVICE_STATUS,UINT32_MAX,0,NULL,&why);
    BOARD_PROGRESS(OS_TASK_NPU);return 1;
}
int os_npu_progress(void)
{uint64_t now;return progress(&now);}
int os_npu_stopping(void)
{return !live()||(atomic_load_explicit(&npu.gate,memory_order_acquire)&STOP)!=0;}
unsigned os_npu_stopped(void)
{
    /* A late IRQ or worker fault revokes the stopped proof even after the
     * finite client has published its immutable report and suspended. */
    return atomic_load_explicit(&npu.stopped,memory_order_acquire)&&
        !atomic_load_explicit(&npu.failed,memory_order_acquire)&&
        !atomic_load_explicit(&npu.signals.runtime_failed,memory_order_acquire)&&
        !atomic_load_explicit(&npu.signals.irq_pending,memory_order_acquire)&&
        (!atomic_load_explicit(&npu.active,memory_order_acquire)||
         (atomic_load_explicit(&npu.signals.irq_stopped,memory_order_acquire)&&
          atomic_load_explicit(&npu.signals.runtime_parked,memory_order_acquire)));
}
static int retirement_fault(void)
{
    if(atomic_load_explicit(&npu.failed,memory_order_acquire))return 1;
    if(atomic_load_explicit(&npu.closed,memory_order_acquire)||
       atomic_load_explicit(&npu.stopped,memory_order_acquire)){
        unsigned late=atomic_load_explicit(&npu.signals.irq_pending,memory_order_acquire);
        if(atomic_load_explicit(&npu.signals.runtime_failed,memory_order_acquire))late|=1u<<8;
        if(atomic_load_explicit(&npu.active,memory_order_acquire)&&
           !atomic_load_explicit(&npu.signals.irq_stopped,memory_order_acquire))late|=1u<<9;
        if(late){(void)FAIL_REQUEST(NPU_SERVICE_CLOSE,UINT32_MAX,0,NULL,0,late);return 1;}
    }
    return 0;
}
unsigned os_npu_retirement_state(void)
{
    unsigned s=OS_NPU_STATE_LINKED;
    if(!atomic_load_explicit(&os_npu_published_report.finished,memory_order_acquire))s|=OS_NPU_STATE_NOT_PUBLISHED;
    else {
        if(!os_npu_published_report.stopped)s|=OS_NPU_STATE_NOT_STOPPED_REPORT;
        if(os_npu_published_report.retained)s|=OS_NPU_STATE_REPORT_RETAINED;
    }
    if(!os_npu_stopped())s|=OS_NPU_STATE_NOT_STOPPED;
    if(atomic_load_explicit(&npu.closed,memory_order_acquire))s|=OS_NPU_STATE_CLOSED;
    if(atomic_load_explicit(&npu.stopped,memory_order_acquire))s|=OS_NPU_STATE_STOPPED_FLAG;
    if(atomic_load_explicit(&npu.active,memory_order_acquire))s|=OS_NPU_STATE_ACTIVE;
    if(npu.started)s|=OS_NPU_STATE_STARTED;
    if(npu.opened)s|=OS_NPU_STATE_OPENED;
    if(atomic_load_explicit(&npu.failed,memory_order_acquire))s|=OS_NPU_STATE_FAILED;
    if(atomic_load_explicit(&npu.signals.runtime_failed,memory_order_acquire))s|=OS_NPU_STATE_RUNTIME_FAILED;
    if(atomic_load_explicit(&npu.signals.irq_pending,memory_order_acquire))s|=OS_NPU_STATE_IRQ_PENDING;
    if(atomic_load_explicit(&npu.signals.irq_stopped,memory_order_acquire))s|=OS_NPU_STATE_IRQ_STOPPED;
    if(atomic_load_explicit(&npu.signals.runtime_parked,memory_order_acquire))s|=OS_NPU_STATE_PARKED;
    return s;
}
/* An NPU that was never opened, or whose open failed before anything was powered, has nothing to retire. */
int os_npu_retirement_check(void)
{
    return !os_service_started(OS_SERVICE_NPU)||atomic_load_explicit(&npu.absent,memory_order_acquire)||
        (!retirement_fault()&&os_npu_complete());
}
/* Performance modes: the request number and rate in one word, the answer
 * number and result in another; the bootstrap serves requests only after the
 * local stop. */
static atomic_uint perf_request,perf_answer,perf_ready;
static uint64_t perf_deadline; /* Single thermal producer; request owns it until answer. */
int os_npu_perf_ready(void)
{return atomic_load_explicit(&perf_ready,memory_order_acquire) && !atomic_load_explicit(&npu.failed,memory_order_acquire);}
int os_npu_perf_stopped(void){return os_npu_perf_ready() && os_npu_stopped();}
int os_npu_perf_retune(unsigned mhz,unsigned sequence,uint64_t deadline)
{
    uint64_t now;
    if(!npu.bootstrap || !live() || !os_npu_perf_stopped() || (mhz!=492 && mhz!=852) ||
       !sequence || sequence>0xffff || atomic_load_explicit(&perf_request,memory_order_acquire) ||
       !clock_now(&now) || now>=deadline)return 0;
    perf_deadline=deadline;
    os_owner_priority_check(OS_PRIORITY_NPU_BOOT);
    atomic_store_explicit(&perf_request,sequence<<16|mhz,memory_order_release);
    xTaskNotifyGive(npu.bootstrap);return 1;
}
unsigned os_npu_perf_answer(unsigned sequence)
{
    const unsigned a=atomic_load_explicit(&perf_answer,memory_order_acquire);
    return a>>2==sequence ? (a&3) : 0;
}
/* Bootstrap task: answer a posted retune. The modes check that the NPU is stopped before they post, and a restart can begin
 * after that check; the NPU then runs, and the request is refused. */
static int answer_retune(void)
{
    const unsigned request=os_perf_enabled()?atomic_load_explicit(&perf_request,memory_order_acquire):0;
    if(!request)return 0;
    uint64_t now;
    const int r=!live()||!os_npu_perf_ready()||!clock_now(&now) ? -1 : !os_npu_stopped()||now>=perf_deadline ? 0 :
        a733_npu_startup_retune_until(&npu_startup,request&0xffff,perf_deadline);
    atomic_store_explicit(&perf_answer,(request>>16)<<2|(r==1 ? 1u : r==0 ? 2u : 3u),memory_order_release);
    atomic_store_explicit(&perf_request,0,memory_order_release);
    if(r<0){(void)FAIL_REQUEST(NPU_SERVICE_STATUS,UINT32_MAX,0,NULL,1,r);vTaskSuspend(NULL);}
    return 1;
}
/* Bootstrap task after the local stop: serve the retune requests of the performance modes, and return when the client asks
 * for a restart. */
static void stopped_wait(void)
{
    for(;;) {
        if(answer_retune())continue;
        if(atomic_load_explicit(&npu.restart,memory_order_acquire)==RESTART_ASKED)return;
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    }
}
static int caller(void)
{return live()&&npu.client&&xTaskGetSchedulerState()==taskSCHEDULER_RUNNING&&xTaskGetCurrentTaskHandle()==npu.client;}
/* A waiter for NPU work gives up this long before the service's end (npu.end, a stop's deadline or a transition), so
 * its failure, which names the blocked worker's stage and marks, is recorded before the owner's own refusal at the end.
 * A service without an end (the OS sets none of its own) leaves the wait unbounded. One second, the margin the application's
 * retirement wait kept before the supervisor's refusal. */
#define NPU_WAITER_MARGIN_US 1000000u
static uint64_t waiter_limit(uint64_t end){return end>NPU_WAITER_MARGIN_US?end-NPU_WAITER_MARGIN_US:0;}
/* A stalled or mismatched reply retains the outstanding runtime ticket;
 * wrappers never retry a submission or free its windows. */
static int call(enum npu_service_operation op,unsigned model,uint64_t timeout)
{
    uint64_t now=0,ticket=0;
    struct npu_service_reply reply={0};
    struct watch_failure why;
    if(!watch(&now,&why))return fail_watch(op,model,0,NULL,&why);
    BOARD_PROGRESS(OS_TASK_NPU);
    uint64_t end=wait_limit(),submit_until=0;
    if(op==NPU_SERVICE_SUBMIT){
        end=waiter_limit(end);
        /* An MMU exception may need the vendor cancel handshake followed by
         * the same bootstrap timeout used for OPEN. Leave that time before
         * the service's end. */
        const uint64_t recovery=RT.service.runtime->open_timeout_us+A733_NPU_RECOVERY_CANCEL_US;
        if(end<=now||end-now<=recovery)return 0;
        submit_until=end-recovery;
        if(timeout>submit_until-now)timeout=submit_until-now;
        if(timeout>INT64_MAX)timeout=INT64_MAX;
        RT.service.runtime->marks=0;
    } else {
        if(end<=now)return FAIL_REQUEST(op,model,0,NULL,end,now);
#ifdef SUNSTONE_NPU_FAULT_HOOK
        const uint64_t window=8000000; /* wait for the controller verdict in fault images */
#else
        const uint64_t window=2000000;
#endif
        if(end-now>window)end=now+window;
    }
    npu.window_ms=(uint32_t)((end-now)/1000);
    const int sent=submit_until?npu_runtime_submit_until(&RT,0,timeout,submit_until,0,&ticket):
        npu_runtime_send(&RT,0,op,model,timeout,0,&ticket);
    if(!sent)
        return FAIL_REQUEST(op,model,0,NULL,1,atomic_load_explicit(&RT.slot[0].state,memory_order_acquire));
    if(RT.service.runtime)RT.service.runtime->marks|=NPU_MARK_COLLECT;
    int collected;
    while(!(collected=npu_runtime_collect(&RT,0,ticket,&reply,0))){
        /* Recheck the authoritative reply before testing expiry. The service
         * publishes the queue entry before notifying this task. */
        if(!clock_now(&now)||now>=end||now>=wait_limit()||wait_until(end,1,0)!=1)break;
    }
    if(!collected) {
#ifdef SUNSTONE_NPU_FAULT_HOOK
        /* No reply in time. The record keeps the progress marks (high half of the value, the worker's steps from the
         * MMU capture to the reply and the client's wait) and the wait window in ms (low half, capped), the capture
         * stage (low nibble of the ticket byte) and the controller fault code (high nibble). The controller fields are
         * read from another core, for this image only. */
        const struct a733_npu_controller *c=&RT.service.controller;
        const uint32_t marks=RT.service.runtime?RT.service.runtime->marks:0;
        return fail_at(__LINE__,op,model,(c->mmu_stage&15u)|((unsigned)c->fault&15u)<<4,NULL,1,
                       (uint64_t)(marks&0xffffu)<<16|(npu.window_ms>0xffffu?0xffffu:npu.window_ms),RECORD_WHERE(),NULL);
#endif
        return FAIL_REQUEST(op,model,ticket,NULL,1,atomic_load_explicit(&RT.slot[0].state,memory_order_acquire));
    }
    if(RT.service.runtime)RT.service.runtime->marks|=NPU_MARK_WOKE;
    if(reply.ticket!=ticket)return FAIL_REQUEST(op,model,ticket,&reply,ticket,reply.ticket);
    if(op==NPU_SERVICE_SUBMIT&&reply.fault==A733_NPU_NO_FAULT&&
        ((reply.result==NPU_SERVICE_EXPIRED&&reply.state==A733_NPU_READY)||
         (reply.result==NPU_SERVICE_CANCELED&&reply.state==A733_NPU_DRAINED)))return 0;
    if(reply.result==NPU_SERVICE_JOB_FAULT&&reply.fault==A733_NPU_MMU&&op==NPU_SERVICE_SUBMIT) {
        /* An NPU MMU exception failed this job; the service recovers the NPU and the work goes on. The fault is
         * published for the application (os_npu_last_fault) and the call returns 2. */
        if(RT.service.runtime)RT.service.runtime->marks|=NPU_MARK_READ;
        os_npu_last_fault.mmu_status=reply.mmu_status;os_npu_last_fault.mmu_address=reply.mmu_address;
        os_npu_last_fault.marks=RT.service.runtime?RT.service.runtime->marks:0;
        os_npu_last_fault.window_ms=npu.window_ms;
#ifdef SUNSTONE_NPU_FAULT_HOOK
        os_npu_last_fault.canary_crc=canary_crc();
#endif
        return 2;
    }
    if(reply.result!=NPU_SERVICE_OK)return FAIL_REQUEST(op,model,ticket,&reply,NPU_SERVICE_OK,reply.result);
    if(reply.fault!=A733_NPU_NO_FAULT)return FAIL_REQUEST(op,model,ticket,&reply,A733_NPU_NO_FAULT,reply.fault);
    /* The runtime service answers OPEN as soon as the controller bootstrap
     * starts (BOOTING) or, when it has already completed, READY. The next
     * LOAD is held until its own completion, so BOOTING is not final. The
     * runtime accepts no WAIT (npu_runtime_send), unlike the finite client. */
    const enum a733_npu_state expected=op==NPU_SERVICE_CLOSE?A733_NPU_CLOSED:
        op==NPU_SERVICE_SUBMIT?A733_NPU_DONE:A733_NPU_READY;
    if(reply.state!=expected&&!(op==NPU_SERVICE_OPEN&&reply.state==A733_NPU_BOOTING))return FAIL_REQUEST(op,model,ticket,&reply,expected,reply.state);
    if(!watch(&now,&why))return fail_watch(op,model,ticket,&reply,&why);
    return 1;
}
int ss_npu_service_ready(void){return os_service_running(OS_SERVICE_NPU);}
int os_npu_open(void)
{
    if(!caller()||npu.opened)return 0;
    if(!atomic_load_explicit(&npu.active,memory_order_acquire))return 0;
#ifdef SUNSTONE_NPU_FAULT_HOOK
    canary_prepare();
#endif
    if(call(NPU_SERVICE_OPEN,0,1000000)!=1)return -1;
    npu.opened=1;
    if(atomic_load(&npu.restart)==RESTART_NONE){
        /* The client can serve requests only after its first OPEN reply.
         * A synchronous restart keeps the original mailbox and catalogue. */
        if(os_npu_stopping())os_service_absent(OS_SERVICE_NPU);
        else {
            if(!os_npu_sdk_bind(&RT)||(os_npu_queued()&&!os_npu_queue_sdk_bind()))return -1;
            os_service_ready(OS_SERVICE_NPU);
        }
    }
    return 1;
}
/* What taking the application's graphs cost, for the runner to copy out of image RAM: the number of graphs, the bytes copied,
 * and the microseconds in the copy, the container decode and the layout, summed over the graphs. Graphs copied out of the
 * open's graph pack are timed there (the copy, then the runtime's prepare, whose layout includes each graph's
 * decode: decode_us is zero for them); graphs registered later add the runtime's own counters (npu_runtime_counters).
 * The EL0 queue's close adds its idle clock gate's count of gates and ungates and the longest ungate in microseconds, from the
 * doorbell's request to the quiet interrupt check (docs/designs/npu-idle-power-owner.md). */
struct os_npu_register_record{
    uint64_t graphs,bytes,copy_us,decode_us,layout_us,idle_gates,idle_resumes,idle_resume_max_us;
    struct npu_service_wake_record wakes[3]; /* worker, bootstrap, mailbox */
    uint64_t starts,stops; /* the NPU's starts (the first and each restart) and completed local stops */
};
struct os_npu_register_record os_npu_register_record;
static struct os_npu_register_record sealed_record;
/* The NPU's starts and completed local stops since boot: the bootstrap counts them, the record carries them. */
static uint64_t starts,stops;
void os_npu_idle_record(uint64_t gates,uint64_t resumes,uint64_t max_us)
{
    os_npu_register_record.idle_gates=gates;os_npu_register_record.idle_resumes=resumes;
    os_npu_register_record.idle_resume_max_us=max_us;
}
void os_npu_publish_wakes(void)
{
    /* The service is parked and the mailbox owns no device work. The final
     * bootstrap notification precedes the client's immutable stop report. */
    os_npu_register_record.wakes[0]=npu_service_wakes;
    os_npu_register_record.wakes[1]=os_npu_owner_wakes[0];
    os_npu_register_record.wakes[2]=os_npu_owner_wakes[1];
}
/* Where the open's construction time went, for the runner to copy out of image RAM (apps/os/cpu-return-host.py decodes it as npu_prepare):
 * microseconds of the reservation, the runtime's prepare by part (npu_runtime_prepare_parts), what follows prepare, and the
 * whole; then the core's cycles and the generic counter's ticks over the whole, so the clock the work ran at is measured, and
 * the core's SCTLR_EL1 and MIDR_EL1 (the data cache state and the core). */
struct os_npu_prepare_record{uint64_t graphs,bytes,copy_us,reserve_us,decode_us,layout_us,carve_us,place_us,fill_us,native_us,
    finish_us,total_us,cycles,ticks,sctlr_el1,midr_el1;};
struct os_npu_prepare_record os_npu_prepare_record;
static uint64_t prepare_clock(void *unused){(void)unused;uint64_t t;return clock_now(&t)?t:0;}
#if defined(__aarch64__)
/* The PMU cycle counter, enabled for EL1 (the counter is per core): 0 when it cannot be had. */
static uint64_t cycles_now(void)
{
    uint64_t v;
    __asm__ volatile("mrs %0, pmccntr_el0":"=r"(v));
    return v;
}
static void cycles_enable(void)
{
    uint64_t pmcr;
    __asm__ volatile("mrs %0, pmcr_el0":"=r"(pmcr));
    pmcr=(pmcr|1u|(1u<<6))&~(2u|4u|8u);
    __asm__ volatile("msr pmccfiltr_el0, xzr\n msr pmcntenset_el0, %0\n msr pmcr_el0, %1\n isb"::"r"(UINT64_C(1)<<31),"r"(pmcr):"memory");
}
static uint64_t ticks_now(void){uint64_t v;__asm__ volatile("mrs %0, cntpct_el0":"=r"(v));return v;}
static uint64_t sctlr_now(void){uint64_t v;__asm__ volatile("mrs %0, sctlr_el1":"=r"(v));return v;}
static uint64_t midr_now(void){uint64_t v;__asm__ volatile("mrs %0, midr_el1":"=r"(v));return v;}
#else
static uint64_t cycles_now(void){return 0;}
static void cycles_enable(void){}
static uint64_t ticks_now(void){return 0;}
static uint64_t sctlr_now(void){return 0;}
static uint64_t midr_now(void){return 0;}
#endif
int os_npu_register(const void *model,size_t bytes,unsigned *entry)
{
    /* The graph is admitted by its structure and must fit the bounds the open declared (npu_runtime_register). */
    if(!(caller()&&entry&&npu_runtime_register(&RT,model,bytes,entry)))return 0;
    const struct npu_runtime_counters *c=&RT.counters;
    os_npu_register_record=(struct os_npu_register_record){.graphs=sealed_record.graphs+c->registered,
        .bytes=sealed_record.bytes+c->registered_bytes,.copy_us=sealed_record.copy_us+c->register_copy_us,
        .decode_us=sealed_record.decode_us+c->register_decode_us,.layout_us=sealed_record.layout_us+c->register_layout_us,
        .idle_gates=os_npu_register_record.idle_gates,.idle_resumes=os_npu_register_record.idle_resumes,
        .idle_resume_max_us=os_npu_register_record.idle_resume_max_us,.starts=starts,.stops=stops};
    return 1;
}
static void record_transitions(void){os_npu_register_record.starts=starts;os_npu_register_record.stops=stops;}
int os_npu_load(unsigned entry)
{
    if(!caller()||!npu.opened||entry>=atomic_load_explicit(&RT.count,memory_order_acquire)||os_npu_stopping())return 0;
#ifdef SUNSTONE_NPU_CASE_SLOTS
    if(entry<sizeof(case_slots)/sizeof(*case_slots)){sunstone_npu_hook_slot=case_slots[entry];sunstone_npu_hook_address=case_addresses[entry];}
    else sunstone_npu_hook_slot=-1;
#endif
    return call(NPU_SERVICE_LOAD,entry,0);
}
int os_npu_tensor(enum nbg_section_id section,unsigned index,struct npu_runtime_tensor *tensor)
{
    if(!caller()||!npu.opened)return 0;
    return npu_runtime_tensor(&RT,0,section,index,tensor);
}
struct npu_runtime *os_npu_queue_runtime(void)
{return caller()&&npu.opened&&os_npu_queued()?&RT:NULL;}
int os_npu_queue_begin(void)
{return caller()&&npu.opened&&os_npu_queued()?admit(0):-1;}
int os_npu_queue_dispatch(void)
{return live()?admit(1):-1;}
int os_npu_queue_load_wait(void)
{
    uint64_t now;
    if(progress(&now)!=1)return 0;
    const uint64_t cutoff=waiter_limit(wait_limit());
    return now<cutoff&&wait_until(cutoff,1,0)==1&&clock_now(&now)&&now<cutoff;
}
void os_npu_queue_end(void){complete();}
int os_npu_submit(uint64_t timeout)
{
    if(!caller()||!npu.opened||!timeout||!claim())return 0;
    int result=call(NPU_SERVICE_SUBMIT,0,timeout);
    complete();
#ifdef SUNSTONE_NPU_FAULT_HOOK
    /* The job completed although a descriptor pointer is unmapped: the access did not fault. The record (ticket byte
     * 0xee) carries the canary CRC as the value and the CRC of the first output tensor as the caller word; the tests
     * of the host and the board compare both with the pattern and with the reference output. */
    if(result==1&&sunstone_npu_hook_slot>=0){
        struct npu_runtime_tensor t;uint32_t out=0;
        if(os_npu_tensor(NBG_OUTPUT,0,&t)==1)out=crc32_of(t.data,t.bytes);
        return fail_at(__LINE__,NPU_SERVICE_SUBMIT,0,0xee,NULL,0,canary_crc(),(const void *)(uintptr_t)out,NULL);
    }
#endif
    if(result==1)++npu.jobs;return result;
}
/* CLOSE ends the work the NPU holds; the bootstrap then stops it locally (clocks gated, resets asserted). The stop must follow
 * within five seconds, or before a stop's bound. A later os_npu_reopen starts it again; a thermal STOP alone is terminal. */
int os_npu_close(void)
{
    if(!caller()||!npu.opened||atomic_load_explicit(&npu.closed,memory_order_acquire))return 0;
    uint64_t now;if(!clock_now(&now))return FAIL_REQUEST(NPU_SERVICE_CLOSE,0,0,NULL,1,0);
    atomic_store_explicit(&npu.transition_by,capped(now),memory_order_release);
    if(call(NPU_SERVICE_CLOSE,0,0)!=1)return -1;
    npu.opened=0;atomic_store_explicit(&npu.closed,1,memory_order_release);
    xTaskNotifyGive(npu.bootstrap);return 1;
}
/* Client task after a local stop. Restart requires fresh readings on all five channels.
 * The slot keeps its graphs. Return 1 for open, 0 for refusal and -1 for a recorded failure. */
int os_npu_reopen(void)
{
    if(!caller()||!RT.service.restart_irq)return 0;
    if(npu.opened)return 1;
    if(!atomic_load_explicit(&npu.closed,memory_order_acquire)||!os_npu_stopped()||os_npu_stopping())return 0;
    uint64_t now;if(!clock_now(&now))return FAIL_REQUEST(NPU_SERVICE_OPEN,0,0,NULL,1,0);
    atomic_store_explicit(&npu.transition_by,capped(now),memory_order_release);
    /* The client task, which an application may have lent a higher priority, lends it to the bootstrap until the
     * restart answers or the wait fails (include/os_priority_order.h). */
    const int lent=os_owner_lend(npu.bootstrap,OS_PRIORITY_NPU_BOOT);
    atomic_store_explicit(&npu.restart,RESTART_ASKED,memory_order_release);
    xTaskNotifyGive(npu.bootstrap);
    unsigned answer;
    while((answer=atomic_load_explicit(&npu.restart,memory_order_acquire))==RESTART_ASKED)
        if(progress(&now)!=1||os_npu_wait()!=1){os_owner_lend_end(lent);return -1;}
    os_owner_lend_end(lent);
    if(answer!=RESTART_DONE){atomic_store_explicit(&npu.transition_by,0,memory_order_release);return 0;}
    const int opened=os_npu_open();
    atomic_store_explicit(&npu.transition_by,0,memory_order_release);
    return opened;
}
/* The bootstrap's wait between two steps of a startup or a restart: 50 us, or the startup's own deadline while it waits for
 * the supply, the domain row or the settle (their publications notify this task). */
static int step_wait(enum a733_npu_platform_result r)
{
    uint64_t now;
    if(!clock_now(&now)){(void)fail();return 0;}
    uint64_t until=now+50;
    const struct a733_npu_startup *s=&npu_startup;
    if(r==A733_NPU_PLATFORM_PENDING&&(s->stage==A733_NPU_STARTUP_SETTLE||
       s->stage==A733_NPU_STARTUP_SUPPLY||s->stage==A733_NPU_STARTUP_ROW))until=s->wait_until;
    return wait_until(until,0,0)==1;
}
/* Bootstrap gives admission one second, including during passive throttling.
 * Return 1 for restart, 0 for refusal and -1 for a recorded failure. */
static int restart(void)
{
    uint64_t now;struct watch_failure why;
    if(!watch(&now,&why))return fail_watch(NPU_SERVICE_OPEN,0,0,NULL,&why);
    const uint64_t admit_by=now+1000000;
    while(!claim()) {
        if(os_npu_stopping()||now>=admit_by){
            atomic_store_explicit(&npu.restart,RESTART_REFUSED,memory_order_release);xTaskNotifyGive(npu.client);return 0;
        }
        if(wait_until(admit_by,0,1)!=1)return -1;
        if(!watch(&now,&why))return fail_watch(NPU_SERVICE_OPEN,0,0,NULL,&why);
    }
    complete();
    /* Keep elastic OS owners off core 1 while the NPU restarts and runs. */
    os_elastic_exclude_npu(1);
    /* From here the NPU is not stopped: no retune is served and the stopped proof is withdrawn before any register write. */
    atomic_store_explicit(&npu.stopped,0,memory_order_release);
    ++starts;record_transitions();
    for(;;) {
        if(!watch(&now,&why))return fail_watch(NPU_SERVICE_OPEN,0,0,NULL,&why);
        const enum a733_npu_platform_result r=npu_runtime_restart_poll(&RT);
        if(r==A733_NPU_PLATFORM_RETAINED)return FAIL_REQUEST(NPU_SERVICE_OPEN,0,0,NULL,A733_NPU_PLATFORM_READY,r);
        if(r==A733_NPU_PLATFORM_READY)break;
        if(!step_wait(r))return -1;
    }
    atomic_store_explicit(&npu.closed,0,memory_order_release);
    atomic_store_explicit(&npu.restart,RESTART_DONE,memory_order_release);
    xTaskNotifyGive(npu.client);return 1;
}
static int construct(void);
/* The open failed before the NPU answered: the service reports absent, the client parks and the board stays live. */
static void absent(void)
{
    atomic_store_explicit(&npu.absent,1,memory_order_release);
    os_service_absent(OS_SERVICE_NPU);
    if(npu.client)xTaskNotifyGive(npu.client);
    os_application_wake_main();
}
static void bootstrap(void *unused)
{
    (void)unused;unsigned begun=0;
    const int registered=sunstone_deadline_register();
    /* Nothing of the NPU is touched before the application opens it (ss_npu_open). */
    os_service_await(OS_SERVICE_NPU);
    if(!registered||!construct()){absent();vTaskSuspend(NULL);return;}
    /* Keep elastic OS owners off core 1 while the NPU is open. */
    os_elastic_exclude_npu(1);
    atomic_store_explicit(&bootstrap_ran,1,memory_order_release);
    xTaskNotifyGive(npu.client);
    for(;;) {
        uint64_t now;struct watch_failure why;
        if(!watch(&now,&why)){(void)fail_watch(NPU_SERVICE_STATUS,UINT32_MAX,0,NULL,&why);goto failed;}
        if(!begun) {
            if(now>=npu.initial_deadline)os_npu_thermal(0,1,0,now,OS_NPU_STOP_STARTUP);
            if(os_npu_stopping()) {
                /* No startup step or activation has occurred; nothing can restart it. The thermal policy refused the
                 * start, so the open fails. */
                os_elastic_exclude_npu(0);
                atomic_store_explicit(&npu.stopped,1,memory_order_release);os_service_absent(OS_SERVICE_NPU);
                os_application_wake_main();
                xTaskNotifyGive(npu.client);vTaskSuspend(NULL);return;
            }
            if(!claim()){
                if(wait_until(npu.initial_deadline,0,1)!=1)goto failed;
                continue;
            }
            complete();begun=1;++starts;record_transitions();
        }
        enum a733_npu_platform_result r=npu_runtime_startup_poll(&RT);
        if(r==A733_NPU_PLATFORM_RETAINED){
            /* The NPU did not come up: its supply, its power domain or its clocks did not answer within the startup's
             * own bounds (drivers/npu/a733_npu_startup.c), and the startup keeps what it holds. That fails the open,
             * with the stage in the first-failure note; no job was accepted, so the board stays live. */
            (void)os_quiesce_fault_at(&npu_quiesce,npu_startup.fault_order,SUNSTONE_CRUMB_FAIL_SITE(NPU),0x820u|((unsigned)npu_startup.stage&15u),
                SUNSTONE_CRUMB_HERE());
            os_elastic_exclude_npu(0);
            atomic_store_explicit(&npu.stopped,1,memory_order_release);
            absent();vTaskSuspend(NULL);return;
        }
        if(r==A733_NPU_PLATFORM_READY) {
            enum npu_service_result activated=npu_service_activate(&RT.service);
            if(activated==NPU_SERVICE_OK) {
                atomic_store_explicit(&perf_ready,1,memory_order_release);
                atomic_store_explicit(&npu.active,1,memory_order_release);
                xTaskNotifyGive(npu.client);
                for(;;) {
                    /* Open: wait for the CLOSE, stop locally, then wait for a restart (stopped_wait) and open again. */
                    if(!watch(&now,&why)){(void)fail_watch(NPU_SERVICE_STATUS,UINT32_MAX,0,NULL,&why);goto failed;}
                    (void)answer_retune();
                    if(atomic_load_explicit(&npu.closed,memory_order_acquire)) {
                        /* The final reply precedes the worker's last callback.
                         * Its release acknowledgment and notification precede
                         * retiring startup/IRQ provider ownership. */
                        if(!npu_service_runtime_parked(&RT.service)){
                            if(wait_until(wait_limit(),0,1)!=1)goto failed;
                            continue;
                        }
                        if(retirement_fault())goto failed;
                        r=npu_runtime_stop_poll(&RT);
                        if(r==A733_NPU_PLATFORM_RETAINED){(void)FAIL_REQUEST(NPU_SERVICE_CLOSE,0,0,NULL,A733_NPU_PLATFORM_READY,r);goto failed;}
                        if(r==A733_NPU_PLATFORM_READY) {
                            ++stops;record_transitions();
                            os_elastic_exclude_npu(0);
                            atomic_store_explicit(&npu.transition_by,0,memory_order_release);
                            atomic_store_explicit(&npu.stopped,1,memory_order_release);os_application_wake_main();
                            xTaskNotifyGive(npu.client);
                            int restarted;
                            do stopped_wait(); while(!(restarted=restart()));
                            /* The client waits for this answer: a failure, already recorded, wakes it too. */
                            if(restarted<0){xTaskNotifyGive(npu.client);goto failed;}
                            continue;
                        }
                        if(!clock_now(&now)){(void)fail();goto failed;}
                        if(wait_until(now+50,0,0)!=1)goto failed;
                    } else if(wait_until(wait_limit(),0,1)!=1)goto failed;
                }
            }
            if(activated!=NPU_SERVICE_BUSY){(void)FAIL_REQUEST(NPU_SERVICE_OPEN,0,0,NULL,NPU_SERVICE_OK,activated);goto failed;}
        }
        /* Supply/domain publication notifies this task. The settle has an
         * exact counter deadline; resource/GIC readbacks have no IRQ. */
        if(!step_wait(r))goto failed;
    }
failed:
    vTaskSuspend(NULL);
}
/* The bootstrap and the registered client call a733_counter_clock_now, which
 * masks DAIF, so both start at EL1t. Only their two creations in
 * os_npu_start qualify; any other task with these entries starts at EL0. */
/* The NPU has no pin. */
int os_npu_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
/* Each refusal records its own source line (group NPU) with the detail that says what did not fit. */
static int refused(uint32_t detail,const void *here){board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(NPU),detail,here);return 0;}
#define REFUSE(detail) refused((detail),SUNSTONE_CRUMB_HERE())
/* The open's declaration; zero before a complete one. */
static const struct ss_npu_config *declaration(void)
{return atomic_load_explicit(&declared_state,memory_order_acquire)==2?&declared:NULL;}
/* The in-flight depth the open declared: the deepest queue the application may open. */
unsigned os_npu_in_flight(void){const struct ss_npu_config *c=declaration();return c?c->in_flight:0;}
/* The tensor links the open declared: the most edges the application may choose at run time (ss_npu_queue_open_linked). */
unsigned os_npu_links(void){const struct ss_npu_config *c=declaration();return c?c->links:0;}
/* The joined sequences the open declared: the most the application may ask for at ss_npu_queue_open. */
unsigned os_npu_sequences(void){const struct ss_npu_config *c=declaration();return c?c->sequences:0;}
/* The declaration selects the queue (more than one job in flight). */
int os_npu_queued(void){const struct ss_npu_config *c=declaration();return c&&ss_npu_config_queued(c);}
const unsigned os_npu_client_model=0;
/* The device state, zeroed, from the ledger: kernel memory that EL1 alone reaches (apps/os/owner-memory.h). The
 * runtime's service reads and writes its signal words in the image from here on. */
static int device_take(void)
{
    if(npu.device)return 1;
    struct os_npu_device *d=os_owner_memory(sizeof(struct os_npu_device),UMEM_PAGE,OS_MEMORY_CACHED);
    if(!d)return 0;
    d->runtime.service.signals=&npu.signals;
    npu.device=d;return 1;
}
/* The first open, on the bootstrap task: take the NPU's memory from the ledger for the declaration, construct the runtime
 * in it and bind the service, the startup and the interrupt. Nothing here touches the NPU's power, clocks or registers:
 * the startup that follows does (bootstrap). 1 constructed; 0 refused, with the reason in the first-failure note, which
 * fails the open and leaves the board live. */
__attribute__((noinline)) static int construct(void)
{
    extern int os_npu_diagnostic_bind(struct npu_runtime *) __attribute__((weak));
    const struct ss_npu_config *const g=declaration();
    if(!g||npu.attempted)return REFUSE(0x800);
    npu.attempted=1;
    os_accel_event(OS_ACCEL_NPU, OS_ACCEL_ADMIT, 0);
    /* The NPU's interrupt, and with it every NPU task, is on one fixed core (OS_NPU_CORE): an image that declares that
     * core real-time cannot also serve the NPU there. */
    if(a733_rt_effective_rt_mask() & OS_NPU_AFFINITY)return REFUSE(0x80a);
    static const struct a733_mapping_rule wb={A733_MAPPING_WRITE,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1};
    uint64_t total_begin=0,reserve_begin=0,reserve_end=0,prepare_end=0,finish_end=0;
    cycles_enable();
    const uint64_t cycles_begin=cycles_now(),ticks_begin=ticks_now();
    (void)clock_now(&total_begin);
    const enum npu_declaration_result admitted=os_npu_declaration_admitted(g);
    if(admitted!=NPU_DECLARATION_OK)return 0; /* recorded by the check */
    /* The device state first: taking it prepares the ledger, which the metadata allocator then uses (apps/os/large.c). */
    extern struct umem *os_large_umem(void);
    if(!device_take())return REFUSE(0x81c);
    struct umem *const led=os_large_umem();
    if(!led)return REFUSE(0x81c);
    const unsigned slots=g->slots;
    const int queued=ss_npu_config_queued(g);
    /* The image links no graph. Either the open gives a graph pack (an index and the graphs behind it,
     * apps/os/npu-graph-index.h): each graph is copied out of it and each slot is sized by its own graph, and a later
     * registration is refused (NPU_REGISTER_SEALED); or the application registers every graph afterwards
     * (ss_npu_register_graph), within the bounds it declared, and each slot is sized by those bounds. */
    struct npu_runtime_bounds bounds={0};
    struct npu_runtime_model *models=NULL;
    unsigned model_count=0;
    struct npu_meta *const meta=meta_init(led);
    if(g->pack){
        /* The queue keeps graph i resident in slot i, so its slots are the pack's graphs. The synchronous service loads its
         * one slot with each graph in turn, so that slot is sized by the largest graph of the pack. */
        const uint8_t *const source=g->pack;
        if(os_npu_index_check(source,g->pack_bytes,g->graphs,g->graph_bytes)!=OS_NPU_INDEX_OK||
           (queued&&g->slots!=g->graphs))return REFUSE(0x818);
        model_count=g->graphs;
        /* Nothing reads the application's buffer again after this copy: the runtime decodes and lays out the copies. */
        uint64_t t0,t1;
        if(!clock_now(&t0))return REFUSE(0x819);
        models=npu_meta_allocate(meta,(size_t)model_count*sizeof(*models));
        if(!models)return REFUSE(0x81a);
        uint64_t total=0;
        for(unsigned i=0;i<model_count;++i){
            uint64_t offset,length;
            unsigned original;
            /* A copy entry (npu-graph-index.h) is a second registration of an earlier graph: it takes that graph's kernel copy,
             * and the runtime gives it that graph's coefficients. */
            if(os_npu_index_copy(source,i,&original)){
                /* A copy shares its original's coefficients from the original's slot: it needs a slot of its own. */
                if(!queued)return REFUSE(0x816);
                models[i]=(struct npu_runtime_model){models[original].data,models[original].bytes,original+1};
                continue;
            }
            os_npu_index_entry(source,i,&offset,&length);
            void *const copy=npu_meta_allocate(meta,(size_t)length);
            if(!copy)return REFUSE(0x81a);
            memcpy(copy,source+offset,(size_t)length);
            models[i]=(struct npu_runtime_model){copy,(size_t)length,0};
            total+=length;
        }
        if(!clock_now(&t1))return REFUSE(0x819);
        sealed_record.graphs=model_count;sealed_record.bytes=total;sealed_record.copy_us=t1-t0;
        bounds.per_graph=queued;
    }else{
        if(!g->graph_bytes||!g->tensor_bytes)return REFUSE(0x808);
        extern const uint32_t ss_npu_graph_command_bytes __attribute__((weak));
        bounds=(struct npu_runtime_bounds){.capacity=g->graphs,.graph_bytes=g->graph_bytes,
            .tensor_bytes=g->tensor_bytes,
            .command_bytes=&ss_npu_graph_command_bytes?ss_npu_graph_command_bytes:0};
    }
    /* The queue keeps graph i resident in slot i: each slot is sized by its own graph, not by the largest. The queue's
     * tables (handles, tensors, edges, ring entries) are reserved with the rest, from the declared links and jobs in flight. */
    if(queued){bounds.queue=1;bounds.queue_links=g->links;bounds.queue_image_links=(unsigned)ss_npu_queue_edges.count;
        bounds.queue_depth=g->in_flight;bounds.sequences=g->sequences;}
    /* Freeze only image links before sizing. Later requests come through
     * the shared ring and cannot change the physical reservation. */
    if(bounds.per_graph&&bounds.queue_image_links){
        size_t bytes=(size_t)bounds.queue_image_links*sizeof(*ss_npu_queue_edges.edges);
        if(!ss_npu_queue_edges.edges||bounds.queue_image_links!=ss_npu_queue_edges.count)return REFUSE(0x818);
        struct ss_npu_queue_edge *fixed=npu_meta_allocate(meta,bytes);
        if(!fixed)return REFUSE(0x81a);
        memcpy(fixed,ss_npu_queue_edges.edges,bytes);
        bounds.image_edges=fixed;
    }
    /* The size of the reservation: what the runtime's own layout of the declaration needs (npu_runtime_requirements_with),
     * a multiple of its 2 MiB groups. With a graph pack the sizing admits each graph once more than prepare does; a
     * layout takes tens of milliseconds on a Cortex-A55, and this task is not the boot path. */
    (void)clock_now(&reserve_begin);
    size_t scratch_bytes=0;
    if(model_count){
        scratch_bytes=npu_runtime_scratch_bytes(models,model_count);
        bounds.scratch=scratch_bytes?npu_meta_allocate(meta,scratch_bytes):NULL;
        bounds.scratch_bytes=scratch_bytes;
        if(!bounds.scratch)return REFUSE((uint32_t)NPU_DECLARATION_MODEL);
    }
    const size_t need=npu_runtime_requirements_with(models,model_count,slots,&bounds);
    if(bounds.scratch){npu_meta_release(meta,bounds.scratch,scratch_bytes);bounds.scratch=NULL;bounds.scratch_bytes=0;}
    if(!need)return REFUSE(0x804);
    /* The application shares the tensor windows and queue. The ledger enforces
     * the NPU's physical address width and the runtime's group alignment.
     * Only the NPU page tables must share a 4 GiB physical window. */
    void *pool=NULL;
    if(os_memory_device_acquire(need,SS_MEMORY_READ|SS_MEMORY_WRITE,UMEM_DEV_NPU,&pool)!=SS_MEMORY_OK)return REFUSE(0x803);
    const uint64_t base=(uintptr_t)pool;
    npu.pool=pool;
    (void)clock_now(&reserve_end);
    if(!a733_mapping_check_stride(aarch64_device_translate,(uintptr_t)base,base,need,0x200000,&wb))return REFUSE(0x806);
    /* From here this task constructs objects that the NPU's other tasks read without a lock (include/npu_construct.h).
     * They are all pinned to this core: the client waits for this task's notification, and the worker that the bind
     * creates waits until the constructor's name is cleared. */
    npu_constructor=xTaskGetCurrentTaskHandle();
    int ok=0;
    struct npu_runtime_config config={.models=models,.count=model_count,.slots=slots,.bounds=bounds,.cpu=(uintptr_t)base,
        .physical=base,.bytes=need,.register_cpu=0x03600000,
        .register_physical=0x03600000,.fatal=fatal,.meta=meta,.now_us=prepare_clock};
    uint64_t layout_begin=0,layout_end=0;
    (void)clock_now(&layout_begin);
    const int layout_ok=npu_runtime_prepare(&RT,&config);
    (void)clock_now(&layout_end);
    sealed_record.layout_us=layout_end>=layout_begin?layout_end-layout_begin:0;
    prepare_end=layout_end;
    /* Name the cause: prepare says which resource did not fit (a graph that is refused, the NPU's address space, or the
     * memory for the declaration's tables and regions). The extent stays held. */
    if(!layout_ok){(void)REFUSE(RT.refusal!=NPU_DECLARATION_OK?(uint32_t)RT.refusal:0x804);goto out;}
    /* The bounds are an upper limit on what the graphs need, never a size: a graph beyond them is refused. */
    for(unsigned i=0;i<model_count&&g->tensor_bytes;++i){
        const struct nbg_assembly_layout *p=&RT.plans[i];
        size_t in=0,out=0;
        for(unsigned j=0;j<p->inputs;++j)in+=p->buffers[NBG_ALLOC_INPUT+j].payload_bytes;
        for(unsigned j=0;j<p->outputs;++j)out+=p->buffers[NBG_ALLOC_INPUT+p->inputs+j].payload_bytes;
        if(in>g->tensor_bytes||out>g->tensor_bytes){(void)REFUSE(0x81b);goto out;}
    }
    if(!npu_runtime_trim_parent(&RT)){(void)REFUSE(0x805);goto out;}
    /* The queue's tables are in the reservation: the application's queue open finds its ring sized for the declaration. */
    if(queued&&!os_npu_queue_tables(&RT)){(void)REFUSE((uint32_t)NPU_DECLARATION_MEMORY);goto out;}
    os_npu_register_record=sealed_record;
    (void)clock_now(&finish_end);
    const struct npu_runtime_prepare_parts *pt=&RT.parts;
    os_npu_prepare_record=(struct os_npu_prepare_record){sealed_record.graphs,sealed_record.bytes,sealed_record.copy_us,
        reserve_end-reserve_begin,pt->decode_us,pt->layout_us,pt->carve_us,pt->place_us,pt->fill_us,pt->native_us,
        finish_end-prepare_end,finish_end-total_begin,cycles_now()-cycles_begin,ticks_now()-ticks_begin,sctlr_now(),midr_now()};
    if(!ss_npu_service_bind_event(sdk_notify,NULL)){(void)REFUSE(0x821);goto out;}
    /* The NPU runs until it is stopped: its end is the OS's (OS_NO_DEADLINE_US) less the 10 ms that the other owners
     * keep, and a stop's deadline is the second end (end()), read by wait_limit(), capped() and watch(). The thermal
     * gate and the health window still bound every request. */
    npu.end=OS_NO_DEADLINE_US-10000;
    static const uint32_t fabric[3]=A733_BOARD_FABRIC,fabric_hz[3]=A733_BOARD_FABRIC_HZ;
    const struct a733_npu_startup_config startup={{{fabric[0],fabric[1],fabric[2]},
        {fabric_hz[0],fabric_hz[1],fabric_hz[2]}},A733_BOARD_NPU_OWNER,npu.end,A733_BOARD_NPU_PCK_CLIENT};
    const struct a733_npu_startup_providers p={&providers.shared.counter,&providers.shared.clocks,
        &providers.shared.locks,&providers.shared.gpu,&providers.shared.rails,&providers.domains};
    if(!a733_npu_startup_init(&npu_startup,&startup,&p,NULL,NULL)){(void)REFUSE(0x822);goto out;}
    /* The low boot mode of the performance service: the NPU starts at its 492 MHz point. */
    if(os_perf_enabled()&&os_perf_boot_mode()==2&&!a733_npu_startup_rate(&npu_startup,492)){(void)REFUSE(0x823);goto out;}
    /* Under the queue the graphs are loaded when it opens (npu_runtime_load_resident). */
    TaskHandle_t clients[]={npu.client};
    uint64_t now;
    if(!a733_npu_startup_bind_task(&npu_startup,npu.bootstrap)){(void)REFUSE(0x824);goto out;}
    if(!(queued?npu_runtime_bind_resident(&RT,&npu_startup,npu.client,OS_PRIORITY_NPU_SERVICE,OS_NPU_AFFINITY):
         npu_runtime_bind(&RT,&npu_startup,clients,OS_PRIORITY_NPU_SERVICE,OS_NPU_AFFINITY))){(void)REFUSE(0x825);goto out;}
    if(!os_npu_irq_bind(&RT)){(void)REFUSE(0x826);goto out;}
    /* The synchronous service restarts after a CLOSE and its local stop (os_npu_reopen). The queue does not: its queue and
     * idle power owner are claimed once (docs/designs/npu-lifecycle.md). */
    if(!queued&&!npu_runtime_restart_enable(&RT,os_npu_irq_restart)){(void)REFUSE(0x827);goto out;}
    if(os_npu_diagnostic_bind&&!os_npu_diagnostic_bind(&RT)){(void)REFUSE(0x828);goto out;}
    if(!clock_now(&now)){(void)REFUSE(0x829);goto out;}
    /* The first start and restart use the same thermal admission check. */
    npu.initial_deadline=now+1000000;
    atomic_store_explicit(&npu.gate,npu.initial_deadline<<3,memory_order_release);npu.started=1;
    ok=1;
out:
    npu_constructor=NULL;
    /* The worker, when the bind created it, waits for this. */
    if(npu.device&&RT.service.worker)xTaskNotifyGive(RT.service.worker);
    return ok;
}
/* The application's open (include/sunstone_app.h). The first call records the declaration and opens the service; each
 * call reports the service's state. */
int ss_npu_open(const struct ss_npu_config *config)
{
    if(!config||!config->slots||!config->in_flight||!config->graphs)return -1;
    unsigned state=0;
    if(atomic_compare_exchange_strong_explicit(&declared_state,&state,1,memory_order_acq_rel,memory_order_acquire)){
        declared=*config;
        atomic_store_explicit(&declared_state,2,memory_order_release);
    }else{
        /* The NPU is one device with one reservation: a second declaration that differs finds it busy. */
        if(state!=2||memcmp(&declared,config,sizeof(declared)))return -1;
    }
    if(ss_npu_config_queued(config)&&atomic_load_explicit(&npu.closed,memory_order_acquire))return -1;
    return os_service_open(OS_SERVICE_NPU);
}
/* At boot, in every image: the stop step, the startup's power-domain row and the two tasks, which wait for the open. No
 * memory beyond their stacks, no interrupt and no register. */
int os_npu_start(void)
{
    if(!os_quiesce_register(&npu_quiesce))return 0;
    if(!a733_npu_startup_register(&npu_startup,&providers.domains,A733_BOARD_NPU_OWNER))return 0;
    npu.bootstrap=os_guarded_task_create_affinity(bootstrap,"os-npu-boot",STACK,NULL,OS_PRIORITY_NPU_BOOT,&npu_tasks[0],OS_NPU_AFFINITY);
    npu.client=os_guarded_task_create_affinity(os_npu_client_task,"os-npu-app",STACK,NULL,OS_PRIORITY_NPU_APP,&npu_tasks[1],OS_NPU_AFFINITY);
    if(!npu.bootstrap||!npu.client)return 0;
    os_service_owner(OS_SERVICE_NPU,npu.bootstrap);
    return 1;
}
/* Client task, at its start: 1 once the open has constructed the runtime, 0 when the open failed (the task then has
 * nothing to serve). */
int os_npu_client_await(void)
{
    for(;;){
        if(atomic_load_explicit(&npu.absent,memory_order_acquire))return 0;
        if(atomic_load_explicit(&bootstrap_ran,memory_order_acquire))return 1;
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    }
}
