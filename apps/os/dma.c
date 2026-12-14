/* Fixed RAM-copy catalogue, adopted DMA0 and explicit normal retirement.
 * The OS owns DMA0 from startup (apps/os/dma-open.c) and this service runs in every session the OS owns it in
 * (os_dma_owned), on channel 1 (OS_DMA_COPY_CHANNELS). DMA0 has one owner per boot (platform/a733/dma_pool_session.c).
 * Without the I2S stream this service is that owner: its pool session, worker and INTID 143 handler. In a session that
 * grants the I2S stream too, the audio service's pool is the owner (apps/os/audio.c): it carries the copy channel as a
 * RAM-copy job after the stream's, and this service binds the application's task to it as the pool's second client,
 * keeps the copy buffers, and leaves the pool's interrupt and retirement to the audio service. */
#include "sunstone_accel_obs.h"
#include "os.h"
#include "sunstone_stack_callbacks.h"
#include "a733_rt_partition.h"
#include "application.h"
#include "../board/application.h"
#include "a733_dma_pool_session.h"
#include "device-memory.h"
#include "device-ranges.h"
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
    struct a733_dma_handoff handoff;
    struct a733_dma_pool_config config;
    struct device_memory_pool descriptors;
    struct a733_dma_pool_session pool;
    /* The pool this service's client uses (&pool, or the audio service's), its job there and its client slot. */
    struct a733_dma_pool_session *p;
    unsigned job,slot,closed;
    void *data;size_t data_bytes;
    struct dma_service_i2s_irq irq;
    uint64_t ticket;
    unsigned operation,retire_reply,mask_fault;
    int mask_result;
    uint64_t mask_deadline,mask_now;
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
static int shared(void){return dma.p&&dma.p!=&dma.pool;}
static enum os_quiesce_result dma_quiesce_step(struct os_quiesce *q)
{
    if(atomic_load_explicit(&dma.ready,memory_order_acquire))return OS_QUIESCE_DONE;
    if(!dma.p)return OS_QUIESCE_DONE; /* not granted: nothing started */
    unsigned state=atomic_load_explicit(&dma.p->state,memory_order_acquire);
    if(state==A733_DMA_POOL_WAITING)return OS_QUIESCE_PENDING;
    if(shared()&&state==A733_DMA_POOL_READY){
        /* The audio service's return retires the shared pool; this owner is done when the pool is. */
        if(!atomic_load_explicit(&dma.p->retired,memory_order_acquire))return OS_QUIESCE_PENDING;
        atomic_store_explicit(&dma.ready,1,memory_order_release);return OS_QUIESCE_DONE;
    }
    if(!shared()&&state==A733_DMA_POOL_READY){
        int stopped=dma_service_quiesce(&dma.pool.service);
        if(!stopped)return OS_QUIESCE_PENDING;
        if(stopped>0){
            int retired=a733_dma_pool_session_retire(&dma.pool);
            if(!retired)return OS_QUIESCE_PENDING;
            if(retired>0){atomic_store_explicit(&dma.ready,1,memory_order_release);return OS_QUIESCE_DONE;}
        }
    }
    (void)os_quiesce_fault(q,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x811,
        state|(atomic_load_explicit(&dma.p->service.quiesce_fault,memory_order_acquire)<<8)|
        (dma.mask_fault<<24),SUNSTONE_CRUMB_HERE());
    return OS_QUIESCE_FAULT;
}
static struct os_quiesce dma_quiesce={.owner=OS_QUIESCE_DMA,
    .order=OS_QUIESCE_DEVICES,.step=dma_quiesce_step};
