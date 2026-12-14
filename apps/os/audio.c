/* I2S microphone capture stream of the integrated OS image (docs/os-image.md,
 * apps/os/audio-stream.h). The stream task drives the DMA service's I2S0
 * receive stream with the I2S image's composition (apps/i2s/main.c) and
 * client protocol (apps/i2s/client.c): it copies each completed DMA period
 * once into the next free slot of the client's ring, returns the period, and
 * at a stop cancels and waits until the service reports CANCELED with its
 * reservations held. Before the next run it reaps and closes the stream, then
 * opens it again. Session return also retires the DMA worker and parent. A
 * refusal during return records an owner fault and retains uncertain resources;
 * ordinary capture failures preserve the lifetime's existing failure path. */
#include "sunstone_accel_obs.h"
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "os-task.h"
#include "a733_rt_partition.h"
#include "sunstone_task_capacity.h"
#include "cpu-return.h"
#include "quiesce.h"
#include "../board/application.h"
#include "a733_audio_leases.h"
#include "a733_i2s_platform_native.h"
#include "a733_dma_pool_session.h"
#include "device-memory.h"
#include "dma_address_width.h"
#include "dma_service_i2s_irq.h"
#include "a733_mapping_check.h"
#include "a733_task_context.h"
#include "boot.h"
#include "umem.h"
#include "sunstone_crumb.h"
#include "sunstone_deadline.h"
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
#include "a733_mmio.h"
#endif
#include "application.h"
#include "owner-memory.h"
#include "capture.h"
#include <string.h>
struct umem *os_large_umem(void);
_Static_assert(OS_AUDIO_DMA_ESTABLISHED(A733_LIFETIME_RETURN)==A733_DMA_HANDOFF_REQUIRED,"returning DMA handoff");
_Static_assert(OS_AUDIO_DMA_ESTABLISHED(A733_LIFETIME_RESIDENT)==A733_DMA_HANDOFF_REQUIRED,"resident DMA handoff");
_Static_assert(OS_AUDIO_DMA_ESTABLISHED(A733_LIFETIME_SUPERVISED)==A733_DMA_HANDOFF_SUPERVISED,"supervised DMA handoff");
_Static_assert(A733_DMA0_INTID==143,"OS interrupt table DMA0 entry");
/* DMA slots are independent of the client's delivery ring. */
enum { PERIODS=4 };
/* The board's wire: AUDIO1 DIV5 / 25 and two 32-bit slots, mono in slot 0. */
enum { MODULE_HZ=24576000, SLOT_BITS=32, OPERATION_US=10000 };
enum { PREPARE, POOL, IDLE, OPEN, OPENING, SUBMIT, GET, CHECK, PUT, CANCEL, DRAIN,
       REAP, CLOSE, CLOSING, RETURN_POOL, RETURN_PARENT, RETURN_DONE };
/* The stream's state, with the DMA pool session and the task stack, comes from the unified ledger when
 * a session first opens the stream: an image whose session does not grant the I2S service holds none of it. */
static struct os_audio_state {
    struct a733_dma_handoff dma;
    struct a733_audio_leases leases;
    struct a733_audio_parent parent;
    struct a733_i2s_platform binding;
    struct dma_service_i2s_stream_profile stream;
    struct a733_dma_pool_config config;
    struct a733_dma_pool_session pool;
    struct dma_service_i2s_irq irq;
    StaticTask_t task;TaskHandle_t handle;
    atomic_uint failed,ready;
    struct os_audio_stream_config client;
    unsigned period_frames;
    uint64_t period_budget_us;
    /* Runs: the client advances requested to start and sets halted to the
     * current run to stop it; the stream task publishes stopped once the DMA
     * has drained. Both equal: no run is active. */
    atomic_uint requested,halted,stopped;
    /* Ring: the stream task publishes written after the period's slot and
     * descriptor; the client publishes released. Each run's first period
     * takes slot 0: the stream task keeps that run's first index in first,
     * the client in base. read is the client's own. */
    _Atomic uint64_t written,released;
    uint64_t read,base;
    struct os_audio_period *ring;
    /* Stream task only. */
    unsigned stage,run,reap,await_event;
    uint8_t *capture_pcm;
    size_t capture_capacity,capture_bytes;
    uint32_t capture_samples,capture_sequence;
    uint64_t capture_first;
    unsigned capturing;
    atomic_uint capture_milestone;
    atomic_uint_fast64_t events;
    uint64_t request_event,await_sequence;
    uint64_t pending,held,first,frames;
    struct dma_service_reply reply;
    uint64_t return_deadline;
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
    struct audio_io_sample {uintptr_t address;uint32_t value;unsigned kind;} last_io;
#endif
} *audio;
/* One client posts scalar requests. The EL1 owner keeps buffer authority
 * and stream indices in audio, which the application's tables exclude. */
enum { CAPTURE_EMPTY,CAPTURE_FILL,CAPTURE_OPEN,CAPTURE_READY,CAPTURE_REFUSED };
enum { MILE_BOOT,MILE_POOL_READY,MILE_CONFIGURED,MILE_ACTIVE,MILE_PERIOD,MILE_STOPPED };
static struct {
    atomic_uint open,request,done;
    atomic_uint rate_channels;
    _Atomic uint64_t frame_bounds;
    _Atomic(TaskHandle_t) waiter;
    uint8_t *pcm;
    size_t bytes;
} capture_app;
static TaskHandle_t capture_task;
static int capture_step(void);
SS_LINKED_TASKS(audio, audio->task);
/* The capture and RAM-copy entries share the DMA pool's one boot session. */
SS_LINKED_TASKS(dma_boot, audio->pool.bootstrap_state);
SS_LINKED_TASKS(dma_service, audio->pool.service.worker_state);
/* Optional post-return telemetry, written only by the audio owner. */
struct { uint64_t waits,wakes,idle_us,idle_notifications,idle_timeouts,deadline_expiries; }
    os_audio_wake_record;
static enum os_quiesce_result audio_quiesce_step(struct os_quiesce *);
static struct os_quiesce audio_quiesce={.owner=OS_QUIESCE_AUDIO,
    .order=OS_QUIESCE_DEVICES,.step=audio_quiesce_step};
