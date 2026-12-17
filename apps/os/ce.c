/* The Crypto Engine's owner, in every image (docs/status/security.md, "CE board probe"). One owner task on core 0
 * performs every CE step: the vendor's non-secure bring-up with a reset-and-gate cycle at its start, a buffer from the
 * unified allocator, an initial 32-byte TRNG task, and interrupt-driven refills of an unqualified entropy reservoir
 * (INTID 200, routed to core 0, wakes it). Consumers never touch the engine. A consumer asks for the reservoir once
 * (os_ce_entropy_want), which starts the bring-up on first use and names the task to notify after each refill or a
 * failure; it then takes bytes from any task (os_ce_entropy_bytes, all or nothing), which asks the owner to refill.
 * Until a consumer asks, the CE is untouched: the first request opens the service (OS_SERVICE_CE). The CE's own quiesce step, on the owner, wipes the reservoir and
 * retires the engine (os_ce_retire_step), independent of its consumers: the radio station and the SSH service. */
#include "os.h"
#include "os-task.h"
#include "sunstone_task_capacity.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "board.h"
#include "a733_ce.h"
#include "a733_ce_clock.h"
#include "a733_ce_events.h"
#include "a733_ce_native.h"
#include "a733_ce_probe.h"
#include "ce-app.h"
#include "a733_mapping_check.h"
#include "a733_mmio.h"
#include "aarch64_device_memory.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#include "sunstone_stack_callbacks.h"
#include "umem.h"
#include <string.h>

struct umem *os_large_umem(void);

#define CE_OWNER UINT64_C(0x434550524f4245) /* "CEPROBE" */
/* The TRNG for the reservoir; the hash and AES units for applications (apps/os/ce-app.c). */
#define CE_PROFILE A733_CE_TRNG_SHA256_AES128
static struct {
    struct a733_ce_probe probe;
    struct a733_ce engine;
    struct a733_ce_clock clock;
    struct a733_ce_events events;
    struct a733_ce_config config;
    struct a733_clock_token token;
    struct umem_buf buffer;
    struct a733_ce_memory *memory;
    uint64_t physical;
    unsigned started, finished, buffer_state, rwp_retry;
    unsigned blocks, wait_wakes, wait_deadline_wakes;
    /* Why the last admission was refused, for the record: bit 0 scheduler, 1 board, 2 mapping, 3 GIC mask, bits 7:4 the
     * first unmapped address of mappings() plus one; bit 8 the clock token was refused. */
    unsigned denied;
    unsigned detail; /* The failing step's own detail for the record, set where the step fails. */
    unsigned retired; /* os_ce_retire_step proved the CE down: nothing more reaches the engine. */
} ce;
/* The reservoir of CE bytes: UNQUALIFIED, for bring-up only (docs/radio-entropy.md). The owner appends and consumers
 * take, each inside the kernel critical section; requested is the owner's alone. */
static struct { uint8_t bytes[256]; unsigned count, requested, failed; } pool;
/* The consumers to notify, at most one per consumer: the radio owner and the SSH service. */
#define CE_WAITERS 2u
static struct { TaskHandle_t owner, waiters[CE_WAITERS]; atomic_uint wanted; StaticTask_t tcb; } service;
/* The CE's quiesce descriptor, a device owner: a CE fault is recorded there in fault order (apps/os/quiesce.h). */
static struct os_quiesce ce_quiesce;
SS_LINKED_TASKS(ce_owner, service.tcb);

/* The engine's configuration and its clock leases carry a lifetime bound; the OS runs until it is stopped. Each CE
 * request has its own deadline (a733_ce_request), and a stop retires the engine within the stop's bound. */
static uint64_t deadline_us(void){return OS_NO_DEADLINE_US;}
static int now(void *v,uint64_t *n){return v==&ce?a733_counter_clock_now(&providers.shared.counter,n):0;}
static int enter(void *v,uint64_t d)
{return v==&ce&&board_live(NULL)?a733_platform_lock_enter(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK,d):-1;}
static void leave(void *v){if(v==&ce)a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
static void retain_lock(void *v){if(v==&ce)(void)a733_platform_lock_retain(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}

static int device(uintptr_t a)
{
    /* Device identity mapping; the write translation must be outer shareable. */
    static const struct a733_mapping_rule rule={A733_MAPPING_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_OUTER}},0,1};
    return a733_mapping_check(aarch64_device_translate,a,a,&rule);
}
/* The CE register page (non-secure bank at +0x000, whose page also holds the secure bank, which is never touched),
 * the clock controller, the RTC word and the GIC pages that mask and route the CE interrupts. */
