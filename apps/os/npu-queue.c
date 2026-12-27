/* EL0 SPSC adapter of the existing resident NPU direct queue. */
#include "sunstone_accel_obs.h"
#include "os.h"
#include "os_priority_order.h"
#include "sunstone_task_capacity.h"
#include "npu.h"
#include "npu_runtime_queue.h"
#include "a733_npu_idle.h"
#include "a733_npu_irq.h"
#include "sunstone_npu_queue_service.h"
#include "sunstone_npu_service.h"
#include "aarch64_device_memory.h"
#include "a733_mapping_check.h"
#include "sunstone_crumb.h"
#include "board.h"
#include "app_large.h"
#include "application.h"
#include "sunstone_deadline.h"
#include <stdatomic.h>
#include <string.h>
/* The CPU's own instructions of the adapter: on the board they are the real ones; a host build of the open path (the check
 * checks/os-npu-service.py) has no CPU to configure, so they do nothing there. */
#ifdef __aarch64__
#define CPU_READ_SCTLR(v) __asm__ volatile("mrs %0,sctlr_el1":"=r"(v))
#define CPU_WRITE_SCTLR(v) __asm__ volatile("msr sctlr_el1,%0\n isb"::"r"(v):"memory")
#define CPU_CLEAN_INVALIDATE(a) __asm__ volatile("dc civac,%0"::"r"(a):"memory")
#define CPU_DSB() __asm__ volatile("dsb sy":::"memory")
#else
#define CPU_READ_SCTLR(v) ((v)=0)
#define CPU_WRITE_SCTLR(v) ((void)(v))
#define CPU_CLEAN_INVALIDATE(a) ((void)(a))
#define CPU_DSB() ((void)0)
#endif
/* Applications may provide one constant edge table in their image. */
__attribute__((weak)) const struct ss_npu_queue_edges ss_npu_queue_edges={0};
/* The adapter's tables come from the runtime's reservation in the NPU pool (os_npu_queue_tables), sized by the declaration:
 * the image's constant edges and those the application may add, the private copy of the requested edges, the hardware
 * command record of each handle (the slots', then the joined sequences') and the private copy of a sequence's parts. */
static struct ss_npu_queue_edge *edges,*requested_copy;
static size_t edge_capacity,copy_capacity;
static struct npu_queue_command *commands;
static unsigned *sequence_slots;
static unsigned sequences_built;   /* the joined sequences registered with the direct queue; handle slots + k + 1 is sequence k */
_Static_assert(sizeof(struct npu_queue_command)<=64,"the runtime reserves 64 bytes for each handle's command record");
static size_t edge_count;
static unsigned edges_ready;
static unsigned edges_prepared;
int os_npu_queue_prepare_edges(struct npu_runtime *rt)
{
    if(!rt||edges_prepared||!edges_ready||ss_npu_queue_edges.count>edge_capacity||
       (ss_npu_queue_edges.count&&!ss_npu_queue_edges.edges))return 0;
    edge_count=ss_npu_queue_edges.count;
    if(edge_count)memcpy(edges,ss_npu_queue_edges.edges,edge_count*sizeof(*edges));
    for(size_t i=0;i<edge_count;++i){
        const struct ss_npu_queue_edge *e=&edges[i];
        if(e->producer>=rt->slots||e->consumer>=rt->slots||e->producer==e->consumer||
           e->output>=rt->slot[e->producer].layout.outputs||e->input>=rt->slot[e->consumer].layout.inputs)return 0;
        for(size_t j=0;j<i;++j)
            if(edges[j].consumer==e->consumer&&edges[j].input==e->input)return 0;
    }
    for(size_t i=0;i<edge_count;++i){
        const struct ss_npu_queue_edge *e=&edges[i];
        if(!npu_runtime_link_tensor(rt,e->producer,e->output,e->consumer,e->input))return 0;
    }
    edges_prepared=1;return 1;
}
static struct ss_npu_queue ring;
/* The open prepares these tables before exposing the ring. Its handles, groups and requested-edge slots are in the pool,
 * where EL0 reads and writes them by design. The edge tables and the command records are what EL1 trusts: they come from the
 * metadata allocator, where no EL0 mapping reaches. 0 when either block is too small for the declaration. */