static enum os_quiesce_result audio_quiesce_step(struct os_quiesce *q)
{
    if(os_quiesce_result(q)==OS_QUIESCE_DONE)return OS_QUIESCE_DONE;
    if(audio&&audio->handle)xTaskNotifyGive(audio->handle);
    return os_quiesce_result(q);
}
static int live(void){return board_live(NULL)&&!atomic_load_explicit(&audio->failed,memory_order_acquire);}
static void audio_event(void *cookie,unsigned event)
{
    if(cookie!=audio)return;
    if(event&DMA_SERVICE_PROGRESS_EVENT)atomic_fetch_add_explicit(&audio->events,1,memory_order_release);
    if(audio->handle)xTaskNotifyGive(audio->handle);
}
static void await_event(void)
{audio->await_sequence=audio->request_event;audio->await_event=1;}
enum { FAIL_STEP=1,FAIL_LIVE,FAIL_DMA };
static void fail_with(unsigned stage,unsigned cause,uint32_t detail,const void *where)
{
    const unsigned milestone=atomic_load_explicit(&audio->capture_milestone,memory_order_acquire);
    const uint32_t site=SUNSTONE_CRUMB_FAIL_BOARD<<12|(0xa20u|stage)|cause<<16|milestone<<19;
    atomic_store_explicit(&audio->failed,1,memory_order_release);
    if(!os_quiesce_fault(&audio_quiesce,site,detail,where)){
        board_fail_note(site|SUNSTONE_CRUMB_FAIL_RETURN,detail,where);
        board_fail(NULL);
    }
}
static void fail(void)
{fail_with(audio->stage,FAIL_STEP,(uint32_t)audio->reply.phase<<16|audio->reply.result,SUNSTONE_CRUMB_HERE());}
static _Noreturn void dma_fatal(void *unused)
{
    (void)unused;
    /* The DMA worker or bootstrap owns this path. Its pool publication is
     * safe to sample without reading the audio owner's current stream stage. */
    fail_with(31,FAIL_DMA,atomic_load_explicit(&audio->pool.state,memory_order_acquire),SUNSTONE_CRUMB_HERE());
    if(os_cpu_return_failing()||os_quiesce_requested(&audio_quiesce))
        for(;;)vTaskSuspend(NULL);
    platform_panic("OS retained DMA",1);
}
/* The parent starts on the client task. The DMA worker owns the backend until
 * its retirement publication proves its final access, then the client retires
 * the parent. No second ownership flag can bypass that publication. */
static int worker(void)
{return live()&&xTaskGetCurrentTaskHandle()==
    (atomic_load_explicit(&audio->ready,memory_order_acquire)&&!dma_service_retired(&audio->pool.service)?
        audio->pool.service.worker:audio->handle);}
