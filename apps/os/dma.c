/* The RAM-copy service (include/sunstone_dma.h): a fixed catalogue on DMA0's channel 1 (OS_DMA_COPY_CHANNELS).
 * DMA0 has one owner per boot (platform/a733/a733_dma_pool.c), whose pool, worker and INTID 143 handler are
 * built before the scheduler and serve every channel: the I2S stream's channel 0 and this service's channel 1. That owner
 * is the audio service's pool (apps/os/audio.c), in every image, because the hardware gives the two clients one
 * controller, one interrupt line and one adoption. This service is the pool's second client: it keeps the copy buffers,
 * binds the application's main task to the copy job, and leaves the pool's interrupt and retirement to the audio
 * service. The copy channel needs nothing of the I2S stream: it works whether or not the stream is ever opened. */
#include "sunstone_accel_obs.h"
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "a733_rt_partition.h"
#include "application.h"
#include "board.h"
#include "a733_dma_pool.h"
#include "device-memory.h"
#include "dma_address_width.h"
#include "owner-memory.h"
#include "dma_service_i2s_irq.h"
#include "sunstone_dma.h"
#include "boot.h"
#include "quiesce.h"
#include "sunstone_crumb.h"
#include "cpu-return.h"
#include "a733_task_context.h"
#include "sunstone_deadline.h"

static struct {
    /* The pool (the audio service's), this service's job there, and whether its client closed the job. */
    struct a733_dma_pool *p;
    unsigned job,closed;
    void *data;size_t data_bytes;
    uint64_t ticket;
    unsigned operation;
    atomic_uint ready;
    atomic_uint_fast64_t events;
    uint64_t request_event,completion_event;
    unsigned awaiting_completion;
} dma;
static void client_event(void *cookie,unsigned event)
{
    if(cookie!=&dma)return;
    if(event&DMA_SERVICE_PROGRESS_EVENT)atomic_fetch_add_explicit(&dma.events,1,memory_order_release);
    os_application_wake_main();
}
static enum os_quiesce_result dma_quiesce_step(struct os_quiesce *q)
{
    if(atomic_load_explicit(&dma.ready,memory_order_acquire))return OS_QUIESCE_DONE;
    if(!dma.p)return OS_QUIESCE_DONE; /* no pool or no application: nothing started */
    unsigned state=atomic_load_explicit(&dma.p->state,memory_order_acquire);
    if(state==A733_DMA_POOL_WAITING)return OS_QUIESCE_PENDING;
    if(state==A733_DMA_POOL_READY){
        /* The audio service's stop retires the pool; this owner is done when the pool is. A failed stream never
         * retires it, so the pool then stays as it is and this owner reports it. */
        if(atomic_load_explicit(&dma.p->retired,memory_order_acquire)){
            atomic_store_explicit(&dma.ready,1,memory_order_release);return OS_QUIESCE_DONE;}
        if(!os_audio_failed())return OS_QUIESCE_PENDING;
    }
    (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x811,
        state|(atomic_load_explicit(&dma.p->service.quiesce_fault,memory_order_acquire)<<8),SUNSTONE_CRUMB_HERE());
    return OS_QUIESCE_FAULT;
}
static struct os_quiesce dma_quiesce={.owner=OS_QUIESCE_DMA,
    .order=OS_QUIESCE_DEVICES,.step=dma_quiesce_step};
int os_dma_pins(struct a733_pin_handoff *unused)
{(void)unused;return 1;}
int os_dma0_handoff(uint16_t service_channels,uint64_t deadline_us,struct a733_dma_handoff *out)
{
    if(!out||!service_channels)return 0;
    /* DMA0 as the EL3 step leaves it (apps/os/dma-open.c): open, every channel routed to the CPU and none to the MCU,
     * auto gate 4. The fabric is the board's, and this boot's generation is the handoff identity. */
    static const uint32_t fabric[3]=A733_BOARD_FABRIC,fabric_hz[3]=A733_BOARD_FABRIC_HZ;
    const uint64_t generation=os_boot()->generation;
    *out=(struct a733_dma_handoff){
        .allowed={.expected_cpu=OS_DMA0_CPU_ROUTE,.desired_cpu=OS_DMA0_CPU_ROUTE,.owner=OS_DMA0_OWNER,
                  .handoff=generation,.deadline_us=deadline_us,.cold=0},
        .controller=0x04601000,.evidence=generation,.established=OS_AUDIO_DMA_ESTABLISHED,
        .owned_channels=0xffff,.service_channels=service_channels};
    for(unsigned i=0;i<3;++i){out->allowed.fabric[i]=fabric[i];out->allowed.rate_hz[i]=fabric_hz[i];}
    return 1;
}
/* os_large_prepare, in an image with an application: the copy's source and destination pages, which the application
 * writes and reads, so they are taken before its tables are built. They lie below DMA0's data limit. The pool takes
 * them as its backing when the audio service builds it (os_dma_copy_data). */