int os_npu_queue_tables(struct npu_runtime *rt)
{
    if(!rt||!rt->queue_tables||!rt->queue_meta||edges_ready)return 0;
    const size_t edge_bytes=((rt->queue_image_links+rt->queue_links)*sizeof(*edges)+63u)&~(size_t)63;
    const size_t copy_bytes=(rt->queue_links*sizeof(*requested_copy)+63u)&~(size_t)63;
    const unsigned handles=rt->slots+rt->sequences;
    if(ss_npu_queue_meta_bytes(handles,rt->queue_image_links,rt->queue_links)>rt->queue_meta_bytes||
       ss_npu_queue_tables_bytes(handles,rt->queue_tensors,rt->queue_links,rt->queue_depth)>rt->queue_bytes||
       !ss_npu_queue_service_tables(&ring,handles,rt->queue_tensors,rt->queue_links,rt->queue_depth,rt->queue_tables,
                                    rt->queue_bytes))return 0;
    uint8_t *at=rt->queue_meta;
    edges=(void *)at;at+=edge_bytes;requested_copy=(void *)at;at+=copy_bytes;commands=(void *)at;
    at+=(size_t)handles*64u;sequence_slots=(void *)at;
    edge_capacity=rt->queue_image_links+rt->queue_links;copy_capacity=rt->queue_links;
    edges_ready=1;return 1;
}
static struct npu_runtime_queue direct;
SS_LINKED_TASKS(npu_idle_power, direct.power_task_state);
static struct npu_queue_job job;
static unsigned opened,closed;
enum { QUEUE_CACHE_LINE_BYTES = 64 };
static uint64_t original_sctlr;
static BaseType_t *irq_woken;
static int *masked_wake;
static uintptr_t identity(void *unused)
{(void)unused;return (uintptr_t)xTaskGetCurrentTaskHandle();}
static int on_core(void *unused)
{
    (void)unused;
    /* TPIDRRO is the port's EL0-safe task/core publication. */
    return portGET_CORE_ID()==os_npu_queue_core();
}
static void request(void *unused)
{
    (void)unused;
    /* Wake the existing mailbox owner through its persistent RTOS event. */
    extern void os_npu_queue_notify(void);
    os_npu_queue_notify();
}
#ifdef SUNSTONE_NPU_WAKE_TIMING
extern uint64_t npu_irq_entry_counter; /* platform/a733/npu_irq.c */
#endif
#ifdef SUNSTONE_ACCEL_PLL_WATCH
#include "a733_gpu_pll_watch.h"
#include "a733_mmio.h"
/* PLL_NPU around the GPU's PLL writes (struct ss_npu_queue_pll_watch). The GPU task on its core and the NPU interrupt on the
 * queue's core both add to this record, so every field changes by an atomic operation and no lock is taken; progress copies
 * it into the ring. READY is the ring's open state (runtime/npu_app_queue.c). */