static int now(void *v,uint64_t *out)
{
    if(v!=audio||!worker()||!a733_counter_clock_now(&providers.shared.counter,out))return 0;
    uint64_t limit=os_stop_requested()?os_stop_deadline_us():0;
    return !limit||*out<limit;
}
static int enter(void *v,uint64_t d)
{
    if(v!=audio||!worker())return 0;
    struct a733_platform_locks *locks=&providers.shared.locks;
    if(!locks->initialized||!a733_task_context_any_no_el_check()||
       (atomic_load_explicit(&locks->retained,memory_order_acquire)&(1u<<A733_PLATFORM_REGISTER_LOCK))){fail();return 0;}
    TaskHandle_t self=xTaskGetCurrentTaskHandle();
    for(unsigned i=0;i<A733_PLATFORM_LOCK_COUNT;++i)
        if(xSemaphoreGetMutexHolder(locks->mutex[i])==self){fail();return 0;}
    uint64_t t;
    if(!now(v,&t))return 0;
    if(os_stop_requested()){
        uint64_t limit=os_stop_deadline_us();
        if(!limit)return 0; /* The supervisor has not published its deadline. */
        if(d>limit)d=limit;
    }
    /* Only parent startup/retirement retries a busy acquisition. Steady stream
     * MMIO on the DMA worker treats refusal as a device fault and keeps its
     * existing finite operation deadline. */
    const uint64_t tick=(1000000u+configTICK_RATE_HZ-1u)/configTICK_RATE_HZ;
    uint64_t slice=t>UINT64_MAX-tick?UINT64_MAX:t+tick;
    if(self!=audio->handle||slice>d)slice=d;
    int held=a733_platform_lock_enter(locks,A733_PLATFORM_REGISTER_LOCK,slice);
    if(!held&&(atomic_load_explicit(&locks->retained,memory_order_acquire)&(1u<<A733_PLATFORM_REGISTER_LOCK)))fail();
    return held;
}
static void leave(void *v)
{configASSERT(v==audio);a733_platform_lock_leave(&providers.shared.locks,A733_PLATFORM_REGISTER_LOCK);}
static int mapped(uintptr_t a,int write)
{
    static const struct a733_mapping_rule readable={A733_MAPPING_READ,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_ANY}},0,1},
        writable={A733_MAPPING_WRITE,1,{{A733_MAIR_DEVICE_NGNRNE,A733_SH_ANY}},0,1};
    return a733_mapping_check(aarch64_device_translate,a,a,write?&writable:&readable);
}
static int read_reg(void *v,uintptr_t a,uint32_t *out)
{
    if(v!=audio||!worker())return 0;
    const int ok=mapped(a,0)&&a733_audio_native_read(NULL,a,out)==1;
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
    audio->last_io=(struct audio_io_sample){a,ok?*out:0,ok?1u:3u};
#endif
    return ok;
}
static int write_reg(void *v,uintptr_t a,uint32_t value)
{
    if(v!=audio||!worker())return 0;
    const int ok=mapped(a,1)&&a733_audio_native_write(NULL,a,value)==1;
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
    audio->last_io=(struct audio_io_sample){a,value,ok?2u:4u};
#endif
    return ok;
}
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
void a733_i2s_fault_observed(const struct a733_i2s_stream *s,uintptr_t caller)
{
    if(!audio||s->profile.cookie!=&audio->binding)return;
    const uintptr_t address=audio->last_io.address;
    unsigned bank=0,word=0;
    if(address>=0x02002000u&&address<0x02004000u){bank=1;word=(address-0x02002000u)/4;}
    if(address>=A733_I2S0_BASE&&address<A733_I2S0_BASE+0x78u){bank=2;word=(address-A733_I2S0_BASE)/4;}
    if(address==0x07090160u)bank=3;
    const unsigned aux=bank|audio->last_io.kind<<2|audio->binding.stage<<5;
    /* The native stream supplies the real failing return address. The
     * register value is the last sample already taken by the audio owner. */
    board_fail_note(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|word|aux<<16,
        audio->last_io.value,(const void *)caller);
}
#endif
/* One copied request at a time; 1 OK, 0 not yet answered or BUSY, -1 refused. */
static int request(enum dma_service_operation operation,uint64_t timeout,uint64_t period)
{
    if(!audio->pending){
        struct dma_service_request r={.operation=operation,.job=0,.timeout=timeout,.period_ticket=period};
        audio->request_event=atomic_load_explicit(&audio->events,memory_order_acquire);
        if(!dma_service_send(&audio->pool.service,&r,0,&audio->pending))return 0;
    }
    if(!dma_service_collect(&audio->pool.service,audio->pending,&audio->reply,0))return 0;
    audio->pending=0;
    if(audio->reply.result==DMA_SERVICE_BUSY)return 0;
    return audio->reply.result==DMA_SERVICE_OK?1:-1;
}
/* Client task only: one bounded step. 0 continue, -1 failed. */
static int step(void)
{
    int r;
    const int returning=os_quiesce_requested(&audio_quiesce);
    /* Replies and device changes have distinct publications. Consuming an old
     * reply notification cannot authorize another STATUS or PERIOD_GET. */
    if(audio->await_event&&audio->await_sequence==atomic_load_explicit(&audio->events,memory_order_acquire)&&!returning)
        return 0;
    audio->await_event=0;
    if(returning){
        if(!audio->return_deadline){
            audio->return_deadline=os_stop_deadline_us();
            if(!audio->return_deadline||a733_dma_pool_session_return_limit(&audio->pool,audio->return_deadline)!=1)return -1;
        }
        if(a733_smp_counter()/24>=audio->return_deadline)return -1;
        atomic_store_explicit(&audio->halted,atomic_load_explicit(&audio->requested,memory_order_acquire),memory_order_release);
        /* Startup has opened no local stream. The pool task completes its
         * admitted transaction within the shared deadline; the parent keeps
         * its current construction state for retirement. */
        if(audio->stage==PREPARE||audio->stage==POOL)audio->stage=RETURN_POOL;
    }
    switch(audio->stage){
    case PREPARE:{
        enum a733_i2s_resource_result p=a733_audio_parent_poll(&audio->parent);
        if(p==A733_I2S_RESOURCE_BUSY||p==A733_I2S_RESOURCE_PENDING)return 0;
        if(p!=A733_I2S_RESOURCE_READY||!a733_audio_parent_ready(&audio->parent))return -1;
        /* OPEN is queued only after this publication; from here only the DMA
         * worker enters the backend. */
        atomic_store_explicit(&audio->ready,1,memory_order_release);audio->stage=POOL;return 0;}
    case POOL:{
        unsigned state=atomic_load_explicit(&audio->pool.state,memory_order_acquire);
        if(state==A733_DMA_POOL_FAILED)return -1;
        if(state==A733_DMA_POOL_READY){audio->stage=IDLE;
            atomic_store_explicit(&audio->capture_milestone,MILE_POOL_READY,memory_order_release);}
        return 0;}
    case IDLE:{
        if(returning){audio->stage=audio->reap?REAP:RETURN_POOL;return 0;}
        unsigned run=atomic_load_explicit(&audio->requested,memory_order_acquire);
        if(run==audio->run)return 0;
        audio->run=run;
        /* Stopped before the stream task saw the start: nothing to capture. */
        if(atomic_load_explicit(&audio->halted,memory_order_acquire)==run){
            atomic_store_explicit(&audio->stopped,run,memory_order_release);return 0;}
        audio->first=atomic_load_explicit(&audio->written,memory_order_relaxed);
        audio->stage=audio->reap?REAP:OPEN;return 0;}
    case OPEN:
        if(returning&&!audio->pending){audio->stage=RETURN_POOL;return 0;}
        r=request(DMA_SERVICE_OPEN,100000,0);if(r<0)return -1;if(!r)return 0;
        audio->stage=OPENING;return 0;
    case OPENING:
        r=request(DMA_SERVICE_STATUS,0,0);if(r<0)return -1;if(!r)return 0;
        if(audio->reply.phase==DMA_SERVICE_OPENING){await_event();return 0;}
        if(audio->reply.phase!=DMA_SERVICE_READY)return -1;
        audio->frames=0;audio->held=0;audio->stage=SUBMIT;return 0;
    case SUBMIT:
        if(returning&&!audio->pending){audio->stage=CLOSE;return 0;}
        r=request(DMA_SERVICE_SUBMIT,audio->period_budget_us*(A733_SMP_COUNTER_HZ/1000000u),0);
        if(r<0)return -1;if(!r)return 0;
        audio->stage=GET;return 0;
    case GET:{
        if(!audio->pending&&atomic_load_explicit(&audio->halted,memory_order_acquire)==audio->run){
            audio->stage=CANCEL;return 0;}
        r=request(DMA_SERVICE_PERIOD_GET,0,0);if(r<0)return -1;
        /* No completed period: a stream that stopped by itself has failed. */
        if(!r){
            if(!audio->pending&&audio->reply.result==DMA_SERVICE_BUSY){
                if(audio->reply.phase!=DMA_SERVICE_RUNNING&&audio->reply.phase!=DMA_SERVICE_READY)return -1;
                await_event();
            }
            return 0;
        }
        struct a733_i2s_period p=audio->reply.period;
        if(p.kind!=(audio->client.cyclic?A733_I2S_CAPTURED_COPY:A733_I2S_CAPTURED)||
           p.slot>=PERIODS||p.frames!=audio->period_frames||!p.ticket||
           p.ticket<=audio->held||p.first_frame!=audio->frames||audio->frames>UINT64_MAX-p.frames||
           p.observed_before_us>p.observed_after_us)return -1;
        audio->frames+=p.frames;audio->held=p.ticket;audio->stage=PUT;
        /* The next slot is free once the client has released the period that
         * last used it; otherwise this period is dropped. */
        uint64_t n=atomic_load_explicit(&audio->written,memory_order_relaxed);
        if(n-atomic_load_explicit(&audio->released,memory_order_acquire)>=audio->client.periods)return 0;
        uint8_t *slot=audio->client.buffer+(size_t)((n-audio->first)%audio->client.periods)*audio->client.period_bytes;
        if(audio->client.cyclic){
            if(!dma_service_copy_period(&audio->pool.service,0,p.ticket,slot,audio->client.period_bytes))return -1;
        }else memcpy(slot,audio->pool.stream_mappings[p.slot].cpu,audio->client.period_bytes);
        if(audio->ring)audio->ring[(n-audio->first)%audio->client.periods]=(struct os_audio_period){
            slot,audio->client.period_bytes,p.frames,p.first_frame,p.observed_before_us,p.observed_after_us};
        if(n==audio->first)atomic_store_explicit(&audio->capture_milestone,MILE_PERIOD,memory_order_release);
        atomic_store_explicit(&audio->written,n+1,memory_order_release);
        return 0;}
    case CHECK:
        r=request(DMA_SERVICE_STATUS,0,0);if(r<0)return -1;if(!r)return 0;
        if(audio->reply.phase!=DMA_SERVICE_RUNNING&&audio->reply.phase!=DMA_SERVICE_READY)return -1;
        audio->stage=GET;return 0;
    case PUT:
        r=request(DMA_SERVICE_PERIOD_PUT,0,audio->held);if(r<0)return -1;if(!r)return 0;
        audio->stage=GET;return 0;
    case CANCEL:
        r=request(DMA_SERVICE_CANCEL,0,0);if(r<0)return -1;
        /* BUSY: the stream is no longer running; DRAIN reads its outcome. */
        if(!r&&(audio->pending||audio->reply.result!=DMA_SERVICE_BUSY))return 0;
        audio->stage=DRAIN;return 0;
    case DRAIN:
        r=request(DMA_SERVICE_STATUS,0,0);if(r<0)return -1;if(!r)return 0;
        if(audio->reply.phase==DMA_SERVICE_DRAINING){await_event();return 0;}
        if(audio->reply.phase==DMA_SERVICE_RUNNING){audio->stage=CANCEL;return 0;}
        if(audio->reply.phase!=DMA_SERVICE_RESULT||audio->reply.outcome!=DMA_SERVICE_CANCELED||
           !audio->reply.holds_buffers)return -1;
        audio->reap=1;audio->stage=IDLE;
        atomic_store_explicit(&audio->stopped,audio->run,memory_order_release);return 0;
    case REAP:
        r=request(DMA_SERVICE_REAP,0,0);if(r<0)return -1;if(!r)return 0;
        audio->reap=0;audio->stage=CLOSE;return 0;
    case CLOSE:
        r=request(DMA_SERVICE_CLOSE,100000,0);if(r<0)return -1;if(!r)return 0;
        audio->stage=CLOSING;return 0;
    case CLOSING:
        r=request(DMA_SERVICE_STATUS,0,0);if(r<0)return -1;if(!r)return 0;
        if(audio->reply.phase==DMA_SERVICE_CLOSING){await_event();return 0;}
        if(audio->reply.phase!=DMA_SERVICE_CLOSED)return -1;
        if(returning){audio->stage=RETURN_POOL;return 0;}
        audio->stage=OPEN;return 0;
    case RETURN_POOL:{
        unsigned state=atomic_load_explicit(&audio->pool.state,memory_order_acquire);
        if(state==A733_DMA_POOL_WAITING)return 0;
        if(state!=A733_DMA_POOL_READY)return -1;
        r=dma_service_quiesce(&audio->pool.service);if(r<=0)return r;
        r=a733_dma_pool_session_retire(&audio->pool);if(r<=0)return r;
        audio->stage=RETURN_PARENT;return 0;}
    case RETURN_PARENT:{
        enum a733_i2s_resource_result p=a733_audio_parent_retire(&audio->parent,audio->return_deadline);
        if(p==A733_I2S_RESOURCE_PENDING||p==A733_I2S_RESOURCE_BUSY)return 0;
        if(p!=A733_I2S_RESOURCE_READY)return -1;
        audio->stage=RETURN_DONE;os_quiesce_complete(&audio_quiesce);return 0;}
    case RETURN_DONE:return 0;
    default:return -1;
    }
}
/* One bounded pass of the client task. The DMA worker answers each request
 * within its next iteration, so a pass that ends with no unanswered request
 * reports resident progress; a stalled worker or a failed capture does not. */