int os_dma_memory(void);
int os_dma_memory(void)
{
    if(dma.data)return 0;
    const size_t descriptors=(size_t)__builtin_popcount(OS_DMA_COPY_CHANNELS)*DEVICE_MEMORY_PAGE;
    /* Its writable blocks contain only the copy's input/output, never DMA links. */
    void *data=os_owner_memory_below(2*descriptors,DEVICE_MEMORY_PAGE,OS_MEMORY_CACHED,A733_DMA0_DATA_LIMIT);
    if(!data)return 0;
    dma.data=data;dma.data_bytes=2*descriptors;
    return 1;
}
/* 1 with the copy buffers; 0 in an image without an application, whose pool then carries no copy channel. */
int os_dma_copy_data(void **data,size_t *bytes)
{
    if(!data||!bytes||!dma.data)return 0;
    *data=dma.data;*bytes=dma.data_bytes;return 1;
}
int os_dma_start(void)
{
    /* The audio service started first (OS_SERVICE_ROWS) and its pool carries this service's channels after the
     * stream's. The application's main task is the pool's second client, bound to the first of those jobs. With no
     * application, or no pool, there is no client and nothing to bind: ss_dma_open then answers -1. */
    struct a733_dma_pool *pool=os_audio_dma_pool();
    if(dma.p)return 0;
    if(!os_application_main_task()||!pool||pool->ram_count!=(unsigned)__builtin_popcount(OS_DMA_COPY_CHANNELS))return 1;
    SS_STACK_TARGET(os_quiesce.step, dma_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&dma_quiesce))return 0;
    os_accel_event(OS_ACCEL_DMA, OS_ACCEL_ADMIT, 0);
    dma.p=pool;dma.job=pool->count;
    return dma_service_bind(&pool->service,1,os_application_main_task(),1u<<dma.job)&&
        dma_service_bind_event(&pool->service,1,SS_STACK_BIND(dma_service_client.notify, client_event),&dma);
}
/* DMA0 has one interrupt line, INTID 143, for all sixteen channels, and the table one route for it. The line belongs
 * to the pool's owner, the audio service, whose worker polls every channel it serves after each delivery. */