static _Noreturn void fatal(void *unused)
{
    (void)unused;
    if(os_quiesce_fault(&dma_quiesce,SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_BOARD<<12|0x812,
        atomic_load_explicit(&dma.pool.state,memory_order_acquire),SUNSTONE_CRUMB_HERE()))
        for(;;)vTaskSuspend(NULL);
    platform_panic("DMA retained state",1);
}
int os_dma_task_privileged(void (*entry)(void *),void *arg)
{return a733_dma_pool_task_privileged(entry,arg)==pdTRUE;}
int os_dma_pins(struct a733_pin_handoff *unused)
{(void)unused;return os_session_admitted()!=NULL;}
static int mask_timely(void)
{
    uint64_t shared=os_stop_deadline_us();
    if(shared&&shared<dma.mask_deadline)dma.mask_deadline=shared;
    if(!shared&&!board_live(NULL)){dma.mask_fault=6;return 0;}
    if(!a733_counter_clock_now(&providers.shared.counter,&dma.mask_now)||
       dma.mask_now>=dma.mask_deadline){dma.mask_fault=3;return 0;}
    return 1;
}
static int mask(void *cookie)
{
    struct dma_service_i2s_irq *irq=cookie;
    TaskHandle_t worker=dma.pool.service.worker;
    if(irq!=&dma.irq||!a733_task_context_owner_el1(worker)){dma.mask_fault=5;return -1;}
    for(unsigned i=0;i<A733_PLATFORM_LOCK_COUNT;++i)
        if(xSemaphoreGetMutexHolder(providers.shared.locks.mutex[i])==worker){dma.mask_fault=5;return -1;}
    dma.mask_deadline=os_stop_deadline_us();
    /* Explicit application retirement can precede supervisor closing. The
     * admitted session bounds it until the shared return deadline exists. */
    if(!dma.mask_deadline)dma.mask_deadline=board.session.deadline_us;
    if(!dma.mask_deadline){dma.mask_fault=4;return -1;}
    if(!sunstone_deadline_register()){dma.mask_fault=7;return -1;}
    if(!mask_timely())return -1;
    int result=dma.mask_result=gicv3_spi_mask(&irq->spi);
    if(result!=1){dma.mask_fault=1;return result;}
    /* Admission and ISR rearming are already stopped. GICD_CTLR.RWP must
     * clear before ISENABLER proves the SPI disabled. The worker can sleep
     * here: retire/quiesce_idle released the scheduler critical section and
     * every channel is CLOSED, with no platform mutex held. */
    for(;;){
        if(!mask_timely())return -1;
        result=dma.mask_result=gicv3_spi_masked(&irq->spi);
        if(result<0){dma.mask_fault=2;return -1;}
        if(!mask_timely())return -1;
        if(result==1){
            taskENTER_CRITICAL();irq->masked=1;taskEXIT_CRITICAL();return 1;
        }
        /* GICD_CTLR.RWP has no interrupt. Retain the existing 1 ms
         * observation interval with an absolute compare, bounded by the
         * admitted return deadline, rather than the scheduler tick phase. */
        uint64_t retry=dma.mask_deadline-dma.mask_now<1000?
            dma.mask_deadline:dma.mask_now+1000;
        if(sunstone_deadline_wait_until(retry)<0){dma.mask_fault=7;return -1;}
    }
}
int os_dma0_handoff(uint16_t service_channels,uint64_t deadline_us,struct a733_dma_handoff *out)
{
    const struct os_session *s=os_session_admitted();
    if(!s||!out||!service_channels)return 0;
    /* DMA0 as the EL3 step leaves it (apps/os/dma-open.c): open, every channel routed to the CPU and none to the MCU,
     * auto gate 4. The board prefix names the fabric (admission compared it with the board's), and its lease names this
     * session as the handoff identity. The established facts are the ones the EL3 step and the admitted lifetime
     * give. */
    *out=(struct a733_dma_handoff){
        .allowed={.expected_cpu=OS_DMA0_CPU_ROUTE,.desired_cpu=OS_DMA0_CPU_ROUTE,.owner=OS_DMA0_OWNER,
                  .handoff=s->board.lease,.deadline_us=deadline_us,.cold=0},
        .controller=0x04601000,.evidence=s->board.lease,.established=OS_AUDIO_DMA_ESTABLISHED(os_lifetime()),
        .owned_channels=0xffff,.service_channels=service_channels};
    for(unsigned i=0;i<3;++i){out->allowed.fabric[i]=s->board.fabric[i];out->allowed.rate_hz[i]=s->board.fabric_hz[i];}
    return 1;
}
int os_dma_memory(void);
int os_dma_memory(void)
{
    if(!os_granted(OS_GRANT_DMA))return 1;
    const struct os_session *s=os_session_admitted();
    if(!s||dma.data)return 0;
    const size_t descriptors=(size_t)__builtin_popcount(OS_DMA_COPY_CHANNELS)*DEVICE_MEMORY_PAGE;
    /* Allocate data before the application page tables are published. Its
     * writable blocks contain only the copy's input/output, never DMA links. */
    void *data=os_owner_memory_below(2*descriptors,DEVICE_MEMORY_PAGE,OS_MEMORY_EL0_WRITE,A733_DMA0_DATA_LIMIT);
    if(!data||!os_device_range_publish((uintptr_t)data,2*descriptors))return 0;
    dma.data=data;dma.data_bytes=2*descriptors;
    /* With the I2S stream granted, the audio service's pool takes the data and the descriptor pages
     * (os_dma_copy_data). */
    if(os_granted(OS_GRANT_AUDIO))return 1;
    return os_device_pool_init(&dma.descriptors,descriptors,1,DEVICE_MEMORY_WRITE_BACK,A733_DMA0_DESCRIPTOR_LIMIT) &&
        a733_dma_pool_session_backing(&dma.descriptors,data,2*descriptors);
}
int os_dma_copy_data(void **data,size_t *bytes)
{
    if(!data||!bytes||!dma.data||!os_granted(OS_GRANT_AUDIO))return 0;
    *data=dma.data;*bytes=dma.data_bytes;return 1;
}
int os_dma_start(void)
{
    /* The decode grants the RAM-copy service wherever the OS owns DMA0 (os_dma_owned); elsewhere no DMA0 state is
     * touched. */
    if(!os_granted(OS_GRANT_DMA))return 1;
    const struct os_session *s=os_session_admitted();
    uint64_t now;
    if(!s||dma.p||!os_application_main_task()||!a733_counter_clock_now(&providers.shared.counter,&now)||
       now>UINT64_MAX-100000)return 0;
    SS_STACK_TARGET(os_quiesce.step, dma_quiesce_step);
    SS_STACK_TARGET(os_quiesce.expired, 0);
    if(!os_quiesce_register(&dma_quiesce))return 0;
    os_accel_event(OS_ACCEL_DMA, OS_ACCEL_ADMIT, 0);
    if(os_granted(OS_GRANT_AUDIO)){
        /* The audio service started first (OS_START_ROWS) and its pool carries this record's channels after the
         * stream's. The application's task is the pool's second client, bound to the first of those jobs. */
        struct a733_dma_pool_session *pool=os_audio_dma_pool();
        if(!pool||!pool->ram_count||pool->ram_count!=(unsigned)__builtin_popcount(OS_DMA_COPY_CHANNELS))
            return 0;
        dma.p=pool;dma.job=pool->count;dma.slot=1;
        return dma_service_bind(&pool->service,1,os_application_main_task(),1u<<dma.job)&&
            dma_service_bind_event(&pool->service,1,SS_STACK_BIND(dma_service_client.notify, client_event),&dma);
    }
    dma.p=&dma.pool;
    if(!os_dma0_handoff(OS_DMA_COPY_CHANNELS,now+100000,&dma.handoff))return 0;
    dma.config=(struct a733_dma_pool_config){
        .handoff=&dma.handoff,.clock=&providers.shared.counter,
        .registry=&providers.shared.clocks,.locks=&providers.shared.locks,
        .drain_ticks=A733_SMP_COUNTER_HZ/100,.copy_bytes=4096,
        .priority=4,.affinity=a733_rt_effective_service_mask(),.fatal=SS_STACK_BIND(a733_dma_pool_config.fatal, fatal)
    };
    /* The admitted lifetime chose the handoff's established facts (OS_AUDIO_DMA_ESTABLISHED); the pool takes the same. */
    return (os_lifetime()!=A733_LIFETIME_SUPERVISED?a733_dma_pool_session_init(&dma.pool,&dma.config):
            a733_dma_pool_session_supervised_init(&dma.pool,&dma.config))&&
        dma_service_bind(&dma.pool.service,0,os_application_main_task(),1)&&
        dma_service_bind_event(&dma.pool.service,0,SS_STACK_BIND(dma_service_client.notify, client_event),&dma)&&
        dma_service_i2s_irq_bind(&dma.irq,&dma.pool.service,A733_SMP_COUNTER_HZ)&&
        dma_service_bind_retirement(&dma.pool.service,SS_STACK_BIND(dma_service.retirement_mask, mask),&dma.irq);
}
void os_dma_irq(void){dma_service_i2s_irq_handler(&dma.irq);}
/* DMA0 has one interrupt line, INTID 143, for all sixteen channels, and the table one route for it. The line belongs
 * to the pool's owner: the audio service's whenever the session grants the I2S stream (its pool then also carries the
 * RAM-copy channels), this service's otherwise. The owner's worker polls every channel it serves after each
 * delivery, so one handler serves both clients. Only a granted owner enables the line. */
void os_dma0_irq(void){if(os_granted(OS_GRANT_AUDIO))os_audio_irq();else os_dma_irq();}
int os_dma_return_ready(void)
{return atomic_load_explicit(&dma.ready,memory_order_acquire)!=0;}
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
    if(shared()){
        /* The client's part of the shared pool ends with its CLOSE; the audio service's return retires the pool. */
        if(!caller()||!dma.closed)return -1;
        atomic_store_explicit(&dma.ready,1,memory_order_release);return 1;
    }
    if(!dma.retire_reply){
        struct dma_service_reply reply;int r=request(DMA_SERVICE_RETIRE,&reply);
        if(r!=1)return r;
        dma.retire_reply=1;
    }
    if(!caller())return -1;
    if(!dma_service_retired(&dma.p->service))return 0;
    int r=a733_dma_pool_session_retire(&dma.pool);
    if(r==1)atomic_store_explicit(&dma.ready,1,memory_order_release);
    return r;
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