static int pass(void)
{
    /* A failed capture parks with its request, leases and periods held. */
    if(atomic_load_explicit(&audio->failed,memory_order_acquire)||
       os_quiesce_result(&audio_quiesce)!=OS_QUIESCE_PENDING)return 0;
    unsigned stage=audio->stage,parent=audio->parent.stage,retire=audio->parent.retire_stage;
    uint64_t pending=audio->pending,wait=audio->parent.wait_since;
    if(!live()){
        uint32_t refusal=board_live_refusal();
        if(atomic_load_explicit(&audio->failed,memory_order_acquire))refusal|=UINT32_C(1)<<31;
        fail_with(stage,FAIL_LIVE,refusal,SUNSTONE_CRUMB_HERE());return 0;
    }
    const int capture_progress=audio->capture_pcm&&!os_stop_requested()&&
        !os_quiesce_requested(&audio_quiesce)&&capture_step();
    if(step()<0){fail();return 0;}
    if(!audio->pending)BOARD_PROGRESS(OS_SERVICE_AUDIO);
    return capture_progress||(!audio->await_event&&(stage!=audio->stage||pending!=audio->pending||parent!=audio->parent.stage||
        retire!=audio->parent.retire_stage||wait!=audio->parent.wait_since));
}
void os_audio_task(void *unused)
{
    (void)unused;
    if(!board_service_deadline_register(OS_SERVICE_AUDIO)){fail();vTaskSuspend(NULL);return;}
    for(;;){
        while(pass()){}
        if(atomic_load_explicit(&audio->failed,memory_order_acquire)||
           os_quiesce_result(&audio_quiesce)!=OS_QUIESCE_PENDING){vTaskSuspend(NULL);return;}
        uint64_t time=a733_smp_counter()/24;
        uint64_t budget=os_quiesce_requested(&audio_quiesce)?audio->return_deadline:board.session.deadline_us;
        if(!budget||time>=budget){fail();continue;}
        /* An idle stream has no operation to time out. GET can wait for
         * the duration of a declared DMA period. */
        const uint64_t progress=audio->stage==GET?audio->period_budget_us:1000000;
        if(!os_quiesce_requested(&audio_quiesce)&&audio->stage!=IDLE&&budget-time>progress)budget=time+progress;
        for(;;){
            uint64_t until=budget;
            if(audio->stage==PREPARE||audio->stage==RETURN_PARENT){
                uint64_t sample=a733_audio_parent_sample_at(&audio->parent);
                /* Clock-lease contention and gate propagation have no IRQ.
                 * Keep the existing 1 ms availability interval precisely. */
                if(sample<=time)sample=budget-time<1000?budget:time+1000;
                if(sample<until)until=sample;
            }
            if(time>=budget||!board_service_blocked_until(OS_SERVICE_AUDIO,budget)){fail();break;}
            const unsigned idle=audio->stage==IDLE&&!audio->pending;
            uint64_t began=a733_smp_counter()/24;
            ++os_audio_wake_record.waits;
            int result=sunstone_deadline_wait_until(until);
            ++os_audio_wake_record.wakes;
            if(result==SUNSTONE_DEADLINE_EXPIRED)++os_audio_wake_record.deadline_expiries;
            if(idle){
                os_audio_wake_record.idle_us+=a733_smp_counter()/24-began;
                if(result==SUNSTONE_DEADLINE_EXPIRED)++os_audio_wake_record.idle_timeouts;
                else if(result>=0)++os_audio_wake_record.idle_notifications;
            }
            if(result<0){fail();break;}
            int progressed=pass();
            if(progressed||atomic_load_explicit(&audio->failed,memory_order_acquire)||
               os_quiesce_result(&audio_quiesce)!=OS_QUIESCE_PENDING)break;
            time=a733_smp_counter()/24;
        }
    }
}
int os_audio_stream_start(void)
{
    /* A stream bound without a ring has nowhere to put a period until os_audio_stream_configure. */
    if(!live()||os_quiesce_requested(&audio_quiesce)||!audio->client.buffer)return -1;
    unsigned run=atomic_load_explicit(&audio->requested,memory_order_relaxed);
    if(atomic_load_explicit(&audio->stopped,memory_order_acquire)!=run)
        return atomic_load_explicit(&audio->halted,memory_order_relaxed)==run?0:1;
    /* No run is active, so written is final: release every earlier period. */
    uint64_t n=atomic_load_explicit(&audio->written,memory_order_acquire);
    audio->read=audio->base=n;atomic_store_explicit(&audio->released,n,memory_order_release);
    atomic_store_explicit(&audio->requested,run+1,memory_order_release);
    audio_event(audio,DMA_SERVICE_PROGRESS_EVENT);
    return live()?1:-1;
}
int os_audio_stream_read(struct os_audio_period *out)
{
    if(!live()||!out||!audio->ring)return -1;
    uint64_t n=atomic_load_explicit(&audio->written,memory_order_acquire);
    if(audio->read==n)return 0;
    *out=audio->ring[(audio->read-audio->base)%audio->client.periods];++audio->read;
    return 1;
}
int os_audio_stream_release(void)
{
    uint64_t n=atomic_load_explicit(&audio->released,memory_order_relaxed);
    if(n==audio->read)return -1;
    atomic_store_explicit(&audio->released,n+1,memory_order_release);return 1;
}
int os_audio_stream_stop(void)
{
    if(!live())return -1;
    unsigned run=atomic_load_explicit(&audio->requested,memory_order_relaxed);
    if(atomic_load_explicit(&audio->stopped,memory_order_acquire)==run)return 1;
    if(atomic_exchange_explicit(&audio->halted,run,memory_order_acq_rel)!=run)audio_event(audio,DMA_SERVICE_PROGRESS_EVENT);
    return 0;
}
void os_audio_irq(void){dma_service_i2s_irq_handler(&audio->irq);}
struct a733_dma_pool_session *os_audio_dma_pool(void){return audio&&audio->handle?&audio->pool:NULL;}
static int mask(void *cookie)
{
    struct dma_service_i2s_irq *irq=cookie;
    if(!a733_task_context_owner_el1(audio->pool.service.worker))return -1;
    for(unsigned i=0;i<A733_PLATFORM_LOCK_COUNT;++i)
        if(xSemaphoreGetMutexHolder(providers.shared.locks.mutex[i])==xTaskGetCurrentTaskHandle())return -1;
    const uint64_t end=os_stop_deadline_us();
    if(!end||a733_smp_counter()/24>=end)return -1;
    if(!sunstone_deadline_register())return -1;
    if(gicv3_spi_mask(&irq->spi)!=1)return -1;
    for(;;){
        if(a733_smp_counter()/24>=end)return -1;
        int r=gicv3_spi_masked(&irq->spi);
        if(r<0||a733_smp_counter()/24>=end)return -1;
        if(r==1){taskENTER_CRITICAL();irq->masked=1;taskEXIT_CRITICAL();return 1;}
        /* The worker closed admission and left every critical/register region
         * before this callback. GIC write propagation has no completion IRQ. */
        uint64_t time=a733_smp_counter()/24;
        if(time>=end||sunstone_deadline_wait_until(end-time<1000?end:time+1000)<0)return -1;
    }
}
int os_audio_task_privileged(void (*entry)(void *),void *context)
{return (!context&&entry==os_audio_task)||a733_dma_pool_task_privileged(entry,context)==pdTRUE;}
/* PB5, PB6 and PB8 join the board pin manager's authority. */
int os_audio_pins(struct a733_pin_handoff *pins)
{
    if(!pins||!os_session_admitted())return 0;
    if(!os_granted(OS_GRANT_AUDIO))return 1; /* the pins stay with the board pin manager */
    os_accel_event(OS_ACCEL_DMA, OS_ACCEL_ADMIT, 0);
    if(pins->authorized[A733_PIN_B]&((1u<<5)|(1u<<6)|(1u<<8)))return 0;
    pins->authorized[A733_PIN_B]|=(1u<<5)|(1u<<6)|(1u<<8);return 1;
}
/* A period contains whole DMA bursts and whole PCM frames. FIFO continuity
 * and buffer reuse are checked at each completion under the hardware guard. */