static unsigned unmapped(void)
{
    static const uintptr_t addresses[]={0x02002000,0x02003000,0x07090160,0x04603000,0x03400118,0x03406640};
    for(unsigned i=0;i<sizeof(addresses)/sizeof(addresses[0]);++i)if(!device(addresses[i]))return i+1;
    return 0;
}
static int mappings(void){return !unmapped();}
static int masked(void)
{
    if(!device(0x03400118))return 0;
    return !(a733_mmio_read32_dsb_sy_both(0x03400118)&0x300); /* INTIDs 200 and 201 */
}
/* The engine asks before each step whether its state is still the one the owner built: the mappings, the masked
 * interrupts, the descriptor memory and the clock token. */
static int authorize(void *v,const struct a733_ce_config *c,const struct a733_clock_token *t,const struct a733_ce_memory *m)
{
    if(v!=&ce||!board_live(NULL)||!mappings()||!masked()||!ce.engine.initialized||m!=ce.memory||
       c->owner!=CE_OWNER||c->profile!=CE_PROFILE||c->health_profile||c->configure_health||
       t->id!=ce.token.id||t->owner!=ce.token.owner||t->shared!=ce.token.shared||t->exclusive!=ce.token.exclusive)return 0;
    for(unsigned i=0;i<4;++i)if(c->health[i])return 0;
    struct umem_extent e;int state;
    if(umem_describe(os_large_umem(),&ce.buffer,&e,&state)||state!=UMEM_DEVICE||e.base!=ce.physical||
       c->descriptor_physical!=e.base||c->output_physical!=e.base+256)return 0;
    /* Every 64-byte line of the descriptor object is write-back and inner shareable at its physical address. */
    static const struct a733_mapping_rule wb={A733_MAPPING_WRITE,1,{{A733_MAIR_NORMAL_WB,A733_SH_INNER}},0,1};
    if(!a733_mapping_check_stride(aarch64_device_translate,(uintptr_t)m,e.base,sizeof(*m),64,&wb))return 0;
    return a733_clock_token_status(&providers.shared.clocks,&ce.token)==A733_CLOCK_OK;
}
static int clock_authorize(void *v)
{
    if(v!=&ce)return 0;
    unsigned denied=0,gap;
    if(xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING)denied|=1;
    if(!board_live(NULL))denied|=2;
    if((gap=unmapped())!=0)denied|=4|gap<<4;
    else if(!masked())denied|=8;
    if(denied)ce.denied=denied;
    return !denied;
}

static int op_bring_up(void *v)
{
    (void)v;
    /* The CE clock registry token: the CE exclusive, the stable parents and RC16M shared. */
    if(a733_clock_acquire(&providers.shared.clocks,CE_OWNER,
           A733_CLOCK_PERI0|A733_CLOCK_REF|A733_CLOCK_OSC|A733_CLOCK_FABRIC|A733_CLOCK_RC16M,A733_CLOCK_CE,
           deadline_us(),&ce.token)!=A733_CLOCK_OK){ce.denied|=1u<<8;ce.detail=(ce.denied&0x1ffu)<<12;return -1;}
    static const uint32_t fabric[3]=A733_BOARD_FABRIC,fabric_hz[3]=A733_BOARD_FABRIC_HZ;
    ce.config=(struct a733_ce_config){.owner=CE_OWNER,.profile=CE_PROFILE};
    memcpy(ce.config.fabric,fabric,sizeof(ce.config.fabric));
    memcpy(ce.config.fabric_hz,fabric_hz,sizeof(ce.config.fabric_hz));
    const struct a733_ce_clock_ops clocks={
        .authorize=SS_STACK_BIND(a733_ce_clock_ops.authorize, clock_authorize),
        .now_us=SS_STACK_BIND(a733_ce_clock_ops.now_us, now),
        .enter=SS_STACK_BIND(a733_ce_clock_ops.enter, enter),
        .leave=SS_STACK_BIND(a733_ce_clock_ops.leave, leave),
        .retain=SS_STACK_BIND(a733_ce_clock_ops.retain, retain_lock),
        .read=SS_STACK_BIND(a733_ce_clock_ops.read, a733_ce_native_read),
        .write=SS_STACK_BIND(a733_ce_clock_ops.write, a733_ce_clock_native_write)};
    /* Found enabled at entry, the CE is taken down by the reverse of the bring-up first (drivers/crypto/a733_ce_clock.c). */
    if(!a733_ce_clock_provision(&ce.clock,&ce.config,&clocks,&ce,&providers.shared.clocks,&ce.token))
        {ce.detail=(ce.clock.fail_line&0xfffu)|(ce.denied&0x1ffu)<<12;return -1;} /* a write-free refusal keeps the token and the lock; after a write the provision retained them */
    return 1;
}
static void clean(const void *base,size_t bytes)
{
    for(uintptr_t a=(uintptr_t)base&~(uintptr_t)63;a<(uintptr_t)base+bytes;a+=64)
        __asm__ volatile("dc civac, %0"::"r"(a):"memory");
    __asm__ volatile("dsb sy":::"memory");
}
/* One 4 KiB device-reachable page: the descriptor object (3,520 bytes) from the unified ledger with the crypto
 * device's address limit; zeroed and cleaned by the ledger, then handed to the device. */