static struct ss_npu_queue_pll_watch pll_watch;
static unsigned pll_pending;
#define RING_READY 3u
#define PLL_LOCK (UINT32_C(1)<<28)
static void pll_observe(uint32_t word,uint32_t site)
{
    uint32_t reference=0;
    if(!__atomic_compare_exchange_n(&pll_watch.reference,&reference,word,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        __atomic_fetch_or(&pll_watch.diff,word^reference,__ATOMIC_RELAXED);
    else reference=word;
    __atomic_store_n(&pll_watch.last,word,__ATOMIC_RELAXED);
    if(!(word&PLL_LOCK))__atomic_fetch_add(&pll_watch.unlocked,1,__ATOMIC_RELAXED);
    uint32_t none=0;
    if((word!=reference||!(word&PLL_LOCK))&&
       __atomic_compare_exchange_n(&pll_watch.first_site,&none,site,0,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
        __atomic_store_n(&pll_watch.first_word,word,__ATOMIC_RELAXED);
}
void a733_gpu_pll_watch(uint32_t clear,uint32_t set,uint32_t npu_before,uint32_t npu_after)
{
    (void)clear;(void)set;
    if(atomic_load_explicit(&ring.state,memory_order_acquire)!=RING_READY)return;
    __atomic_fetch_add(&pll_watch.writes,1,__ATOMIC_RELAXED);
    if(atomic_load_explicit(&ring.active,memory_order_acquire))__atomic_fetch_add(&pll_watch.in_flight,1,__ATOMIC_RELAXED);
    pll_observe(npu_before,1);pll_observe(npu_after,2);
    __atomic_store_n(&pll_pending,1,__ATOMIC_RELEASE);
}
static void pll_completion(void)
{
    if(__atomic_exchange_n(&pll_pending,0,__ATOMIC_ACQ_REL)){
        __atomic_fetch_add(&pll_watch.completions,1,__ATOMIC_RELAXED);
        pll_observe(a733_mmio_read32_dsb_sy_both(A733_PLL_NPU_ADDRESS),3);
    }
    struct ss_npu_queue_pll_watch *w=&ring.pll;
    w->reference=__atomic_load_n(&pll_watch.reference,__ATOMIC_ACQUIRE);w->diff=__atomic_load_n(&pll_watch.diff,__ATOMIC_RELAXED);
    w->last=__atomic_load_n(&pll_watch.last,__ATOMIC_RELAXED);w->unlocked=__atomic_load_n(&pll_watch.unlocked,__ATOMIC_RELAXED);
    w->writes=__atomic_load_n(&pll_watch.writes,__ATOMIC_RELAXED);w->in_flight=__atomic_load_n(&pll_watch.in_flight,__ATOMIC_RELAXED);
    w->completions=__atomic_load_n(&pll_watch.completions,__ATOMIC_RELAXED);
    w->first_site=__atomic_load_n(&pll_watch.first_site,__ATOMIC_ACQUIRE);w->first_word=__atomic_load_n(&pll_watch.first_word,__ATOMIC_RELAXED);
}
#endif
/* The producer is an application task: its wake-ups here are the OS's (index 2 through os_wake, include/sunstone_notify.h),
 * never its own notification, index 0. `signals` counts the events given and `taken` those the producer's wait has seen,
 * so an event between the producer's test of the fence and its wait is kept. */
static atomic_uint signals,taken;
static void wake_producer(uintptr_t producer)
{
    atomic_fetch_add_explicit(&signals,1,memory_order_release);
    os_application_wake_task((TaskHandle_t)producer);
}
static void notify(void *unused,uintptr_t producer,int isr)
{
    (void)unused;if(!producer)return;
    /* A task notification can unmask IRQs. The owner delivers this wake
     * after unlocking. In SVC the producer observes the result on return. */
    if(masked_wake){*masked_wake=1;return;}
#ifdef SUNSTONE_NPU_WAKE_TIMING
    if(isr)ring.wake.irq=npu_irq_entry_counter;
#endif
    if(!isr){wake_producer(producer);return;}
    atomic_fetch_add_explicit(&signals,1,memory_order_release);
    os_application_wake_task_from_isr((TaskHandle_t)producer,(long *)irq_woken);
}
static int signalled(void *unused)
{(void)unused;return atomic_load_explicit(&signals,memory_order_acquire)!=atomic_load_explicit(&taken,memory_order_relaxed);}
static int wait_event(void *unused,uint64_t until)
{
    (void)unused;
    /* Renew the supervisor certificate once per maximum job duration.
     * Even a hardware wait can need the owner if the IRQ defers a successor. */
    const uint64_t now=sunstone_deadline_now_us();
    if(until<=now)return 0;
    const uint64_t limit=now+SS_NPU_QUEUE_TIMEOUT_MAX_US;
    const int lent=atomic_load_explicit(&ring.active,memory_order_acquire)&&
        os_owner_lend(direct.task,OS_PRIORITY_NPU_APP);
    const int r=os_application_wait_ready(until<limit?until:limit,signalled,NULL);
    os_owner_lend_end(lent);
    atomic_store_explicit(&taken,atomic_load_explicit(&signals,memory_order_acquire),memory_order_relaxed);
    if(r==SUNSTONE_DEADLINE_ERROR)return -1;
    return r!=SUNSTONE_DEADLINE_EXPIRED||until>limit;
}
static int mapped(struct npu_runtime_region r)
{
    static const struct a733_mapping_rule wb={A733_MAPPING_WRITE,1,
        {{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1};
    return r.cpu&&r.bytes&&!((r.cpu|r.bytes)&63)&&
        a733_mapping_check_stride(aarch64_device_translate,r.cpu,r.physical,r.bytes,4096,&wb);
}
/* Tensor links the application chose at open, after the scheduler started (ss_npu_queue_open_linked). The table is copied
 * once from the queue, which the application can write; every edge is checked against the loaded graphs and against the
 * edges already made (the image's constant table), at most as many as the open declared, and linked while the runtime
 * is idle, before the handles are built and the direct queue is claimed. */
static int link_requested(struct npu_runtime *rt)
{
    const size_t asked=ring.requested_links;
    if(!asked)return 1;
    if(asked>os_npu_links()||asked>copy_capacity||asked>edge_capacity-edge_count)return 0;
    memcpy(requested_copy,ring.requested,asked*sizeof(*requested_copy));
    for(size_t i=0;i<asked;++i){
        const struct ss_npu_queue_edge *e=&requested_copy[i];
        if(e->producer>=rt->slots||e->consumer>=rt->slots||e->producer==e->consumer||
           e->output>=rt->slot[e->producer].layout.outputs||e->input>=rt->slot[e->consumer].layout.inputs)return 0;
        for(size_t j=0;j<edge_count+i;++j){
            const struct ss_npu_queue_edge *o=j<edge_count?&edges[j]:&requested_copy[j-edge_count];
            if(o->consumer==e->consumer&&o->input==e->input)return 0;
        }
    }
    for(size_t i=0;i<asked;++i){
        const struct ss_npu_queue_edge *e=&requested_copy[i];
        if(!npu_runtime_link_tensor_running(rt,e->producer,e->output,e->consumer,e->input))return 0;
        edges[edge_count++]=*e;
    }
    return 1;
}
/* Each refusal of the open names itself: the failure record carries the statement's line and a detail unique to it. */
#define QFAIL(detail) (board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(NPU),(detail),SUNSTONE_CRUMB_HERE()),-1)
static int open_queue(void *unused,unsigned depth)
{
    (void)unused;
    /* The ring's tables were sized at the open's depth and sequences (ss_npu_open); a deeper ring or more sequences do
     * not fit them and are refused, never silently shortened. */
    if(depth>os_npu_in_flight())return QFAIL(0x701);
    if(ring.sequences>os_npu_sequences())return QFAIL(0x70f);
    if(opened)return QFAIL(0x702);
    if(os_npu_stopping())return 0;
    const int admitted=os_npu_queue_begin();
    if(admitted<0)return QFAIL(0x702);
    if(!admitted)return 0;
    struct npu_runtime *rt=os_npu_queue_runtime();
    /* Slot i holds graph i of the image catalogue: load them now (the first open), then make the image's own links. */
    if(rt&&edges_ready&&!edges_prepared){
        for(unsigned i=0;i<rt->slots;++i){
            if(os_npu_stopping()){os_npu_queue_end();return 0;}
            const int r=npu_runtime_load_resident(rt,i,i,
                os_npu_queue_load_wait);
            if(r<0)return QFAIL(0x703);
            if(!r){os_npu_queue_end();return 0;}
        }
        if(os_npu_stopping()){os_npu_queue_end();return 0;}
        if(!os_npu_queue_prepare_edges(rt))return QFAIL(0x704);
    }
    if(!rt||!edges_prepared||
       aarch64_device_cache_stride()!=QUEUE_CACHE_LINE_BYTES)return QFAIL(0x705);
    if(!link_requested(rt))return QFAIL(0x706);
    for(unsigned i=0;i<rt->slots;++i){
        struct npu_runtime_slot *s=&rt->slot[i];
        /* The tensors of the handle, staged in the runtime's scratch (as many as the slot's graph has). */
        struct ss_npu_tensor *in=rt->scratch,*out=in+s->layout.inputs;
        if((size_t)(s->layout.inputs+s->layout.outputs)*sizeof(*in)>rt->scratch_bytes)return QFAIL(0x707);
        /* The slot's read and write regions must be reachable by the application at EL0, in the application's own tables
         * (the detail carries the slot). */
        if(!mapped(s->read))return QFAIL(0x70c|(i<<16));
        if(!mapped(s->write))return QFAIL(0x70d|(i<<16));
        for(unsigned j=0;j<s->layout.inputs;++j)in[j]=(struct ss_npu_tensor){s->tensors[j].data,s->tensors[j].bytes};
        for(unsigned j=0;j<s->layout.outputs;++j)out[j]=(struct ss_npu_tensor){s->tensors[s->layout.inputs+j].data,s->tensors[s->layout.inputs+j].bytes};
        if(!ss_npu_queue_service_handle(&ring,in,s->layout.inputs,out,s->layout.outputs,
            (struct ss_npu_cache_span){s->read.cpu,s->read.bytes},
            (struct ss_npu_cache_span){s->write.cpu,s->write.bytes}))return QFAIL(0x708);
    }
    if(!ss_npu_queue_service_edges(&ring,edges,edge_count))return QFAIL(0x709);
    if(npu_runtime_queue_claim(&direct,rt)!=1)return QFAIL(0x70a);
    for(unsigned i=0;i<rt->slots;++i)
        if(!npu_queue_register(&direct.queue,&commands[i],&rt->commands[i+1]))return QFAIL(0x70b);
    /* The idle NPU's clocks are gated after 10 ms without a job and ungated by the next doorbell
     * (docs/designs/npu-idle-power-owner.md). The local one-shot timer enforces job deadlines
     * even when a higher-priority application delays the idle gate. */
    const struct npu_runtime_queue_power_config power={.part=&a733_npu_idle_part,.enabled=1,.strict=0,.priority=OS_PRIORITY_NPU_POWER,
        .quiet=npu_application_irq_quiet};
    if(npu_runtime_queue_power_start(&direct,&power)!=1)return QFAIL(0x70e);
    /* Only the pinned producer on this core performs CIVAC. The same WB
     * identity view is used at EL0 and EL1; no NC alias is introduced. */
    CPU_READ_SCTLR(original_sctlr);
    uint64_t enabled=original_sctlr|(UINT64_C(1)<<26);
    CPU_WRITE_SCTLR(enabled);
#ifdef SUNSTONE_NPU_OP_TIMING
    direct.cut_request=(volatile uint32_t *)&ring.cut;
#endif
    opened=1;return 1;
}
static int close_queue(void *unused)
{
    (void)unused;if(!opened||os_npu_progress()!=1)return -1;
    int r=npu_runtime_queue_return(&direct);if(r!=1)return r;
    os_npu_idle_record(direct.power.counters.gates,direct.power.counters.resumes,direct.power_stats.max_request_to_ready_us);
    CPU_WRITE_SCTLR(original_sctlr);
    os_npu_queue_end();
    if(os_npu_close()!=1)return -1;
    ss_npu_service_queue_closed();
    closed=1;return 1;
}
/* Join resident handles into the next sequence (ss_npu_queue_register_sequence), in the owner task before the direct queue's
 * first job: the direct queue registers commands only before it has run one. The parts are read once from the ring's tables
 * into EL1 memory; the runtime checks that they are distinct loaded slots with intact streams and builds the sequence into its
 * own reserved command allocation, which the direct queue then checks and registers like a slot's. */
static int register_sequence(void *unused,const ss_npu_handle *parts,size_t count)
{
    (void)unused;
    struct npu_runtime *rt=direct.runtime;
    if(!opened||closed||os_npu_stopping()||!rt||sequences_built>=ring.sequences||!count||count>rt->slots||
       direct.queue.submitted)return 0;
    for(size_t i=0;i<count;++i){
        const ss_npu_handle h=parts[i];
        if(!h||h>rt->slots)return 0;
        sequence_slots[i]=h-1;
    }
    const int built=npu_runtime_sequence_build(rt,sequences_built,sequence_slots,count);
    if(built!=1)return built;
    if(npu_queue_register(&direct.queue,&commands[rt->slots+sequences_built],&rt->commands[rt->slots+1+sequences_built])!=1)
        return -1;
    ++sequences_built;return 1;
}
/* SVC, IRQ and owner retry run on the same core with local IRQs masked. */
static atomic_uint retry;
static int start(void *unused,unsigned handle,uint64_t timeout)
{
    (void)unused;
    if(!opened||closed||job.held||handle>ring.handles||!handle||handle>direct.runtime->slots+sequences_built)return -1;
    const int admitted=os_npu_queue_dispatch();
    if(admitted<0)return -1;
    if(!admitted){
        atomic_store_explicit(&retry,1,memory_order_relaxed);
        return SS_NPU_QUEUE_DEFER;
    }
    /* The handle lease keeps every DMA buffer pinned across record release. */
    return npu_queue_submit(&direct.queue,&job,&commands[handle-1],(struct npu_queue_fence){0},timeout,&job.fence);
}
static int finish(void *unused)
{
    (void)unused;
    return job.held&&job.fence.value==direct.queue.submitted&&npu_queue_release(&direct.queue,&job)?1:-1;
}
static void cache(void *unused,uintptr_t address,size_t bytes)
{
    (void)unused;
    /* UCI permits CIVAC at EL0. Outputs have no dirty CPU lines during the
     * device lease, so CIVAC after completion cannot overwrite device data.
     * IVAC is deliberately avoided: it is undefined at EL0. */
    for(size_t offset=0;offset<bytes;offset+=QUEUE_CACHE_LINE_BYTES)
        CPU_CLEAN_INVALIDATE(address+offset);
}
static void cache_complete(void *unused)
{
    (void)unused;
    /* All ranges share one handoff. Complete every CIVAC before the
     * producer publishes a job or regains access to the outputs. */
    CPU_DSB();
}
/* The one-shot job timer arms inside start(). Wake the idle gate owner
 * after ERET because a FreeRTOS notification can unmask interrupts. */
enum { REARM_AFTER_RESUME = 2 };
static int dispatch_masked(int *wake)
{
    masked_wake=wake;
    int result=ss_npu_queue_service_progress(&ring,0,0);
    masked_wake=NULL;
    if(result==SS_NPU_QUEUE_MORE)atomic_store_explicit(&retry,1,memory_order_relaxed);
    if(result==1&&direct.power_rearm){
        direct.power_rearm=0;
        return REARM_AFTER_RESUME;
    }
    return result;
}
int ss_npu_queue_svc(void)
{
    /* Entered with local IRQs masked by the real FreeRTOS SVC handler. */
    if(!opened||closed||!on_core(NULL)||identity(NULL)!=ring.producer)return -1;
    int wake=0;
    return dispatch_masked(&wake);
}
static int resume_dispatch(int result)
{
    if(result==SS_NPU_QUEUE_MORE)request(NULL);
    else if(result==REARM_AFTER_RESUME)xTaskNotifyGive(direct.power_task);
    else return result;
    return 1;
}
static int doorbell(void *unused)
{
    (void)unused;
#ifdef __aarch64__
    register long result __asm__("x0");
    __asm__ volatile("svc #120":"=r"(result)::"memory");
#else
    const int result=ss_npu_queue_svc();
#endif
    return resume_dispatch((int)result);
}
static void progress(void *unused,BaseType_t *woken)
{
    (void)unused;irq_woken=woken;
    if(atomic_load_explicit(&direct.runtime->service.signals->runtime_failed,memory_order_acquire))ss_npu_queue_service_fail(&ring,1);
    else {
        if(direct.idle_wait_ticks){
            struct ss_npu_queue_idle_wait *w=&ring.idle_wait;
            ++w->waits;w->ticks+=direct.idle_wait_ticks;w->busy_bits|=direct.idle_busy_bits;
            if(direct.idle_wait_ticks>w->max_ticks)w->max_ticks=direct.idle_wait_ticks;
            direct.idle_wait_ticks=0;
        }
#ifdef SUNSTONE_ACCEL_PLL_WATCH
        pll_completion();
#endif
        if(direct.traffic_ready){
            struct ss_npu_queue_traffic *t=&ring.traffic;
            ++t->jobs;t->read8+=direct.traffic[0];t->write8+=direct.traffic[1];
            t->cycles+=direct.traffic[2];t->idle_cycles+=direct.traffic[3];
            direct.traffic_ready=0;
        }
        /* Continue bounded software retirements in the owner. A stopping
         * owner may also be waiting for this hardware completion. */
        const int result=ss_npu_queue_service_progress(&ring,1,1);
        if(result==SS_NPU_QUEUE_MORE)atomic_store_explicit(&retry,1,memory_order_relaxed);
        if(result!=1)vTaskNotifyGiveFromISR(direct.task,woken);
    }
    irq_woken=NULL;
}
int os_npu_queue_sdk_bind(void)
{
    const struct ss_npu_queue_backend b={
        identity,
        on_core,
        request,
        open_queue,
        close_queue,
        start,
        finish,
        cache,
        cache_complete,
        doorbell,
        notify,
        wait_event,
        register_sequence,
        wake_producer};
    direct.progress_from_isr=progress;direct.progress_cookie=NULL;
    return ss_npu_queue_service_bind(&ring,&b,NULL);
}
int os_npu_queue_sdk_step(void)
{
    /* A timeout wakes this task without an IRQ to retire the public fence. */
    if(opened&&!closed&&atomic_load_explicit(&direct.queue.failed,memory_order_acquire))
        ss_npu_queue_service_fail(&ring,0);
    else if(atomic_load_explicit(&retry,memory_order_relaxed)&&!os_npu_stopping()){
        /* Thermal deferral waits for ALLOW. MORE schedules another pass. */
        int wake=0;
        const uint64_t saved=npu_runtime_queue_lock();
        atomic_store_explicit(&retry,0,memory_order_relaxed);
        const int result=dispatch_masked(&wake);
        npu_runtime_queue_unlock(saved);
        if(wake)notify(NULL,ring.producer,0);
        resume_dispatch(result);
    }
    return ss_npu_queue_service_step(&ring);
}
int os_npu_queue_sdk_closed(void){return closed;}
void os_npu_queue_sdk_fail(void)
{
    os_accel_event(OS_ACCEL_NPU, OS_ACCEL_ABORT, 0);
    ss_npu_queue_service_fail(&ring,0);
    /* The stop that follows reaches NPU registers outside a job: the clocks run first. */
    if(opened&&!closed)(void)npu_runtime_queue_ungate(&direct);
}
/* The owner task, at a stop. While the queue has the NPU the service's worker is parked and answers no request, so the queue
 * gives the device back first: the ring takes no more work, the job the NPU holds ends (the stop's cutoff bounds the wait)
 * and the queue closes as its application would have closed it. 1 closed, or never opened; -1 failure. */
int os_npu_queue_sdk_end(void)
{
    os_npu_queue_sdk_fail();
    if(!opened||closed)return 1;
    /* The ring selects a descriptor before start can refuse it. Only a
     * held job has a fence to reap. close_queue still requires the direct
     * queue to be healthy and idle before returning the device. */
    if(job.held){
        int done;
        while(!(done=npu_queue_fence_status(&direct.queue,job.fence)))
            if(os_npu_progress()!=1||os_npu_wait()!=1)return -1;
        if(done!=1||finish(NULL)!=1)return -1;
    }
    return close_queue(NULL);
}