static int profile(const struct os_audio_stream_config *c,struct a733_i2s_format *f,unsigned *frames)
{
    const struct os_audio_format *format=&c->format;
    struct a733_i2s_plan plan;
    *f=(struct a733_i2s_format){MODULE_HZ,format->rate_hz,0,format->bits,SLOT_BITS,format->channels,0};
    if(format->reserved[0]||format->reserved[1]||!a733_i2s_plan(f,&plan)||!c->period_bytes||
       c->period_bytes>A733_DMA_MAX_SEGMENT_BYTES||c->period_bytes%plan.frame_bytes||c->period_bytes%(plan.dma_width*8)||
       (c->cyclic&&c->period_bytes%64))return 0;
    *frames=c->period_bytes/plan.frame_bytes;return 1;
}
static void set_client(const struct os_audio_stream_config *c,const struct a733_i2s_format *f,
                       unsigned frames,struct os_audio_period *records)
{
    const uint64_t wire=((uint64_t)frames*1000000+f->rate_hz-1)/f->rate_hz;
    /* Keep the owner's established operation allowance in addition to the
     * transfer time when one period alone can take longer. */
    const uint64_t budget=wire+OPERATION_US;
    audio->period_budget_us=budget>1000000?budget:1000000;
    audio->client=*c;audio->period_frames=frames;audio->stream.stream.format=*f;audio->ring=records;
}
/* The records occupy the end of the declared span after the PCM slots. */
static struct os_audio_period *ring(const struct os_audio_stream_config *c)
{
    if(!c->periods||!c->buffer||(uintptr_t)c->buffer%_Alignof(struct os_audio_period)||
       c->periods>SIZE_MAX/c->period_bytes)return NULL;
    const size_t minimum=os_audio_stream_buffer_bytes((size_t)c->periods*c->period_bytes,c->periods);
    const uintptr_t start=(uintptr_t)c->buffer;
    if(!minimum||c->buffer_bytes<minimum||c->buffer_bytes>UINTPTR_MAX-start||
       (start<(uintptr_t)(audio+1)&&(uintptr_t)audio<start+c->buffer_bytes))return NULL;
    uintptr_t end=(start+c->buffer_bytes)&~(uintptr_t)(_Alignof(struct os_audio_period)-1);
    return (struct os_audio_period *)(end-(size_t)c->periods*sizeof(struct os_audio_period));
}
/* Validate and publish the client's format and buffer together. */
static int configure(const struct os_audio_stream_config *c)
{
    struct a733_i2s_format f;
    unsigned frames;
    if(!c||audio->client.period_bytes||c->cyclic>1||!profile(c,&f,&frames))return 0;
    struct os_audio_period *records=ring(c);
    if(!records&&(c->buffer||c->periods||c->buffer_bytes))return 0;
    set_client(c,&f,frames,records);
    return 1;
}
int os_audio_stream_configure(const struct os_audio_stream_config *c)
{
    struct a733_i2s_format f;
    unsigned frames;
    if(!audio||!c||!live()||os_quiesce_requested(&audio_quiesce)||!audio->client.period_bytes||audio->client.buffer||
       atomic_load_explicit(&audio->requested,memory_order_acquire)||c->format.bits!=audio->client.format.bits||
       c->period_bytes!=audio->client.period_bytes||c->cyclic!=audio->client.cyclic||
       !profile(c,&f,&frames))return 0;
    struct os_audio_period *records=ring(c);
    if(!records)return 0;
    set_client(c,&f,frames,records);
    /* OPEN consumes this copy after the client publishes its first start. */
    audio->pool.service.jobs[0].stream.stream.format=f;
    return 1;
}
/* The state's pages, zeroed, from the ledger the application preparation set up. The DMA pool session accepts them as
 * its storage and refuses DMA transfers into them, as it does for the image. Serialized boot only: the start list runs
 * before the scheduler. */