static int op_alloc(void *v,uint64_t *descriptor,uint64_t *output)
{
    (void)v;
    struct umem *ledger=os_large_umem();
    if(!ledger){ce.detail=1;return -1;}
    if(!ce.buffer.generation){
        /* The OS ledger has no cache-maintenance hook (apps/os/large.c), so the page is raw, as every kernel user's is:
         * zeroed and cleaned here before the device sees it. */
        struct umem_request r={.bytes=4096,.align=4096,.window=4096,.device_mask=UMEM_DEV_CRYPTO,
                               .owner=UMEM_OWNER_KERNEL,.policy=UMEM_WB,.flags=UMEM_RAW};
        int status=umem_alloc(ledger,&r,&ce.buffer);
        if(status!=UMEM_OK){ce.detail=2|(unsigned)(-status)<<4;return -1;}
        volatile uint8_t *page=(volatile uint8_t *)(uintptr_t)ce.buffer.base;
        for(unsigned i=0;i<4096;++i)page[i]=0;
        clean((const void *)(uintptr_t)ce.buffer.base,4096);
    }
    if(!umem_ready(ledger,&ce.buffer)){ce.detail=3;return -1;}
    if(!ce.buffer_state){
        int status=umem_handoff(ledger,&ce.buffer,UMEM_CPU,UMEM_DEVICE,NULL,0);
        if(status!=UMEM_OK){ce.detail=4|(unsigned)(-status)<<4;return -1;}
        ce.buffer_state=1;
    }
    ce.physical=ce.buffer.base;
    ce.memory=(struct a733_ce_memory *)(uintptr_t)ce.buffer.base; /* The kernel maps DRAM one to one. */
    *descriptor=ce.buffer.base;*output=ce.buffer.base+256;
    return 1;
}
static int op_configure(void *v)
{
    (void)v;
    ce.config.descriptor_physical=ce.physical;ce.config.output_physical=ce.physical+256;
    const struct a733_ce_ops ops={
        .now_us=SS_STACK_BIND(a733_ce_ops.now_us, now),
        .authorize=SS_STACK_BIND(a733_ce_ops.authorize, authorize),
        .enter=SS_STACK_BIND(a733_ce_ops.enter, enter),
        .leave=SS_STACK_BIND(a733_ce_ops.leave, leave),
        .retain=SS_STACK_BIND(a733_ce_ops.retain, retain_lock),
        .read=SS_STACK_BIND(a733_ce_ops.read, a733_ce_native_read),
        .write=SS_STACK_BIND(a733_ce_ops.write, a733_ce_native_write),
        .sync=SS_STACK_BIND(a733_ce_ops.sync, a733_ce_native_sync)};
    if(!a733_ce_init(&ce.engine,&ce.config,&ops,&ce,&providers.shared.clocks,&ce.token,ce.memory))return -1;
    return a733_ce_events_init(&ce.events,&ce.engine,xTaskGetCurrentTaskHandle())&&
           a733_ce_events_begin(&ce.events)?1:-1;
}
static enum a733_ce_result poll_engine(uint8_t block[A733_CE_PROBE_BYTES])
{
    if(a733_ce_submitting(&ce.engine)){
        /* Unmask INTID 200 while CE_ICR_NS/CE_ISR_NS are quiet, before SUBMIT writes CE_TLR_NS,
         * so even a sub-microsecond completion cannot miss an edge or level. */
        int armed=a733_ce_events_arm_before_submit(&ce.events);
        if(armed<0)return A733_CE_RETAINED;
        if(!armed){ce.rwp_retry=1;return A733_CE_BUSY;}
        ce.rwp_retry=0;
    }
    enum a733_ce_result r=a733_ce_poll(&ce.engine,block);
    if(r==A733_CE_RANDOM){
        ++ce.blocks;
        if(!a733_ce_events_disarm(&ce.events))return A733_CE_RETAINED;
    }
    return r;
}
static int op_request(void *v,uint64_t deadline)
{
    (void)v;
    enum a733_ce_result r=a733_ce_request(&ce.engine,deadline);
    ce.detail=(ce.engine.fail_line&0xfffu)|((unsigned)r&7u)<<16;
    return r==A733_CE_PENDING?1:r==A733_CE_BUSY?0:-1;
}
static int op_poll(void *v,uint8_t block[A733_CE_PROBE_BYTES])
{
    (void)v;
    enum a733_ce_result r=poll_engine(block);
    /* For the record if this poll is the last: the controller's first failing source line (bits 11:0), its stage (14:12),
     * its fault flag (15), this result (18:16), the status word's task bits (20:19) and the error word's low bits (23:21). */
    ce.detail=(ce.engine.fail_line&0xfffu)|((unsigned)ce.engine.stage&7u)<<12|(ce.engine.fault?1u<<15:0)|
        ((unsigned)r&7u)<<16|((ce.engine.status_ns>>4)&3u)<<19|(ce.engine.error_ns&7u)<<21;
    return r==A733_CE_RANDOM?1:(r==A733_CE_PENDING||r==A733_CE_BUSY)?0:-1;
}
/* Capture the CE engine and reservoir state at the controller's first fault, before its containment and token release. */
void a733_ce_retained_note(const struct a733_ce *p,unsigned line,const void *here)
{
    if(p!=&ce.engine)return;
    const unsigned fail_line=(p->fail_line?p->fail_line:line)&0xfffu;
    const uint32_t aux=((uint32_t)p->stage&7u)|(((uint32_t)p->operation&3u)<<3)|
        (pool.requested?1u<<5:0u)|
        (p->last_now>=p->deadline?1u<<6:0u)|
        (((pool.count/A733_CE_PROBE_BYTES)&0xfu)<<7)|
        (ce.retired?1u<<11:0u)|
        (atomic_load_explicit(&providers.shared.clocks.failed,memory_order_acquire)?1u<<12:0u)|
        (ce.finished?1u<<13:0u);
    const uint32_t value=(p->status_ns&0xffffu)|((p->error_ns&0xffffu)<<16);
    os_quiesce_record(&ce_quiesce,p->fault_order,SUNSTONE_CRUMB_FAIL_CE<<12|fail_line|aux<<16|SUNSTONE_CRUMB_CE_ENGINE,value,here);
}
/* A failure after the engine exists is the controller's fault (a733_ce_fault): noted once, the CE block reset and
 * gated, its clock token released. Before the engine exists the bring-up is complete and consistent (or handled by the
 * clock code itself), no task has started and nothing is retained, so the failure needs only its record. */