void os_dma0_irq(void){os_audio_irq();}
int os_dma_return_ready(void)
{return atomic_load_explicit(&dma.ready,memory_order_acquire)!=0;}
void os_dma_abandon_parked(void)
{
    /* The application's main task is the pool's client 1 (os_dma_start). Once the stop has parked it, or it has finished,
     * it makes no more calls; the worker closes what it left open, so the pool can retire. */
    if(dma.p&&os_application_stopped())(void)dma_service_abandon(&dma.p->service,1);
}
static int caller(void)
{
    return dma.p&&xTaskGetCurrentTaskHandle()==os_application_main_task()&&
        !os_dma_return_ready()&&!os_quiesce_requested(&dma_quiesce);
}
static int request(enum dma_service_operation op,struct dma_service_reply *reply)
{
    if(!caller())return -1;
    unsigned state=atomic_load_explicit(&dma.p->state,memory_order_acquire);
    if(state==A733_DMA_POOL_FAILED)return -1;
    if(state!=A733_DMA_POOL_READY)return 0;
    if(!dma.ticket){
        struct dma_service_request r={.operation=op,.job=dma.job,
            .timeout=op==DMA_SERVICE_SUBMIT?A733_SMP_COUNTER_HZ/2:0};
        dma.request_event=atomic_load_explicit(&dma.events,memory_order_acquire);
        if(!dma_service_send(&dma.p->service,&r,0,&dma.ticket))return 0;
        dma.operation=op;
    }
    if(dma.operation!=(unsigned)op)return -1;
    if(!dma_service_collect(&dma.p->service,dma.ticket,reply,0))return 0;
    dma.ticket=0;
    if(reply->result==DMA_SERVICE_BUSY)return 0;
    return reply->result==DMA_SERVICE_OK?1:-1;
}
int ss_dma_open(struct ss_dma_buffers *out)
{
    struct dma_service_reply r;
    if(!out)return -1;
    /* The copy channel has no bring-up of its own: the pool is DMA0's from boot. */
    if(dma.p&&!os_service_started(OS_SERVICE_DMA)){(void)os_service_open(OS_SERVICE_DMA);os_service_ready(OS_SERVICE_DMA);}
    int ready=request(DMA_SERVICE_OPEN,&r);
    if(ready!=1)return ready;
    if(r.phase!=DMA_SERVICE_READY||!r.owns_session||r.holds_buffers)return -1;
    dma.closed=0;
    *out=(struct ss_dma_buffers){dma.p->mappings[dma.job][0].cpu,
        dma.p->mappings[dma.job][1].cpu,4096,0};
    return 1;
}
int ss_dma_submit(void)
{
    struct dma_service_reply r;int ok=request(DMA_SERVICE_SUBMIT,&r);
    if(ok!=1)return ok;
    return r.holds_buffers&&(r.phase==DMA_SERVICE_RUNNING||r.phase==DMA_SERVICE_RESULT)?1:-1;
}
int ss_dma_complete(void)
{
    if(!caller()||atomic_load_explicit(&dma.p->state,memory_order_acquire)==A733_DMA_POOL_FAILED)return -1;
    if(dma.awaiting_completion&&dma.completion_event==atomic_load_explicit(&dma.events,memory_order_acquire))return 0;
    dma.awaiting_completion=0;
    struct dma_service_reply r;int ok=request(DMA_SERVICE_STATUS,&r);
    if(ok!=1)return ok;
    if(r.phase==DMA_SERVICE_RUNNING||r.phase==DMA_SERVICE_DRAINING){
        dma.completion_event=dma.request_event;dma.awaiting_completion=1;return 0;
    }
    return r.phase==DMA_SERVICE_RESULT&&r.outcome==DMA_SERVICE_COMPLETE&&r.holds_buffers?1:-1;
}
int ss_dma_reap(void)
{
    struct dma_service_reply r;int ok=request(DMA_SERVICE_REAP,&r);
    if(ok!=1)return ok;
    return r.phase==DMA_SERVICE_READY&&!r.holds_buffers?1:-1;
}
int ss_dma_close(void)
{
    struct dma_service_reply r;int ok=request(DMA_SERVICE_CLOSE,&r);
    if(ok!=1)return ok;
    if(r.phase!=DMA_SERVICE_CLOSED||r.holds_buffers||r.owns_session)return -1;
    dma.closed=1;return 1;
}
int ss_dma_retire(void)
{
    if(os_dma_return_ready())return 1;
    /* The client's part of the pool ends with its CLOSE; the audio service's stop retires the pool. */
    if(!caller()||!dma.closed)return -1;
    atomic_store_explicit(&dma.ready,1,memory_order_release);return 1;
}
int os_dma_stats_snapshot(struct ss_dma_owner_stats *out)
{
    if(!dma.p)return 0;
    unsigned state=atomic_load_explicit(&dma.p->state,memory_order_acquire);
    if((state!=A733_DMA_POOL_READY&&state!=A733_DMA_POOL_FAILED)||
       !dma.p->admitted||!dma.p->service.initialized)return 0;
    const struct dma_service_wait_record *r=&dma_service_wake_record;
    *out=(struct ss_dma_owner_stats){
        .waits=atomic_load_explicit(&r->waits,memory_order_acquire),
        .wakes=atomic_load_explicit(&r->wakes,memory_order_acquire),
        .idle_us=atomic_load_explicit(&r->idle_us,memory_order_acquire),
        .idle_notifications=atomic_load_explicit(&r->idle_notifications,memory_order_acquire),
        .idle_timeouts=atomic_load_explicit(&r->idle_timeouts,memory_order_acquire),
        .deadline_expiries=atomic_load_explicit(&r->deadline_expiries,memory_order_acquire),
        .irqs=atomic_load_explicit(&dma.p->service.irq_deliveries,memory_order_acquire),
        .waiting=atomic_load_explicit(&dma.p->service.idle_waiting,memory_order_acquire),
        .retired=os_dma_return_ready()!=0};
    return 1;
}
int ss_dma_owner_stats(struct ss_dma_owner_stats *out)
{
    if(!out||!os_application_main_task()||xTaskGetCurrentTaskHandle()!=os_application_main_task()||
       os_quiesce_requested(&dma_quiesce))return 0;
    return os_dma_stats_snapshot(out);
}