static int allocate(void)
{
    if(audio)return 1;
    struct umem *ledger=os_large_umem();
    struct umem_request r={.bytes=(sizeof(*audio)+UMEM_PAGE-1)&~(UMEM_PAGE-1),.align=UMEM_PAGE,
                           .owner=UMEM_OWNER_KERNEL,.flags=UMEM_RAW,.policy=UMEM_WB};
    struct umem_buf b;
    if(!ledger||umem_alloc(ledger,&r,&b)!=UMEM_OK)return 0;
    memset((void *)(uintptr_t)b.base,0,sizeof(*audio));
    if(!a733_dma_pool_session_storage((const void *)(uintptr_t)b.base,(size_t)b.bytes))return 0;
    audio=(struct os_audio_state *)(uintptr_t)b.base;return 1;
}
int os_audio_capture_memory(void)
{
    if(!os_granted(OS_GRANT_AUDIO))return 1;
    const struct os_session *s=os_session_admitted();
    if(!s||!allocate())return 0;
    audio->capture_samples=s->audio.capture_samples;
    const size_t period=OS_AUDIO_CAPTURE_PERIOD_BYTES;
    /* Admit up to two s16 channels, including padding to the final period. */
    const size_t bytes=(size_t)audio->capture_samples*4;
    audio->capture_capacity=(bytes+period-1)&~(period-1);
    uint8_t *base=os_owner_memory(SS_CAPTURE_HEADROOM+audio->capture_capacity,0,OS_MEMORY_EL0_WRITE);
    if(!base)return 0;
    audio->capture_pcm=base+SS_CAPTURE_HEADROOM;
    return 1;
}
static void capture_notify(void)
{
    /* The application wait registry compares this hint with registered tasks
     * before sending a notification. It does not dereference the hint. */
    os_application_wake_task(atomic_load_explicit(&capture_app.waiter,memory_order_acquire));
}
static int capture_open(void)
{
    const unsigned format=atomic_load_explicit(&capture_app.rate_channels,memory_order_relaxed);
    const uint64_t bounds=atomic_load_explicit(&capture_app.frame_bounds,memory_order_relaxed);
    const struct ss_audio_format f={format&0xffffffu,format>>24,16,(uint32_t)bounds,(uint32_t)(bounds>>32)};
    if(audio->capture_bytes||f.channels<1||f.channels>2||!f.min_frames||
       audio->capture_samples<f.min_frames||audio->capture_samples>f.max_frames)return 0;
    const size_t bytes=(size_t)audio->capture_samples*f.channels*2;
    const uint32_t period=OS_AUDIO_CAPTURE_PERIOD_BYTES;
    const size_t periods=(bytes+period-1)/period;
    const struct os_audio_stream_config c={.format={f.rate_hz,(uint8_t)f.channels,16,{0}},.period_bytes=period,
        .periods=periods,.buffer=audio->capture_pcm,.buffer_bytes=audio->capture_capacity};
    struct a733_i2s_format wire;
    unsigned frames;
    if(!profile(&c,&wire,&frames)||periods>audio->capture_capacity/period)return 0;
    set_client(&c,&wire,frames,NULL);
    audio->pool.service.jobs[0].stream.stream.format=wire;
    audio->capture_bytes=bytes;
    atomic_store_explicit(&audio->capture_milestone,MILE_CONFIGURED,memory_order_release);
    capture_app.pcm=audio->capture_pcm;
    capture_app.bytes=bytes;
    return 1;
}
static int capture_step(void)
{
    if(audio->stage==IDLE&&atomic_load_explicit(&capture_app.open,memory_order_acquire)==CAPTURE_OPEN){
        int opened=capture_open();
        atomic_store_explicit(&capture_app.open,opened?CAPTURE_READY:CAPTURE_REFUSED,memory_order_release);
        capture_notify();
    }
    if(!audio->capture_bytes)return 0;
    if(!audio->capturing){
        const unsigned sequence=atomic_load_explicit(&capture_app.request,memory_order_acquire);
        if(sequence<=audio->capture_sequence)return 0;
        const uint64_t first=atomic_load_explicit(&audio->written,memory_order_acquire);
        if(os_audio_stream_start()!=1)return 0;
        audio->capture_first=first;
        audio->capture_sequence=sequence;
        audio->capturing=1;
        atomic_store_explicit(&audio->capture_milestone,MILE_ACTIVE,memory_order_release);
    }
    if(atomic_load_explicit(&audio->written,memory_order_acquire)-audio->capture_first<
        audio->client.periods||os_audio_stream_stop()!=1)return 0;
    audio->capturing=0;
    atomic_store_explicit(&audio->capture_milestone,MILE_STOPPED,memory_order_release);
    atomic_store_explicit(&capture_app.done,audio->capture_sequence,memory_order_release);
    capture_notify();
    return 1;
}
static int capture_open_done(void)
{return atomic_load_explicit(&capture_app.open,memory_order_acquire)>=CAPTURE_READY;}
int os_audio_capture_open(const struct ss_audio_format *f)
{
    const struct ss_grant *g=ss_grant();
    if(!capture_task||!g||!(g->devices&SS_DEVICE_AUDIO_I2S)||f->bits!=16||
       g->capture_frames<f->min_frames||g->capture_frames>f->max_frames)return -1;
    unsigned empty=CAPTURE_EMPTY;
    if(!atomic_compare_exchange_strong_explicit(&capture_app.open,&empty,CAPTURE_FILL,
        memory_order_acq_rel,memory_order_acquire))return -1;
    atomic_store_explicit(&capture_app.rate_channels,f->rate_hz|((unsigned)f->channels<<24),memory_order_relaxed);
    atomic_store_explicit(&capture_app.frame_bounds,(uint64_t)f->max_frames<<32|f->min_frames,memory_order_relaxed);
    atomic_store_explicit(&capture_app.waiter,xTaskGetCurrentTaskHandle(),memory_order_relaxed);
    atomic_store_explicit(&capture_app.open,CAPTURE_OPEN,memory_order_release);
    xTaskNotifyGive(capture_task);
    const uint64_t until=g->finish_by_us?g->finish_by_us:board.session.deadline_us;
    while(!capture_open_done()&&ss_live()==1&&a733_smp_counter()/24<until)
        if(os_application_wait_unless(until,capture_open_done)==SUNSTONE_DEADLINE_ERROR)break;
    unsigned state=atomic_load_explicit(&capture_app.open,memory_order_acquire);
    if(state==CAPTURE_REFUSED)atomic_store_explicit(&capture_app.open,CAPTURE_EMPTY,memory_order_release);
    return state==CAPTURE_READY?1:-1;
}
int os_audio_capture_read(uint32_t sequence,void **pcm,size_t *bytes)
{
    if(!capture_task||atomic_load_explicit(&capture_app.open,memory_order_acquire)!=CAPTURE_READY)return -1;
    unsigned requested=atomic_load_explicit(&capture_app.request,memory_order_relaxed);
    if(sequence<requested)return -1;
    if(sequence>requested){
        atomic_store_explicit(&capture_app.waiter,xTaskGetCurrentTaskHandle(),memory_order_relaxed);
        atomic_store_explicit(&capture_app.request,sequence,memory_order_release);
        xTaskNotifyGive(capture_task);
    }
    if(atomic_load_explicit(&capture_app.done,memory_order_acquire)!=sequence)return 0;
    *pcm=capture_app.pcm;*bytes=capture_app.bytes;
    return 1;
}