static void op_retain(void *v)
{
    (void)v;
    (void)a733_ce_events_disarm(&ce.events);
    if(ce.token.id&&ce.engine.initialized)(void)a733_ce_fault(&ce.engine);
}
/* The failing step's own detail for the record. Bring-up: the clock provision's first failing source line (bits 11:0)
 * and the admission denial (bits 20:12). Allocation: the step that failed (bits 3:0: 1 no ledger, 2 alloc, 3 prepare,
 * 4 handoff) and the negative umem status (bits 11:4). Request and poll: see op_poll. */
static unsigned op_detail(void *v){(void)v;return ce.detail;}

static void probe_start(void)
{
    if(ce.started)return;
    ce.started=1;
    const struct a733_ce_probe_ops ops={.ctx=&ce,
        .now_us=SS_STACK_BIND(a733_ce_probe_ops.now_us, now),
        .read=SS_STACK_BIND(a733_ce_probe_ops.read, a733_ce_native_read),
        .bring_up=SS_STACK_BIND(a733_ce_probe_ops.bring_up, op_bring_up),
        .alloc=SS_STACK_BIND(a733_ce_probe_ops.alloc, op_alloc),
        .configure=SS_STACK_BIND(a733_ce_probe_ops.configure, op_configure),
        .request=SS_STACK_BIND(a733_ce_probe_ops.request, op_request),
        .poll=SS_STACK_BIND(a733_ce_probe_ops.poll, op_poll),
        .retain=SS_STACK_BIND(a733_ce_probe_ops.retain, op_retain),
        .detail=SS_STACK_BIND(a733_ce_probe_ops.detail, op_detail)};
    a733_ce_probe_init(&ce.probe,&ops);
}
static void probe_step(void)
{
    if(!ce.started||ce.finished||ce.retired)return;
    int r=a733_ce_probe_step(&ce.probe);
    if(r<0){
        /* A bring-up failure after admission names the clock step and the CE words (group CE, include/sunstone_crumb.h);
         * the record survives the watchdog that follows a retained write. Any other failure names the failing stage. */
        if((ce.probe.record.failure_stage&0xffu)==A733_CE_PROBE_CLOCKED&&ce.clock.fail_line&&!ce.denied)
            (void)os_quiesce_fault_at(&ce_quiesce,ce.clock.fault_order,SUNSTONE_CRUMB_FAIL_CE<<12|(ce.clock.fail_line&0xfffu)|a733_ce_clock_fail_aux(&ce.clock)<<16,
                ce.clock.seen_mbus,(const void *)(uintptr_t)ce.clock.entry_mbus);
        else (void)os_quiesce_fault_at(&ce_quiesce,ce.clock.fault_order,SUNSTONE_CRUMB_FAIL_SITE(BOARD)|SUNSTONE_CRUMB_FAIL_RETURN,
            ce.probe.record.failure_stage,__builtin_return_address(0));
    }
    if(r)ce.finished=1;
}