#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
__attribute__((used,retain)) const uint8_t os_audio_return_pin_profile[]={5,6,8};
#endif
int os_audio_stream_open(const struct os_audio_stream_config *c)
{
    const struct os_session *s=os_session_admitted();
    if(!s||!board_live(NULL)||!allocate()||audio->handle||!configure(c))return 0;
    SS_STACK_TARGET(os_quiesce.step, audio_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&audio_quiesce))return 0;
    const struct os_audio_session *a=&s->audio;
    /* The record's owner is the stream's: the I2S clock and pin owner. */
    uint64_t deadline=board.session.deadline_us,owner=a->dma.owner;
    uint16_t copies=0;void *copy_data=NULL;size_t copy_bytes=0;
    if(os_dma_owned()){
        /* DMA0 is the OS's (apps/os/dma-open.c): the stream takes channel 0 of the derived handoff, and the RAM-copy
         * service, which runs in every such session, its channel 1 in this pool, whose worker and interrupt then serve
         * both clients; apps/os/dma.c binds the application's task to it. */
        copies=OS_DMA_COPY_CHANNELS;
        if(!os_dma0_handoff(OS_DMA_STREAM_CHANNELS|copies,deadline,&audio->dma)||
           !os_dma_copy_data(&copy_data,&copy_bytes))return 0;
    }else{
        /* The returning I2S fixture: its EL3 step established this sealed session's DMA0 access
         * (apps/os/audio-return.c). The runner can reseed a template without restamping private DMA IDs. */
        audio->dma=(struct a733_dma_handoff){a->dma,a->dma_controller,a->dma_evidence,a->dma_established,
            a->dma_owned_channels,a->dma_service_channels};
        audio->dma.allowed.handoff=s->board.lease;
        audio->dma.evidence=s->board.lease;
        audio->dma.allowed.deadline_us=deadline;
    }
    audio->handle=os_guarded_task_create(os_audio_task,"os-audio",2048,NULL,4,&audio->task);
    if(!audio->handle)return 0;
    if(audio->capture_pcm)capture_task=audio->handle;
    struct a733_audio_operations backend={
        .enter=SS_STACK_BIND(a733_audio_leases.backend.enter, enter),
        .leave=SS_STACK_BIND(a733_audio_leases.backend.leave, leave),
        .now_us=SS_STACK_BIND(a733_audio_leases.backend.now_us, now),
        .read=SS_STACK_BIND(a733_audio_leases.backend.read, read_reg),
        .write=SS_STACK_BIND(a733_audio_leases.backend.write, write_reg),
    };
    struct a733_pin_request pins[3];
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
    const uint8_t *pb=os_audio_return_pin_profile;
#else
    static const uint8_t pb[3]={5,6,8};
#endif
    for(unsigned i=0;i<3;++i){
        pins[i]=(struct a733_pin_request){pb[i],
            {a->inherited[i][0],a->inherited[i][1],a->inherited[i][2]},{3,0,0}};
#ifdef SUNSTONE_A733_OS_AUDIO_RETURN
        struct a733_pin_fields f;
        if(!a733_pin_fields(pb[i],&f)||!mapped(f.mux_address,0)||!mapped(f.pull_address,0)||
           !mapped(f.drive_address,0))return 0;
        pins[i].expected=(struct a733_pin_config){
            (a733_mmio_read32_dsb_sy_both(f.mux_address)>>f.mux_shift)&15,
            (a733_mmio_read32_dsb_sy_both(f.pull_address)>>f.pull_shift)&3,
            (a733_mmio_read32_dsb_sy_both(f.drive_address)>>f.drive_shift)&15};
        /* With the board header empty, ground DIN with its internal bias.
         * The I2S pin owner restores the complete inherited configuration. */
        if(pb[i]==8)pins[i].desired.pull=2;
#endif
    }
    if(!a733_audio_leases_init(&audio->leases,&providers.shared.clocks,owner,&backend,audio)||
       !a733_audio_parent_init(&audio->parent,&audio->leases.operations,&audio->leases,a->audio_cold,deadline)||
       !a733_i2s_platform_stream_init(&audio->binding,&audio->parent,&providers.shared.pins,&audio->leases,
           owner,pins,3,A733_I2S_RECEIVE))return 0;
    audio->stream.stream=(struct a733_i2s_stream_profile){audio->stream.stream.format,
        a733_i2s_platform_stream_operations(),&audio->binding,A733_I2S_RECEIVE,OPERATION_US,c->cyclic,A733_I2S_ROUTE_I2S0,NULL,0};
    audio->config=(struct a733_dma_pool_config){&audio->dma,&providers.shared.counter,&providers.shared.clocks,
        &providers.shared.locks,240000,4096,5,a733_rt_effective_service_mask(),SS_STACK_BIND(a733_dma_pool_config.fatal, dma_fatal),audio,
        copies};
    /* Each stream channel owns one descriptor page and the declared periods. Cyclic receive also owns a private staging
     * period. Each RAM-copy channel owns one descriptor page here; its source and destination pages are dma.c's. */
    const size_t period_stride=(c->period_bytes+DEVICE_MEMORY_PAGE-1)&~(size_t)(DEVICE_MEMORY_PAGE-1);
    const size_t stream_bytes=(size_t)__builtin_popcount(audio->dma.service_channels&~copies)*
        (DEVICE_MEMORY_PAGE+PERIODS*period_stride)+(c->cyclic?period_stride:0)+
        (size_t)__builtin_popcount(copies)*DEVICE_MEMORY_PAGE;
    static struct device_memory_pool stream_pool;
    if(!os_device_pool_init(&stream_pool,stream_bytes,1,DEVICE_MEMORY_WRITE_BACK,A733_DMA0_DESCRIPTOR_LIMIT) ||
       !a733_dma_pool_session_backing(&stream_pool,copy_data,copy_bytes))return 0;
    /* The admitted lifetime chose the handoff's established facts (OS_AUDIO_DMA_ESTABLISHED); the pool takes the same. */
    if(!(os_lifetime()!=A733_LIFETIME_SUPERVISED?
         a733_dma_pool_session_stream_init(&audio->pool,&audio->config,&audio->stream,PERIODS,c->period_bytes):
         a733_dma_pool_session_stream_supervised_init(&audio->pool,&audio->config,&audio->stream,PERIODS,c->period_bytes)))
        return 0;
    return dma_service_bind(&audio->pool.service,0,audio->handle,1)&&
        dma_service_bind_event(&audio->pool.service,0,SS_STACK_BIND(dma_service_client.notify, audio_event),audio)&&
        dma_service_i2s_irq_bind(&audio->irq,&audio->pool.service,A733_SMP_COUNTER_HZ)&&
        dma_service_bind_retirement(&audio->pool.service,SS_STACK_BIND(dma_service.retirement_mask, mask),&audio->irq);
}