/* Owner task only: one bounded step of the bring-up (the probe and its one 32-byte task), then of the refills. */
static void entropy_step(void)
{
    if(!ce.started||pool.failed||ce.retired)return;
    if(!ce.finished){probe_step();if(ce.finished&&ce.probe.record.failed)pool.failed=1;return;}
    if(ce.probe.record.failed)return;
    uint64_t t;
    if(now(&ce,&t)!=1)return;
    if(!pool.requested&&pool.count+A733_CE_PROBE_BYTES<=sizeof(pool.bytes)){
        enum a733_ce_result r=a733_ce_request(&ce.engine,t+A733_CE_PROBE_STEP_LIMIT_US);
        if(r==A733_CE_PENDING)pool.requested=1;else if(r!=A733_CE_BUSY)pool.failed=1;
    }else if(pool.requested){
        uint8_t block[A733_CE_PROBE_BYTES];
        enum a733_ce_result r=poll_engine(block);
        if(r==A733_CE_RANDOM){
            taskENTER_CRITICAL();
            if(!pool.failed){for(unsigned i=0;i<sizeof(block);++i)pool.bytes[pool.count+i]=block[i];pool.count+=A733_CE_PROBE_BYTES;}
            taskEXIT_CRITICAL();
            for(unsigned i=0;i<sizeof(block);++i)((volatile uint8_t *)block)[i]=0;
            pool.requested=0;
        }else if(r!=A733_CE_PENDING&&r!=A733_CE_BUSY){(void)a733_ce_events_disarm(&ce.events);pool.failed=1;}
    }
}
/* Owner task only: 1 when a step is ready now; 0 to wait, with *until bounded by the CE task's deadline or the RWP retry
 * while the engine works, or left as it is when there is nothing to do; -1 on a GIC or engine fault. */
static int entropy_prepare(uint64_t *until)
{
    if(!ce.started||ce.retired||pool.failed||(ce.finished&&ce.probe.record.failed))return 0;
    if(ce.rwp_retry){
        ce.rwp_retry=0;
        uint64_t t=sunstone_deadline_now_us();
        if(t>UINT64_MAX-50u)return -1;
        if(t+50u<*until)*until=t+50u;
        return 0;
    }
    if(!ce.finished){
        if(ce.probe.stage==A733_CE_PROBE_REQUESTED&&a733_ce_waiting(&ce.engine))
            return a733_ce_events_prepare(&ce.events,until);
        return 1;
    }
    if(pool.requested){
        if(a733_ce_waiting(&ce.engine))return a733_ce_events_prepare(&ce.events,until);
        return 1;
    }
    return pool.count+A733_CE_PROBE_BYTES<=sizeof(pool.bytes);
}
static void notify_waiters(void)
{
    for(unsigned i=0;i<CE_WAITERS;++i){
        TaskHandle_t w=__atomic_load_n(&service.waiters[i],__ATOMIC_ACQUIRE);
        if(w)xTaskNotifyGive(w);
    }
}
/* Zero the reservoir and the blocks in flight, and clean them to DRAM: the bytes seeded nonces and keys. */
static void entropy_wipe(void)
{
    taskENTER_CRITICAL();
    volatile uint8_t *b=pool.bytes;
    for(unsigned i=0;i<sizeof(pool.bytes);++i)b[i]=0;
    pool.count=0;pool.failed=1;
    taskEXIT_CRITICAL();
    clean(pool.bytes,sizeof(pool.bytes));
}
void os_ce_irq(void){a733_ce_events_irq(&ce.events);}
struct os_owner os_ce_app_calls;
struct a733_ce *os_ce_engine(void){return &ce.engine;}
struct a733_ce_events *os_ce_events(void){return &ce.events;}
int os_ce_closing(void){return os_quiesce_requested(&ce_quiesce);}
int os_ce_engine_usable(void){return ce.finished&&!ce.probe.record.failed&&!ce.retired&&a733_ce_idle(&ce.engine);}
int os_ce_app_open(void)
{
    if(!service.owner)return 0;
    os_ce_app_calls.task=service.owner;
    if(!atomic_exchange_explicit(&service.wanted,1,memory_order_acq_rel))(void)os_service_open(OS_SERVICE_CE);
    return 1;
}
int os_ce_entropy_want(TaskHandle_t waiter)
{
    if(!service.owner||!waiter)return 0;
    unsigned i=0;
    for(;i<CE_WAITERS;++i){
        TaskHandle_t empty=NULL;
        if(__atomic_compare_exchange_n(&service.waiters[i],&empty,waiter,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)||empty==waiter)break;
    }
    if(i==CE_WAITERS)return 0;
    if(!atomic_exchange_explicit(&service.wanted,1,memory_order_acq_rel)){
        (void)os_service_open(OS_SERVICE_CE);
        xTaskNotifyGive(service.owner);
    }
    return 1;
}
int os_ce_entropy_ready(void){return ce.finished&&!ce.probe.record.failed&&!pool.failed&&pool.count>=128;}
void os_ce_entropy_stats(unsigned *blocks,unsigned *irqs,unsigned *wait_wakes,unsigned *wait_deadline_wakes)
{
    if(blocks)*blocks=ce.blocks;
    if(irqs)*irqs=atomic_load_explicit(&ce.events.interrupts,memory_order_relaxed);
    if(wait_wakes)*wait_wakes=ce.wait_wakes;
    if(wait_deadline_wakes)*wait_deadline_wakes=ce.wait_deadline_wakes;
}
int os_ce_entropy_failed(void){return pool.failed||(ce.finished&&ce.probe.record.failed);}
int os_ce_entropy_bytes(void *context,uint8_t *out,size_t n)
{
    (void)context;
    int taken=0;
    taskENTER_CRITICAL();
    if(out&&n&&n<=pool.count&&!pool.failed){
        for(size_t i=0;i<n;++i)out[i]=pool.bytes[i];
        for(size_t i=0;i+n<pool.count;++i)pool.bytes[i]=pool.bytes[i+n];
        for(size_t i=pool.count-n;i<pool.count;++i)((volatile uint8_t *)pool.bytes)[i]=0;
        pool.count-=(unsigned)n;taken=1;
    }
    taskEXIT_CRITICAL();
    if(taken&&service.owner)xTaskNotifyGive(service.owner); /* room for a refill */
    return taken;
}

/* The CE's retirement in its quiesce step, on the owner task like every other CE step, after the reservoir is wiped. A TRNG task still in flight (a reservoir refill, or the
 * bring-up's own task) is polled to completion and its block zeroed; the controller must then be idle (a733_ce_idle).
 * The CE is taken down by the reverse of its bring-up (a733_ce_clock_retire: reset held, gates and the MBUS gate
 * closed, read back), its clock token released, and the descriptor page, which held the last random blocks, returned
 * from the device, zeroed, cleaned and freed to the ledger. A bring-up refused before any write changed no register:
 * only its token is released. 1: retired, or the CE never started. 0: a task is still in flight, or the register lock
 * is busy, before the deadline. Negative: the CE stays retained, and the value names the unmet step for the 0x905
 * fault (1 the clock, 2 the deadline, 3 the engine faulted or the task failed, 4 the engine not idle, 5 the clock
 * refused after a write, 6 the token, 7 the page, 8 INTID 200 retirement). */
static int os_ce_retire_step(uint64_t deadline_us)
{
    if(ce.retired||!ce.started){ce.retired=1;return 1;}
    uint64_t t;
    if(now(&ce,&t)!=1)return -1;
    if(ce.engine.initialized&&!a733_ce_idle(&ce.engine)){
        if(ce.engine.fault){(void)a733_ce_events_disarm(&ce.events);return -3;}
        uint8_t block[A733_CE_PROBE_BYTES];
        enum a733_ce_result r=a733_ce_poll(&ce.engine,block);
        for(unsigned i=0;i<sizeof(block);++i)((volatile uint8_t *)block)[i]=0;
        if(r==A733_CE_PENDING||r==A733_CE_BUSY){
            if(t<deadline_us)return 0;
            (void)a733_ce_events_disarm(&ce.events);
            return -2;
        }
        if(r!=A733_CE_RANDOM){(void)a733_ce_events_disarm(&ce.events);return -3;}
        pool.requested=0;
        if(!a733_ce_idle(&ce.engine)){(void)a733_ce_events_disarm(&ce.events);return -4;}
    }
    /* Retire INTID 200 (masked, inactive, pending cleared, secure INTID 201 masked) before gating CE clocks. */
    {
        int irq=a733_ce_events_retire(&ce.events);
        if(irq<0)return -8;
        if(!irq)return t<deadline_us?0:-2;
    }
    if(ce.clock.state==A733_CE_CLOCK_READY){
        if(!a733_ce_clock_retire(&ce.clock)){
            if(ce.clock.state!=A733_CE_CLOCK_READY)return -5;
            return t<deadline_us?0:-2;
        }
    }else if(ce.clock.state==A733_CE_CLOCK_RETAINED&&(ce.clock.writes||ce.clock.held))return -5;
    else if(ce.clock.state==A733_CE_CLOCK_ATTEMPTING)return -5;
    if(ce.token.id){
        enum a733_clock_result r=a733_clock_release(&providers.shared.clocks,&ce.token,deadline_us);
        if(r!=A733_CLOCK_OK)return -6;
        memset(&ce.token,0,sizeof(ce.token));
    }
    if(ce.buffer.generation){
        struct umem *ledger=os_large_umem();
        if(!ledger)return -7;
        if(ce.buffer_state){
            if(umem_handoff(ledger,&ce.buffer,UMEM_DEVICE,UMEM_CPU,NULL,0)!=UMEM_OK)return -7;
            ce.buffer_state=0;
        }
        volatile uint8_t *page=(volatile uint8_t *)(uintptr_t)ce.buffer.base;
        for(unsigned i=0;i<4096;++i)page[i]=0;
        clean((const void *)(uintptr_t)ce.buffer.base,4096);
        if(umem_free(ledger,&ce.buffer)!=UMEM_OK)return -7;
        memset(&ce.buffer,0,sizeof(ce.buffer));ce.memory=NULL;ce.physical=0;
    }
    ce.retired=1;return 1;
}

/* The CE's own return: the owner wipes the reservoir, then retires the engine. A fault's value is 0x905 with the unmet
 * retirement step (os_ce_retire_step) in bits 31:16, the value the radio's return recorded when it retired the CE. */
static enum os_quiesce_result ce_quiesce_step(struct os_quiesce *q)
{
    if(os_quiesce_result(q)==OS_QUIESCE_PENDING&&service.owner)xTaskNotifyGive(service.owner);
    return os_quiesce_result(q);
}
static struct os_quiesce ce_quiesce={.owner=OS_QUIESCE_CE,.order=OS_QUIESCE_DEVICES,.step=ce_quiesce_step,
    .device=OS_QUIESCE_DEVICE(OS_SERVICE_CE)};
/* As entropy_prepare's RWP retry: the register lock or the GIC's RWP is busy, and neither has an interrupt. */
#define RETIRE_RETRY_US 50u
/* The owner can no longer run: the consumers go without, and every application call, queued now or later, fails at
 * once instead of waiting on an owner that will not serve it. */
static _Noreturn void ended(void)
{
    pool.failed=1;notify_waiters();
    for(;;){
        for(struct os_owner_call *c;(c=os_owner_take(&os_ce_app_calls));)os_owner_finish(c,-1);
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    }
}
static void ce_owner(void *unused)
{
    (void)unused;
    if(sunstone_deadline_register()!=1)ended();
    unsigned wiped=0;
    for(;;){
        uint64_t until=OS_NO_DEADLINE_US;
        if(os_quiesce_requested(&ce_quiesce)){
            if(os_quiesce_result(&ce_quiesce)!=OS_QUIESCE_PENDING){(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);continue;}
            if(!wiped){entropy_wipe();wiped=1;notify_waiters();}
            const int r=os_ce_retire_step(os_stop_deadline_us());
            if(r>0){os_quiesce_complete(&ce_quiesce);continue;}
            if(r<0){(void)os_quiesce_fault(&ce_quiesce,SUNSTONE_CRUMB_FAIL_BOARD<<12|0x905u,0x905u|(uint32_t)-r<<16,SUNSTONE_CRUMB_HERE());continue;}
            const uint64_t t=sunstone_deadline_now_us();
            if(t<UINT64_MAX-RETIRE_RETRY_US&&t+RETIRE_RETRY_US<until)until=t+RETIRE_RETRY_US;
        }else if(atomic_load_explicit(&service.wanted,memory_order_acquire)){
            if(!ce.started)probe_start();
            const unsigned before=pool.count,failed=(unsigned)os_ce_entropy_failed();
            entropy_step();
            if(pool.count!=before||(unsigned)os_ce_entropy_failed()!=failed)notify_waiters();
            /* The open's result: the reservoir filled, or the engine did not come up (the consumers go without). */
            if(os_ce_entropy_failed())os_service_absent(OS_SERVICE_CE);
            else if(!os_service_running(OS_SERVICE_CE)&&os_ce_entropy_ready())os_service_ready(OS_SERVICE_CE);
            /* Applications' calls run between refills, and fail once the engine has (apps/os/ce-app.c). */
            if(os_ce_app_calls.head&&(os_ce_entropy_failed()||(ce.finished&&!pool.requested))){
                (void)os_ce_app_serve_one();continue;}
            const int ready=entropy_prepare(&until);
            if(ready<0){(void)a733_ce_events_disarm(&ce.events);pool.failed=1;notify_waiters();}
            else if(ready)continue;
        }
        if(sunstone_deadline_now_us()>=until){(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);continue;}
        const int waited=sunstone_deadline_wait_until(until);
        if(waited==SUNSTONE_DEADLINE_ERROR)ended();
        if(ce.started&&!ce.retired&&a733_ce_waiting(&ce.engine)){++ce.wait_wakes;if(waited==SUNSTONE_DEADLINE_EXPIRED)++ce.wait_deadline_wakes;}
    }
}
int os_ce_pins(struct a733_pin_handoff *pins){return pins!=NULL;}
int os_ce_start(void)
{
    SS_STACK_TARGET(os_quiesce.step, ce_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&ce_quiesce))return 0;
    /* Core 0, where INTID 200 is routed: a733_ce_events_begin requires the owner on the route's core. */
    service.owner=os_guarded_task_create_affinity(ce_owner,"os-ce",2048,NULL,4,&service.tcb,1);
    return service.owner!=NULL;
}
