#include "sunstone_accel_obs.h"
#include "dma_service_i2s.h"
#include "sunstone_stack_callbacks.h"
#include "sunstone_task_stack.h"
#include "sunstone_latency.h"
#ifdef SUNSTONE_A733_OS
#include "sunstone_deadline.h"
/* Optional post-return telemetry, written only by the native worker. */
struct dma_service_wait_record dma_service_wake_record;
_Static_assert(sizeof(dma_service_wake_record)==48,"native wait counter geometry");
#endif
#include <string.h>

static struct dma_service *instance;
static unsigned creating_worker;
static void notify_client(struct dma_service *s,unsigned client,unsigned event)
{
    if(client<DMA_SERVICE_CLIENTS&&s->clients[client].notify)
        SS_STACK_CALL(dma_service_client.notify, s->clients[client].notify)(s->clients[client].notify_cookie,event);
}
void dma_service_notify_clients(struct dma_service *s)
{
    if(s&&s==instance&&s->initialized)
        for(unsigned i=0;i<DMA_SERVICE_CLIENTS;++i)notify_client(s,i,DMA_SERVICE_PROGRESS_EVENT);
}
enum { SERVICE_ACTIVE, SERVICE_WAITING, SERVICE_CHECKING, SERVICE_RETAINED,
       SERVICE_RETIRING, SERVICE_RETIRED };
static void worker(void *);
BaseType_t dma_service_task_privileged(TaskFunction_t entry, void *argument)
{ return creating_worker && entry == worker && argument == instance ? pdTRUE : pdFALSE; }
static int duration(uint64_t value) { return value && value <= INT64_MAX; }
static int mapping_valid(const struct a733_dma_mapping *m, const struct dma_service *s)
{
    return a733_dma_mapping_shape(m) && (unsigned)m->access <= A733_DMA_DESCRIPTORS &&
        !a733_extents_overlap_prechecked((uintptr_t)m->cpu,m->bytes,(uintptr_t)s,sizeof(*s));
}
static int conflict(const struct a733_dma_transfer *a,const struct a733_dma_transfer *b,int exclusive)
{
    if (a733_dma_mappings_overlap(&a->descriptors,&b->descriptors)) return 1;
    for (size_t i=0;i<a->mapping_count;++i) {
        if (a733_dma_mappings_overlap(&a->mappings[i],&b->descriptors)) return 1;
        for (size_t j=0;j<b->mapping_count;++j)
            if ((exclusive || a->mappings[i].access != A733_DMA_READ || b->mappings[j].access != A733_DMA_READ) &&
                a733_dma_mappings_overlap(&a->mappings[i],&b->mappings[j])) return 1;
    }
    for (size_t j=0;j<b->mapping_count;++j)
        if (a733_dma_mappings_overlap(&a->descriptors,&b->mappings[j])) return 1;
    return 0;
}
static int job_valid(const struct dma_service_job *j,const struct dma_service *s,uint16_t channels)
{
    const struct a733_dma_transfer *t=&j->transfer;
    if ((j->kind != DMA_SERVICE_RAM && j->kind != DMA_SERVICE_I2S_STREAM && j->kind != DMA_SERVICE_FIFO) || j->channel >= A733_DMA_CHANNELS ||
        !(channels & (1u<<j->channel)) || !t->segments || !t->mappings ||
        !t->count || t->count > DMA_SERVICE_SEGMENTS ||
        !t->mapping_count || t->mapping_count > DMA_SERVICE_MAPPINGS ||
        (uintptr_t)t->segments % _Alignof(struct a733_dma_segment) ||
        (uintptr_t)t->mappings % _Alignof(struct a733_dma_mapping) ||
        (uintptr_t)t->segments > UINTPTR_MAX-t->count*sizeof(*t->segments) ||
        (uintptr_t)t->mappings > UINTPTR_MAX-t->mapping_count*sizeof(*t->mappings) ||
        !mapping_valid(&t->descriptors,s) || t->descriptors.access != A733_DMA_DESCRIPTORS ||
        t->descriptors.bytes/64 < t->count) return 0;
    if (j->kind == DMA_SERVICE_I2S_STREAM ?
        (!j->stream || sizeof(*j->stream)>UINTPTR_MAX-(uintptr_t)j->stream ||
         a733_extents_overlap_prechecked((uintptr_t)j->stream,sizeof(*j->stream),(uintptr_t)s,sizeof(*s)) ||
         !a733_i2s_stream_valid(&j->stream->stream,t)) : j->stream != NULL) return 0;
    for (size_t i=0;i<t->mapping_count;++i)
        if (!mapping_valid(&t->mappings[i],s) || t->mappings[i].access == A733_DMA_DESCRIPTORS) return 0;
    for (size_t i=0;i<t->count;++i) {
        const struct a733_dma_segment *segment=&t->segments[i];
        if (!segment->bytes) return 0;
        if (j->kind == DMA_SERVICE_RAM && (segment->source.request || segment->destination.request)) return 0;
        if(j->kind==DMA_SERVICE_FIFO){
            const struct a733_dma_segment *first=&t->segments[0];
            if(!!segment->source.request==!!segment->destination.request ||
               !!segment->source.request!=!!first->source.request)return 0;
            const struct a733_dma_endpoint *fifo=segment->source.request?&segment->source:&segment->destination;
            const struct a733_dma_endpoint *initial=first->source.request?&first->source:&first->destination;
            if(fifo->address!=initial->address || fifo->request!=initial->request ||
               fifo->width!=initial->width || fifo->burst!=initial->burst)return 0;
        }
    }
    return 1;
}
static int progressing(enum dma_service_phase phase)
{ return phase == DMA_SERVICE_OPENING || phase == DMA_SERVICE_RUNNING ||
         phase == DMA_SERVICE_DRAINING || phase == DMA_SERVICE_CLOSING; }
static void closed(struct dma_service_channel *c)
{
    c->owner=DMA_SERVICE_CLIENTS; c->profile=c->job=DMA_SERVICE_NO_JOB;
    c->phase=DMA_SERVICE_CLOSED; c->job_ticket=0; c->outcome=DMA_SERVICE_NO_RESULT;
}
static void dma_state(struct dma_service_channel *c,enum a733_dma_control_status status)
{
    if (status==A733_DMA_COMPLETE) os_accel_event(OS_ACCEL_DMA, OS_ACCEL_COMPLETE, 0);
    else if (status==A733_DMA_CANCELED) os_accel_event(OS_ACCEL_DMA, OS_ACCEL_CANCEL, 0);
    else if (status!=A733_DMA_ACTIVE && status!=A733_DMA_STOPPING) os_accel_event(OS_ACCEL_DMA, OS_ACCEL_FAULT, 0);
    switch (status) {
    case A733_DMA_ACTIVE: c->phase=DMA_SERVICE_RUNNING; break;
    case A733_DMA_STOPPING: c->phase=DMA_SERVICE_DRAINING; break;
    case A733_DMA_COMPLETE: c->phase=DMA_SERVICE_RESULT; c->outcome=DMA_SERVICE_COMPLETE; break;
    case A733_DMA_CANCELED: c->phase=DMA_SERVICE_RESULT; c->outcome=DMA_SERVICE_CANCELED; break;
    case A733_DMA_FAILED: c->phase=DMA_SERVICE_RESULT; c->outcome=DMA_SERVICE_FAILED; break;
    default: c->phase=DMA_SERVICE_RECOVERY; break;
    }
}
static void stream_state(struct dma_service_channel *c,const struct a733_i2s_stream *st)
{
#ifdef SUNSTONE_SYSINFO
    const unsigned was_active=c->phase==DMA_SERVICE_RUNNING || c->phase==DMA_SERVICE_DRAINING;
#endif
    switch(st->status) {
    case A733_I2S_CLOSED: c->holds_buffers=0;closed(c);break;
    case A733_I2S_OPENING:c->phase=DMA_SERVICE_OPENING;break;
    case A733_I2S_READY:case A733_I2S_COMPLETE:c->phase=DMA_SERVICE_READY;break;
    case A733_I2S_PREPARING:case A733_I2S_ACTIVE:c->phase=DMA_SERVICE_RUNNING;break;
    case A733_I2S_STOPPING:c->phase=DMA_SERVICE_DRAINING;break;
    case A733_I2S_CLOSING:c->phase=DMA_SERVICE_CLOSING;break;
    case A733_I2S_INPUT_ENDED:c->phase=DMA_SERVICE_RESULT;c->outcome=DMA_SERVICE_COMPLETE;break;
    case A733_I2S_CANCELED:c->phase=DMA_SERVICE_RESULT;c->outcome=DMA_SERVICE_CANCELED;break;
    case A733_I2S_FAILED:c->phase=DMA_SERVICE_RESULT;c->outcome=DMA_SERVICE_FAILED;break;
    default:c->phase=DMA_SERVICE_RECOVERY;break;
    }
#ifdef SUNSTONE_SYSINFO
    /* A cyclic stream occupies its DMA channel until the owner finishes or cancels it.
     * Period notifications within that interval belong to the same transfer. */
    const unsigned active=c->phase==DMA_SERVICE_RUNNING || c->phase==DMA_SERVICE_DRAINING;
    if (active && !was_active) os_accel_event(OS_ACCEL_DMA,OS_ACCEL_SUBMIT,0);
    if (!active && was_active) {
        enum os_accel_event end=OS_ACCEL_FAULT;
        if (st->status==A733_I2S_COMPLETE || st->status==A733_I2S_INPUT_ENDED || st->status==A733_I2S_READY)
            end=OS_ACCEL_COMPLETE;
        else if (st->status==A733_I2S_CANCELED) end=OS_ACCEL_CANCEL;
        os_accel_event(OS_ACCEL_DMA,end,0);
    }
#endif
}
/* A stream that faulted outside its own poll reports recovery to the service. */
static void refresh_stream(struct dma_service *s,unsigned channel)
{
    struct a733_i2s_stream *st=dma_service_i2s_stream(s,channel);
    if(st && st->self==st && st->status==A733_I2S_RECOVERY)stream_state(&s->channels[channel],st);
}
/* Advance one channel; return whether it still needs polling. */
static unsigned poll_channel(struct dma_service *s,unsigned i)
{
    struct dma_service_channel *c=&s->channels[i];
    enum dma_service_phase previous=c->phase;
    unsigned owner=c->owner;
    uint64_t frames=0,reported=0,raw_next=0;unsigned snapshot=0,stage=0,priming=0;
    struct a733_i2s_stream *stream=dma_service_i2s_stream(s,i);
    if(stream){frames=stream->frames;reported=stream->reported;snapshot=stream->snapshot_state;
        stage=stream->stage;priming=stream->priming;raw_next=stream->raw_next;}
    refresh_stream(s,i);
    if (!progressing(c->phase)) {
        if(c->phase!=previous)notify_client(s,owner,DMA_SERVICE_PROGRESS_EVENT);
        return 0;
    }
    if (s->jobs[c->profile].kind == DMA_SERVICE_I2S_STREAM) {
        /* The stream owns the producer and the DMA stop/drain sequence. */
        struct a733_i2s_stream *st=dma_service_i2s_stream(s,i);
        (void)a733_i2s_stream_poll(st);stream_state(c,st);
    } else dma_state(c,a733_dma_poll(&s->controller,i));
    unsigned changed=c->phase!=previous||(stream&&(stream->frames!=frames||stream->reported!=reported||
        stream->snapshot_state!=snapshot||stream->stage!=stage||stream->priming!=priming||stream->raw_next!=raw_next));
    if(changed)
        notify_client(s,owner,DMA_SERVICE_PROGRESS_EVENT);
    return progressing(c->phase)|(changed?2u:0u);
}
enum { IRQ_EVENT=1u, IRQ_FAILED=2u };
/* Whether channel i can wait for its next DMA interrupt. Stop drain, I2S
 * register and health operations, TX priming and a copyable RX period all
 * progress without one, so they keep tick polling. */
static int event_driven(struct dma_service *s,unsigned i)
{
    const struct dma_service_channel *c=&s->channels[i];
    if (c->phase != DMA_SERVICE_RUNNING ||
        !a733_dma_event_wait(&s->controller,i,
#ifdef SUNSTONE_A733_OS
            0
#else
            2*s->irq.fallback_ticks
#endif
        )) return 0;
    if (s->jobs[c->profile].kind != DMA_SERVICE_I2S_STREAM) return 1;
    const struct a733_i2s_stream *st=dma_service_i2s_stream(s,i);
    uint64_t packages;
    if (st->status != A733_I2S_ACTIVE || st->deadline || st->priming) return 0;
    if (!st->profile.cyclic || st->profile.direction == A733_I2S_TRANSMIT) return 1;
    /* Receive period raw_next becomes copyable once raw_next+1 completes. */
    return a733_dma_cyclic_progress(&s->controller,i,&packages) && packages < st->raw_next+2;
}
#ifdef SUNSTONE_A733_OS
/* Whether the channel's next event comes as an interrupt. While the source stays masked (irq_observe, irq_wait) none
 * comes, and the worker reads the channel at each 1 ms pass. */
static int awaits_irq(struct dma_service *s,unsigned i)
{
    return s->irq_bound&&!s->irq_spurious&&!s->irq_retained&&event_driven(s,i);
}
#endif
/* Account for ISR notifications, after this pass has acknowledged events. */
static void irq_observe(struct dma_service *s,unsigned pending)
{
    if (pending & IRQ_FAILED) s->irq_retained=1;
    if (!(pending & IRQ_EVENT)) return;
    s->irq_armed=0; /* The ISR masked the SPI. */
    /* Another owner's channel or a retained channel can hold the shared
     * line asserted. Rearming then would only repeat the interrupt. */
    if (s->controller.events == s->irq_events) s->irq_spurious=1;
}
/* Wait while channels progress: up to the fallback with the SPI enabled,
 * otherwise one tick, as without a binding. */
static TickType_t irq_wait(struct dma_service *s,unsigned event_driven_only)
{
    if (!event_driven_only || s->irq_retained) return 1;
    if (s->irq_spurious) {
        if (s->controller.events == s->irq_events) return 1;
        s->irq_spurious=0;
    }
    if (!s->irq_armed) {
        int r=0;
        taskENTER_CRITICAL();
        if (!atomic_load_explicit(&s->irq_pending,memory_order_acquire)) r=SS_STACK_CALL(dma_service_irq.rearm, s->irq.rearm)(s->irq.cookie);
        taskEXIT_CRITICAL();
        if (r < 0) s->irq_retained=1;
        if (r != 1) return 1;
        s->irq_armed=1; s->irq_events=s->controller.events;
    }
    return s->irq.fallback;
}
#ifdef SUNSTONE_A733_OS
/* Native DMA counters and the scheduler deadline clock share CNTPCT's 24 MHz
 * epoch. Wait for the actual transfer deadline when the source is armed.
 * Drain, clock propagation and register transitions have no completion IRQ;
 * their existing 1 ms observation interval is an absolute timer deadline. */
static void native_wait(struct dma_service *s,unsigned active,unsigned events)
{
    uint64_t time=sunstone_deadline_now_us(),until=UINT64_MAX;
    ++dma_service_wake_record.waits;
    if(!active){
        atomic_store_explicit(&s->idle_waiting,1,memory_order_release);
        (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        atomic_store_explicit(&s->idle_waiting,0,memory_order_release);
        ++dma_service_wake_record.wakes;++dma_service_wake_record.idle_notifications;
        dma_service_wake_record.idle_us+=sunstone_deadline_now_us()-time;return;
    }
    if(s->irq_bound)(void)irq_wait(s,events);
    if(!events||!s->irq_armed||s->irq_spurious||s->irq_retained)until=time+1000;
    for(unsigned i=0;i<A733_DMA_CHANNELS;++i){
        const struct dma_service_channel *c=&s->channels[i];
        if(!progressing(c->phase))continue;
        const struct a733_dma_channel *d=&s->controller.channels[i];
        if(d->status==A733_DMA_ACTIVE||d->status==A733_DMA_STOPPING){
            uint64_t base=d->status==A733_DMA_ACTIVE?d->started:d->stop_started;
            uint64_t span=d->status==A733_DMA_ACTIVE?d->timeout:s->controller.stop_timeout;
            uint64_t end=base>UINT64_MAX-span?UINT64_MAX:base+span;
            uint64_t us=end/24+(end%24!=0);
            if(us<until)until=us;
        }
        const struct a733_i2s_stream *st=dma_service_i2s_stream(s,i);
        if(st&&st->deadline&&st->deadline<until)until=st->deadline;
    }
    configASSERT(until!=UINT64_MAX);
    int result=sunstone_deadline_wait_until(until);
    ++dma_service_wake_record.wakes;
    if(result==SUNSTONE_DEADLINE_EXPIRED)++dma_service_wake_record.deadline_expiries;
    configASSERT(result>=0);
}
#endif
static enum dma_service_result stream_execute(struct dma_service *s,
    const struct dma_service_message *m,struct a733_i2s_period *period)
{
    const struct dma_service_request *r=&m->request;
    struct dma_service_private_job *j=&s->jobs[r->job];
    struct dma_service_channel *c=&s->channels[j->channel];
    struct a733_i2s_stream *st=dma_service_i2s_stream(s,j->channel);
    enum a733_i2s_status result=A733_I2S_READY;
    if(r->operation==DMA_SERVICE_OPEN) {
        if(c->phase!=DMA_SERVICE_CLOSED || st->platform_held || st->peer)return DMA_SERVICE_BUSY;
        struct a733_i2s_stream *peer=NULL;
        if(j->stream.duplex)for(unsigned i=0;i<s->job_count;++i) {
            if(i==r->job || s->jobs[i].kind!=DMA_SERVICE_I2S_STREAM ||
                !dma_service_i2s_stream_pair(&j->stream,&s->jobs[i].stream))continue;
            struct dma_service_channel *other=&s->channels[s->jobs[i].channel];
            struct a733_i2s_stream *other_stream=dma_service_i2s_stream(s,s->jobs[i].channel);
            if(other_stream->platform_held){
                if(other->owner!=m->client)return DMA_SERVICE_DENIED;
                if(other->phase!=DMA_SERVICE_READY || other_stream->peer)return DMA_SERVICE_BUSY;
                peer=other_stream;
            }
        }
        for(unsigned i=0;i<A733_DMA_CHANNELS;++i)if(s->channels[i].holds_buffers &&
            conflict(&j->transfer,&s->jobs[s->channels[i].job].transfer,1))return DMA_SERVICE_BUSY;
        /* Full catalogue ownership precedes all platform callbacks and client fill. */
        c->owner=m->client;c->profile=c->job=r->job;c->holds_buffers=1;
        /* A clean prior close proves all periods returned; fresh generations
         * must still invalidate stale tickets from earlier sessions. */
        uint64_t generation=st->generation;
        memset(st,0,sizeof(*st));
        result=j->stream.duplex?
            dma_service_i2s_stream_duplex_open(st,&j->stream,&j->transfer,
                &s->controller,j->channel,r->timeout,peer):
            dma_service_i2s_stream_open(st,&j->stream,&j->transfer,
                &s->controller,j->channel,r->timeout);
        st->generation=generation;
        if(result==A733_I2S_CONFLICT || result==A733_I2S_INVALID) {
            c->holds_buffers=0;closed(c);return result==A733_I2S_CONFLICT?DMA_SERVICE_BUSY:DMA_SERVICE_INVALID;
        }
    } else {
        if(c->owner!=m->client || c->profile!=r->job)return DMA_SERVICE_DENIED;
        if(c->phase==DMA_SERVICE_RECOVERY)return DMA_SERVICE_FAULT;
        switch(r->operation) {
        case DMA_SERVICE_SUBMIT:
            if(c->phase!=DMA_SERVICE_READY || st->status!=A733_I2S_READY)return DMA_SERVICE_BUSY;
            result=a733_i2s_stream_start(st,r->timeout);
            if(result!=A733_I2S_INVALID && result!=A733_I2S_CONFLICT)c->job_ticket=m->ticket;
            break;
        case DMA_SERVICE_CANCEL:
            if(c->phase!=DMA_SERVICE_RUNNING && c->phase!=DMA_SERVICE_READY&&st->status!=A733_I2S_INPUT_ENDED)return DMA_SERVICE_BUSY;
            result=a733_i2s_stream_cancel(st);break;
        case DMA_SERVICE_PERIOD_GET: {
            int got=a733_i2s_stream_get(st,period);
            stream_state(c,st);return got==1?DMA_SERVICE_OK:got==0?DMA_SERVICE_BUSY:DMA_SERVICE_FAULT;
        }
        case DMA_SERVICE_PERIOD_PUT: {
            int put=a733_i2s_stream_put(st,r->period_ticket);
            stream_state(c,st);return put==1?DMA_SERVICE_OK:put==0?DMA_SERVICE_INVALID:DMA_SERVICE_FAULT;
        }
        case DMA_SERVICE_PERIOD_END: {
            int put=a733_i2s_stream_end(st,r->period_ticket,r->timeout);
            stream_state(c,st);return put==1?DMA_SERVICE_OK:DMA_SERVICE_INVALID;
        }
        case DMA_SERVICE_REAP:
            if(!a733_i2s_stream_reap(st))return DMA_SERVICE_BUSY;
            break;
        case DMA_SERVICE_CLOSE:
            if(c->phase!=DMA_SERVICE_READY)return DMA_SERVICE_BUSY;
            result=dma_service_i2s_stream_close(st,r->timeout);break;
        default:return DMA_SERVICE_INVALID;
        }
    }
    if(result==A733_I2S_RECOVERY)st->status=A733_I2S_RECOVERY;
    stream_state(c,st);
    if(result==A733_I2S_INVALID)return DMA_SERVICE_INVALID;
    if(result==A733_I2S_CONFLICT)return DMA_SERVICE_BUSY;
    return c->phase==DMA_SERVICE_RECOVERY?DMA_SERVICE_FAULT:DMA_SERVICE_OK;
}
static int channels_closed(const struct dma_service *s)
{
    for(unsigned i=0;i<A733_DMA_CHANNELS;++i){
        const struct dma_service_channel *c=&s->channels[i];
        const struct a733_dma_channel *d=&s->controller.channels[i];
        if(c->phase!=DMA_SERVICE_CLOSED || c->owner!=DMA_SERVICE_CLIENTS ||
           c->profile!=DMA_SERVICE_NO_JOB || c->job!=DMA_SERVICE_NO_JOB ||
           c->job_ticket || c->holds_buffers || c->outcome!=DMA_SERVICE_NO_RESULT ||
           d->claimed || d->transfer)return 0;
    }
    return 1;
}
/* Only the worker reaches this callback, after closing admission and
 * synchronizing with the IRQ notifier. It has the normal RETIRE bound. */
static enum dma_service_result retirement_mask(struct dma_service *s)
{
    if(SS_STACK_CALL(dma_service.retirement_mask, s->retirement_mask)(s->retirement_cookie)==1){
        s->irq_armed=0;
        atomic_store_explicit(&s->irq_pending,0,memory_order_release);
        return DMA_SERVICE_OK;
    }
    s->irq_retained=1;
    atomic_store_explicit(&s->quiesce_fault,DMA_QUIESCE_MASK_FAILED,memory_order_release);
    atomic_store_explicit(&s->activation_state,SERVICE_RETAINED,memory_order_release);
    return DMA_SERVICE_FAULT;
}
/* One worker pass for an idle return. A sender already publishing a request
 * completes its finite queue operation first. Its request remains owned and
 * then causes refusal, as does any abandoned result or channel. */
static void quiesce_idle(struct dma_service *s)
{
    taskENTER_CRITICAL();
    if(s->retirement_senders){taskEXIT_CRITICAL();return;}
    unsigned fault=channels_closed(s)?DMA_QUIESCE_NO_FAULT:DMA_QUIESCE_CHANNEL_HELD;
    if(!fault&&uxQueueMessagesWaiting(s->requests))fault=DMA_QUIESCE_REQUEST_HELD;
    for(unsigned i=0;!fault&&i<DMA_SERVICE_CLIENTS;++i)
        if(s->clients[i].pending||uxQueueMessagesWaiting(s->clients[i].replies))fault=DMA_QUIESCE_REPLY_HELD;
    atomic_store_explicit(&s->quiesce_fault,fault,memory_order_release);
    atomic_store_explicit(&s->activation_state,fault?SERVICE_RETAINED:SERVICE_RETIRING,memory_order_release);
    taskEXIT_CRITICAL();
    if(!fault&&retirement_mask(s)==DMA_SERVICE_OK)
        atomic_store_explicit(&s->retirement_collected,1,memory_order_release);
    dma_service_notify_clients(s);
}
static enum dma_service_result execute(struct dma_service *,const struct dma_service_message *,struct a733_i2s_period *);
/* One worker pass for the clients the OS has parked (dma_service_abandon): each of their channels takes the next of the
 * client's own operations, CANCEL, REAP or CLOSE, through execute; a drain is left to the next poll. Their replies are
 * dropped once no request of theirs is queued. 1 when nothing of theirs remains. */
static int release_abandoned(struct dma_service *s)
{
    const unsigned abandoned=atomic_load_explicit(&s->abandoned,memory_order_acquire);
    int done=1;
    for(unsigned i=0;i<A733_DMA_CHANNELS;++i){
        struct dma_service_channel *c=&s->channels[i];
        if(c->owner>=DMA_SERVICE_CLIENTS||!(abandoned&1u<<c->owner))continue;
        (void)poll_channel(s,i);
        struct dma_service_message m={.request={.job=c->profile},.client=c->owner};
        if(c->phase==DMA_SERVICE_RUNNING)m.request.operation=DMA_SERVICE_CANCEL;
        else if(c->phase==DMA_SERVICE_RESULT)m.request.operation=DMA_SERVICE_REAP;
        else if(c->phase==DMA_SERVICE_READY)m.request.operation=DMA_SERVICE_CLOSE;
        else{done=0;continue;}   /* DRAINING ends at a poll; RECOVERY is retained */
        struct a733_i2s_period period;
        const enum dma_service_result r=execute(s,&m,&period);
        if(m.request.operation==DMA_SERVICE_REAP&&r==DMA_SERVICE_OK){
            if(s->jobs[m.request.job].kind!=DMA_SERVICE_I2S_STREAM)c->job=DMA_SERVICE_NO_JOB;
            c->job_ticket=0;c->outcome=DMA_SERVICE_NO_RESULT;
        }
        if(c->phase!=DMA_SERVICE_CLOSED)done=0;
    }
    if(uxQueueMessagesWaiting(s->requests))return 0;   /* answered first, below in the worker */
    for(unsigned i=0;i<DMA_SERVICE_CLIENTS;++i)
        if(abandoned&1u<<i){(void)xQueueReset(s->clients[i].replies);s->clients[i].pending=0;}
    return done;
}
static enum dma_service_result retire(struct dma_service *s,const struct dma_service_message *m)
{
    if(!s->retirement_mask || m->request.job || m->request.timeout || m->request.period_ticket)
        return DMA_SERVICE_INVALID;
    enum dma_service_result result=DMA_SERVICE_BUSY;
    taskENTER_CRITICAL();
    if(s->retirement_senders || uxQueueMessagesWaiting(s->requests))goto done;
    if(!channels_closed(s))goto done;
    for(unsigned i=0;i<DMA_SERVICE_CLIENTS;++i)
        if(s->clients[i].pending!=(i==m->client?m->ticket:0) ||
           uxQueueMessagesWaiting(s->clients[i].replies))goto done;
    /* Admission closes before the mask callback, including an ISR it exposes.
     * Registered senders hold a reservation across their queue publication. */
    s->retirement_client=m->client;s->retirement_ticket=m->ticket;
    atomic_store_explicit(&s->activation_state,SERVICE_RETIRING,memory_order_release);
    result=DMA_SERVICE_OK;
done:
    taskEXIT_CRITICAL();
    if(result!=DMA_SERVICE_OK)return result;
    /* The closed admission and synchronized ISR prevent further rearming.
     * Device completion waits must not hold the scheduler's global locks. */
    return retirement_mask(s);
}
static enum dma_service_result execute(struct dma_service *s,const struct dma_service_message *m,
    struct a733_i2s_period *period)
{
    const struct dma_service_request *r=&m->request;
    if ((unsigned)r->operation > DMA_SERVICE_RETIRE || r->job >= s->job_count) return DMA_SERVICE_INVALID;
    if (!(s->clients[m->client].jobs & (UINT32_C(1)<<r->job))) return DMA_SERVICE_DENIED;
    if(r->operation==DMA_SERVICE_RETIRE)return retire(s,m);
    struct dma_service_private_job *j=&s->jobs[r->job];
    struct dma_service_channel *c=&s->channels[j->channel];
    refresh_stream(s,j->channel);
    int timed=r->operation == DMA_SERVICE_SUBMIT ||
        (j->kind == DMA_SERVICE_I2S_STREAM && (r->operation == DMA_SERVICE_OPEN || r->operation == DMA_SERVICE_CLOSE));
    if(r->operation==DMA_SERVICE_PERIOD_END){if(!r->timeout)return DMA_SERVICE_INVALID;}
    else if (timed ? !duration(r->timeout) : r->timeout != 0) return DMA_SERVICE_INVALID;
    if((r->operation==DMA_SERVICE_PERIOD_PUT||r->operation==DMA_SERVICE_PERIOD_END) ? !r->period_ticket : r->period_ticket!=0)return DMA_SERVICE_INVALID;
    if(j->kind!=DMA_SERVICE_I2S_STREAM && r->operation>DMA_SERVICE_CLOSE)return DMA_SERVICE_INVALID;
    if (r->operation == DMA_SERVICE_STATUS)
        return c->phase == DMA_SERVICE_RECOVERY ? DMA_SERVICE_FAULT : DMA_SERVICE_OK;
    if(j->kind==DMA_SERVICE_I2S_STREAM)return stream_execute(s,m,period);
    if (r->operation == DMA_SERVICE_OPEN) {
        if (c->phase != DMA_SERVICE_CLOSED) return DMA_SERVICE_BUSY;
        c->owner=m->client; c->profile=r->job;
        enum a733_dma_control_status d=a733_dma_claim(&s->controller,j->channel);
        if (d != A733_DMA_CONTROL_OK) { closed(c); return DMA_SERVICE_BUSY; }
        c->phase=DMA_SERVICE_READY;
        return DMA_SERVICE_OK;
    }
    if (c->owner != m->client) return DMA_SERVICE_DENIED;
    if (c->phase == DMA_SERVICE_RECOVERY) return DMA_SERVICE_FAULT;
    if (s->jobs[c->profile].kind != j->kind) return DMA_SERVICE_DENIED;
    switch (r->operation) {
    case DMA_SERVICE_SUBMIT: {
        if (c->phase != DMA_SERVICE_READY || c->holds_buffers) return DMA_SERVICE_BUSY;
        for (unsigned i=0;i<A733_DMA_CHANNELS;++i) {
            const struct dma_service_channel *other=&s->channels[i];
            if (other->holds_buffers && conflict(&j->transfer,&s->jobs[other->job].transfer,
                s->jobs[other->job].kind==DMA_SERVICE_I2S_STREAM)) return DMA_SERVICE_BUSY;
        }
        c->holds_buffers=1; c->job=r->job; c->job_ticket=m->ticket;
        enum a733_dma_control_status status=a733_dma_submit(&s->controller,j->channel,&j->transfer,r->timeout);
        if (status == A733_DMA_INVALID || status == A733_DMA_CONFLICT) {
            c->holds_buffers=0; c->job=DMA_SERVICE_NO_JOB; c->job_ticket=0;
            return status == A733_DMA_CONFLICT ? DMA_SERVICE_BUSY : DMA_SERVICE_INVALID;
        }
        os_accel_event(OS_ACCEL_DMA, OS_ACCEL_SUBMIT, 0);
        dma_state(c,status);
        break;
    }
    case DMA_SERVICE_CANCEL:
        if (c->phase != DMA_SERVICE_RUNNING) return DMA_SERVICE_BUSY;
        dma_state(c,a733_dma_cancel(&s->controller,j->channel));
        break;
    case DMA_SERVICE_REAP:
        if (c->phase != DMA_SERVICE_RESULT || !c->holds_buffers ||
            a733_dma_owns(&s->controller,&s->jobs[c->job].transfer)) return DMA_SERVICE_BUSY;
        /* Reply snapshots the terminal outcome/ticket before worker clears it. */
        c->holds_buffers=0; c->phase=DMA_SERVICE_READY;
        break;
    case DMA_SERVICE_CLOSE:
        if (c->phase != DMA_SERVICE_READY || c->holds_buffers) return DMA_SERVICE_BUSY;
        if (a733_dma_release(&s->controller,j->channel) != A733_DMA_CONTROL_OK) c->phase=DMA_SERVICE_RECOVERY;
        else closed(c);
        break;
    default: return DMA_SERVICE_INVALID;
    }
    return c->phase == DMA_SERVICE_RECOVERY ? DMA_SERVICE_FAULT : DMA_SERVICE_OK;
}
static void worker(void *argument)
{
    struct dma_service *s=argument;
    uint64_t level,stack;
    __asm__ volatile("mrs %0,CurrentEL\n mrs %1,spsel" : "=r"(level),"=r"(stack));
    configASSERT(level == 4);
#if configNUMBER_OF_CORES > 1
    configASSERT(stack == 0);
#else
    (void)stack;
#endif
#ifdef SUNSTONE_A733_OS
    configASSERT(sunstone_deadline_register());
#endif
    for (;;) {
        if(atomic_load_explicit(&s->activation_state,memory_order_acquire)==SERVICE_RETIRING){
            while(!atomic_load_explicit(&s->retirement_collected,memory_order_acquire))
                (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
            atomic_store_explicit(&s->activation_state,SERVICE_RETIRED,memory_order_release);
            dma_service_notify_clients(s);
            for(;;)vTaskSuspend(NULL);
        }
        if (atomic_load_explicit(&s->activation_state,memory_order_acquire)!=SERVICE_ACTIVE) {
            (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
            continue;
        }
        const int released=!atomic_load_explicit(&s->abandoned,memory_order_acquire)||release_abandoned(s);
        if(released&&atomic_load_explicit(&s->quiesce_requested,memory_order_acquire)){
            quiesce_idle(s);
            if(atomic_load_explicit(&s->activation_state,memory_order_acquire)==SERVICE_ACTIVE)
#ifdef SUNSTONE_A733_OS
                (void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
#else
                (void)ulTaskNotifyTake(pdTRUE,1);
#endif
            continue;
        }
        unsigned pending=s->irq_bound ? atomic_exchange_explicit(&s->irq_pending,0,memory_order_acq_rel) : 0;
        SS_LATENCY_EVENT_CLAIM(latency_irq, SS_LAT_DMA);
        unsigned active=0,event_driven_only=1,progressed=0;
        for (unsigned i=0;i<A733_DMA_CHANNELS;++i){
#ifdef SUNSTONE_A733_OS
            /* An armed native transfer completes only after its source IRQ
             * or exact timeout. Do not clear a fast job's event before the
             * first rearm has delivered the level-sensitive interrupt. */
            unsigned state=!(pending&IRQ_EVENT)&&awaits_irq(s,i)?1u:poll_channel(s,i);
#else
            unsigned state=poll_channel(s,i);
#endif
            if(state&2u)progressed=1;
            if(state&1u){active=1;if(s->irq_bound&&!event_driven(s,i))event_driven_only=0;}
        }
        /* All channels have observed the completion and maintained buffers. */
        SS_LATENCY_EVENT_FINISH(latency_irq, SS_LAT_DMA);
        /* A parked client's channel takes its next operation at the next pass, which the wait must not postpone
         * indefinitely: a drained result notifies only its (parked) client. */
        if(!released){active=1;event_driven_only=0;}
        struct dma_service_message message;
        if (!s->irq_bound) {
#ifdef SUNSTONE_A733_OS
            if(xQueueReceive(s->requests,&message,0)!=pdTRUE){
                if(progressed)continue;
                native_wait(s,active,0);continue;
            }
#else
            if (xQueueReceive(s->requests,&message,active ? 1 : portMAX_DELAY) != pdTRUE) continue;
#endif
        } else {
            /* Clients and the ISR both notify, so requests are taken without
             * blocking on the queue. */
            irq_observe(s,pending);
            if (xQueueReceive(s->requests,&message,0) != pdTRUE) {
#ifdef SUNSTONE_A733_OS
                if(progressed)continue;
                native_wait(s,active,event_driven_only);
#else
                (void)progressed;
                (void)ulTaskNotifyTake(pdTRUE,active ? irq_wait(s,event_driven_only) : portMAX_DELAY);
#endif
                continue;
            }
        }
        configASSERT(message.client < DMA_SERVICE_CLIENTS && message.ticket);
        /* A transfer can finish while the worker blocks. Observe it before
         * answering, so the reply needs no further worker tick. */
        enum dma_service_operation op=message.request.operation;
        if (message.request.job < s->job_count &&
            (op == DMA_SERVICE_STATUS || op == DMA_SERVICE_PERIOD_GET || op == DMA_SERVICE_REAP)
#ifdef SUNSTONE_A733_OS
            &&!awaits_irq(s,s->jobs[message.request.job].channel)
#endif
            )
            (void)poll_channel(s,s->jobs[message.request.job].channel);
        struct dma_service_reply reply={.ticket=message.ticket};
        reply.result=execute(s,&message,&reply.period);
        if (message.request.job < s->job_count &&
            (s->clients[message.client].jobs & (UINT32_C(1)<<message.request.job))) {
            struct dma_service_channel *c=&s->channels[s->jobs[message.request.job].channel];
            reply.phase=c->phase; reply.outcome=c->outcome; reply.job_ticket=c->job_ticket;
            reply.owns_session=c->owner == message.client; reply.holds_buffers=c->holds_buffers;
            const struct a733_i2s_stream *st=dma_service_i2s_stream(s,s->jobs[message.request.job].channel);
            if(s->jobs[message.request.job].kind==DMA_SERVICE_I2S_STREAM && st->profile.cyclic)
                reply.stream_frames=st->frames;
            if (message.request.operation == DMA_SERVICE_REAP && reply.result == DMA_SERVICE_OK) {
                if(s->jobs[message.request.job].kind!=DMA_SERVICE_I2S_STREAM)c->job=DMA_SERVICE_NO_JOB;
                c->job_ticket=0; c->outcome=DMA_SERVICE_NO_RESULT;
            }
        }
        configASSERT(xQueueSend(s->clients[message.client].replies,&reply,0) == pdTRUE);
        notify_client(s,message.client,DMA_SERVICE_REPLY_EVENT);
    }
}
int dma_service_bind_event(struct dma_service *s,unsigned client,void (*notify)(void *,unsigned),void *cookie)
{
    if(!s||s!=instance||!s->initialized||client>=DMA_SERVICE_CLIENTS||!notify||
       !s->clients[client].task||s->clients[client].notify||
       xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED)return 0;
    s->clients[client].notify=notify;s->clients[client].notify_cookie=cookie;return 1;
}
static int initialize(struct dma_service *s,const struct a733_dma_operations *ops,void *cookie,
    uintptr_t base,uint16_t channels,uint64_t drain,const struct dma_service_job *jobs,
    unsigned count,const struct dma_service_protected *protected,unsigned protected_count,
    UBaseType_t priority,UBaseType_t affinity,const struct dma_service_activation *activation)
{
    struct dma_service_activation saved_activation={0};
    if (activation) {
        memcpy(&saved_activation,activation,sizeof(saved_activation));
        if (!saved_activation.bootstrap || !saved_activation.prepared) return 0;
        activation=&saved_activation;
    }
    if (!s || instance || s->initialized || !ops || !jobs || !count || count > DMA_SERVICE_JOBS ||
        !protected || !protected_count || protected_count > 32 ||
        !priority || priority >= configMAX_PRIORITIES || !affinity || (affinity >> configNUMBER_OF_CORES) ||
        base != UINT32_C(0x04601000) || !channels || !duration(drain) ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    unsigned covered=0;
    for (unsigned n=0;n<protected_count;++n) {
        const struct dma_service_protected *g=&protected[n];
        if (!g->bytes || g->bytes > UINTPTR_MAX-g->cpu || g->bytes > UINT64_MAX-g->physical) return 0;
        if (g->cpu <= (uintptr_t)s && (uintptr_t)s-g->cpu <= g->bytes &&
            sizeof(*s) <= g->bytes-((uintptr_t)s-g->cpu)) covered=1;
    }
    if (!covered) return 0;
    unsigned i2s_channel=A733_DMA_CHANNELS,i2s_count=0,duplex_count=0;
    for (unsigned i=0;i<count;++i) {
        if (!job_valid(&jobs[i],s,channels)) return 0;
        const struct a733_dma_transfer *t=&jobs[i].transfer;
        for (unsigned n=0;n<protected_count;++n) {
            const struct dma_service_protected *g=&protected[n];
            for (size_t k=0;k<=t->mapping_count;++k) {
                const struct a733_dma_mapping *m=k == t->mapping_count ? &t->descriptors : &t->mappings[k];
                if (a733_extents_overlap_prechecked((uintptr_t)m->cpu,m->bytes,g->cpu,g->bytes) ||
                    a733_extents_overlap_prechecked(m->bus,m->bytes,g->physical,g->bytes)) return 0;
            }
        }
        if (jobs[i].kind == DMA_SERVICE_I2S_STREAM) {
            const struct a733_i2s_stream_profile *profile=&jobs[i].stream->stream;
            if(profile->rx_staging){
                const uintptr_t address=(uintptr_t)profile->rx_staging;
                const size_t bytes=profile->rx_staging_bytes;
                unsigned protected_stage=0;
                if(a733_extents_overlap_prechecked(address,bytes,(uintptr_t)s,sizeof(*s)))return 0;
                for(unsigned n=0;n<protected_count;++n){
                    const struct dma_service_protected *g=&protected[n];
                    if(address>=g->cpu&&address-g->cpu<g->bytes&&bytes<=g->bytes-(address-g->cpu))
                        protected_stage=1;
                }
                if(!protected_stage)return 0;
            }
            ++i2s_count;
            if(jobs[i].stream && jobs[i].stream->duplex){
                if(jobs[i].stream->duplex!=1)return 0;
                ++duplex_count;
            } else if(i2s_channel!=A733_DMA_CHANNELS && i2s_channel!=jobs[i].channel)return 0;
            if(!jobs[i].stream || !jobs[i].stream->duplex)i2s_channel=jobs[i].channel;
        }
    }
    if(duplex_count){
        if(duplex_count!=2 || i2s_count!=2)return 0;
        const struct dma_service_job *pair[2];unsigned n=0;
        for(unsigned i=0;i<count;++i)if(jobs[i].kind==DMA_SERVICE_I2S_STREAM && jobs[i].stream->duplex)pair[n++]=&jobs[i];
        if(pair[0]->channel==pair[1]->channel ||
           !dma_service_i2s_stream_pair(pair[0]->stream,pair[1]->stream) ||
           conflict(&pair[0]->transfer,&pair[1]->transfer,1))return 0;
    }
    if (!dma_service_i2s_bind(s,jobs,count) ||
        a733_dma_controller_init(&s->controller,ops,cookie,base,channels,drain) != A733_DMA_CONTROL_OK) return 0;
    for (unsigned i=0;i<count;++i) {
        struct dma_service_private_job *j=&s->jobs[i];
        j->kind=jobs[i].kind; j->channel=jobs[i].channel; j->transfer=jobs[i].transfer;
        for (size_t n=0;n<j->transfer.count;++n) j->segments[n]=jobs[i].transfer.segments[n];
        for (size_t n=0;n<j->transfer.mapping_count;++n) j->mappings[n]=jobs[i].transfer.mappings[n];
        j->transfer.segments=j->segments; j->transfer.mappings=j->mappings;
        if (jobs[i].stream) j->stream=*jobs[i].stream;
    }
    s->job_count=count;
    for (unsigned i=0;i<A733_DMA_CHANNELS;++i) closed(&s->channels[i]);
    s->requests=xQueueCreateStatic(DMA_SERVICE_CLIENTS,sizeof(struct dma_service_message),s->request_storage,&s->request_queue);
    configASSERT(s->requests);
    for (unsigned i=0;i<DMA_SERVICE_CLIENTS;++i) {
        struct dma_service_client *c=&s->clients[i];
        c->replies=xQueueCreateStatic(1,sizeof(struct dma_service_reply),c->storage,&c->queue);
        configASSERT(c->replies);
    }
    s->activation=activation ? *activation : (struct dma_service_activation){0};
    atomic_init(&s->activation_state,activation ? SERVICE_WAITING : SERVICE_ACTIVE);
    atomic_init(&s->irq_pending,0);
    atomic_init(&s->retirement_collected,0);
    atomic_init(&s->quiesce_requested,0);
    atomic_init(&s->quiesce_fault,DMA_QUIESCE_NO_FAULT);
    atomic_init(&s->abandoned,0);
#ifdef SUNSTONE_A733_OS
    const uint32_t worker_words = OS_TASK_STACK_WORDS(worker, DMA_SERVICE_STACK_WORDS);
    StackType_t *worker_stack = os_guarded_task_stack(worker_words);
    if (!worker_stack) return 0;
#else
    const uint32_t worker_words = DMA_SERVICE_STACK_WORDS;
    StackType_t *worker_stack = s->worker_stack;
#endif
    s->initialized=1; instance=s; creating_worker=1;
#if configNUMBER_OF_CORES > 1
    s->worker=xTaskCreateStaticAffinitySet(worker,"dma-service",worker_words,s,priority,
        worker_stack,&s->worker_state,affinity);
#else
    s->worker=xTaskCreateStatic(worker,"dma-service",worker_words,s,priority,worker_stack,&s->worker_state);
#endif
    creating_worker=0; configASSERT(s->worker); return 1;
}
int dma_service_init(struct dma_service *s,const struct a733_dma_operations *ops,void *cookie,
    uintptr_t base,uint16_t channels,uint64_t drain,const struct dma_service_job *jobs,
    unsigned count,const struct dma_service_protected *protected,unsigned protected_count,
    UBaseType_t priority,UBaseType_t affinity)
{
    return initialize(s,ops,cookie,base,channels,drain,jobs,count,protected,protected_count,priority,affinity,NULL);
}
int dma_service_init_deferred(struct dma_service *s,const struct a733_dma_operations *ops,void *cookie,
    uintptr_t base,uint16_t channels,uint64_t drain,const struct dma_service_job *jobs,
    unsigned count,const struct dma_service_protected *protected,unsigned protected_count,
    UBaseType_t priority,UBaseType_t affinity,const struct dma_service_activation *activation)
{
    if(!activation) return 0;
    return initialize(s,ops,cookie,base,channels,drain,jobs,count,protected,protected_count,priority,affinity,activation);
}
enum dma_service_result dma_service_activate(struct dma_service *s)
{
    if(!s || s!=instance || !s->initialized || !s->activation.bootstrap ||
        xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING ||
        xTaskGetCurrentTaskHandle()!=s->activation.bootstrap) return DMA_SERVICE_DENIED;
    uint64_t level;__asm__ volatile("mrs %0,CurrentEL" : "=r"(level));
    if(level!=4) return DMA_SERVICE_DENIED;
    unsigned expected=SERVICE_WAITING;
    if(!atomic_compare_exchange_strong_explicit(&s->activation_state,&expected,SERVICE_CHECKING,
        memory_order_acq_rel,memory_order_acquire))
        return expected==SERVICE_RETAINED ? DMA_SERVICE_FAULT : DMA_SERVICE_BUSY;
    int prepared=SS_STACK_CALL(dma_service_activation.prepared, s->activation.prepared)(s->activation.context,s->controller.base,s->controller.authorized_channels);
    unsigned state=prepared==1 ? SERVICE_ACTIVE : prepared==0 ? SERVICE_WAITING : SERVICE_RETAINED;
    atomic_store_explicit(&s->activation_state,state,memory_order_release);
    if(state==SERVICE_ACTIVE) {xTaskNotifyGive(s->worker);return DMA_SERVICE_OK;}
    return state==SERVICE_WAITING ? DMA_SERVICE_BUSY : DMA_SERVICE_FAULT;
}
int dma_service_bind(struct dma_service *s,unsigned slot,TaskHandle_t task,uint32_t jobs)
{
    if (!s || s != instance || !s->initialized || slot >= DMA_SERVICE_CLIENTS || !task || task == s->worker ||
        s->clients[slot].task || !jobs || (jobs >> s->job_count) ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    for (unsigned i=0;i<DMA_SERVICE_CLIENTS;++i) if (s->clients[i].task == task) return 0;
    s->clients[slot].task=task; s->clients[slot].jobs=jobs; return 1;
}
int dma_service_bind_irq(struct dma_service *s,const struct dma_service_irq *irq)
{
    if (!s || s != instance || !s->initialized || s->irq_bound || !irq || !irq->rearm ||
        !irq->cookie || !irq->fallback || irq->fallback > configTICK_RATE_HZ/4 ||
        !irq->fallback_ticks || irq->fallback_ticks > INT64_MAX/2 ||
        xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) return 0;
    s->irq=*irq; s->irq_bound=1; return 1;
}
int dma_service_bind_retirement(struct dma_service *s,int (*mask)(void *),void *cookie)
{
    if(!s || s!=instance || !s->initialized || !s->irq_bound || s->retirement_mask ||
       !mask || !cookie || xTaskGetSchedulerState()!=taskSCHEDULER_NOT_STARTED)return 0;
    s->retirement_mask=mask;s->retirement_cookie=cookie;return 1;
}
int dma_service_retired(const struct dma_service *s)
{
    return s && s==instance && s->initialized && s->retirement_mask &&
        atomic_load_explicit(&s->activation_state,memory_order_acquire)==SERVICE_RETIRED;
}
int dma_service_abandon(struct dma_service *s,unsigned client)
{
    uint64_t level;__asm__ volatile("mrs %0,CurrentEL":"=r"(level));
    if(level!=4||!s||s!=instance||!s->initialized||client>=DMA_SERVICE_CLIENTS||!s->clients[client].task||
       xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING)return -1;
    atomic_fetch_or_explicit(&s->abandoned,1u<<client,memory_order_acq_rel);
    xTaskNotifyGive(s->worker);
    return 0;
}
int dma_service_quiesce(struct dma_service *s)
{
    uint64_t level;__asm__ volatile("mrs %0,CurrentEL":"=r"(level));
    if(level!=4||!s||s!=instance||!s->initialized||!s->retirement_mask||
       xTaskGetSchedulerState()!=taskSCHEDULER_RUNNING)return -1;
    unsigned state=atomic_load_explicit(&s->activation_state,memory_order_acquire);
    if(state==SERVICE_RETIRED)return 1;
    if(state==SERVICE_RETAINED)return -1;
    taskENTER_CRITICAL();
    unsigned requested=atomic_exchange_explicit(&s->quiesce_requested,1,memory_order_acq_rel);
    taskEXIT_CRITICAL();
    if(!requested)xTaskNotifyGive(s->worker);
    return 0;
}
void dma_service_irq_notify_from_isr(struct dma_service *s,int mask_ok,BaseType_t *woken)
{
    configASSERT(s && s == instance && s->initialized && s->irq_bound && woken);
    if(atomic_load_explicit(&s->activation_state,memory_order_acquire)!=SERVICE_ACTIVE)return;
    UBaseType_t saved=0;
    if(s->retirement_mask)saved=taskENTER_CRITICAL_FROM_ISR();
    if(atomic_load_explicit(&s->activation_state,memory_order_acquire)!=SERVICE_ACTIVE){
        if(s->retirement_mask)taskEXIT_CRITICAL_FROM_ISR(saved);
        return;
    }
    SS_LATENCY_EVENT_BEGIN(SS_LAT_DMA);
    atomic_fetch_add_explicit(&s->irq_deliveries,1,memory_order_relaxed);
    atomic_fetch_or_explicit(&s->irq_pending,IRQ_EVENT|(mask_ok == 1 ? 0 : IRQ_FAILED),memory_order_release);
    vTaskNotifyGiveFromISR(s->worker,woken);
    if(s->retirement_mask)taskEXIT_CRITICAL_FROM_ISR(saved);
}
/* Each client entry point asks this before it enters a critical section: the kernel reports a core that holds one
 * as suspended (kernel/scheduler/freertos.c, ssKernelSchedulerState). */
static int scheduler_running(void)
{
    return xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}
static struct dma_service_client *caller(struct dma_service *s,unsigned *slot)
{
    if (!s || s != instance || !s->initialized ||
        atomic_load_explicit(&s->activation_state,memory_order_acquire)!=SERVICE_ACTIVE ||
        atomic_load_explicit(&s->quiesce_requested,memory_order_acquire)) return NULL;
    TaskHandle_t task=xTaskGetCurrentTaskHandle();
    for (unsigned i=0;i<DMA_SERVICE_CLIENTS;++i) if (s->clients[i].task == task) { *slot=i; return &s->clients[i]; }
    return NULL;
}
int dma_service_copy_period(struct dma_service *s,unsigned job,uint64_t ticket,void *out,size_t bytes)
{
    if(!scheduler_running())return 0;
    unsigned slot;struct dma_service_client *client=caller(s,&slot);
    if(!client || client->pending || job>=s->job_count || !out || !bytes ||
       !(client->jobs&(UINT32_C(1)<<job)) || (uintptr_t)out>UINTPTR_MAX-bytes ||
       a733_extents_overlap_prechecked((uintptr_t)out,bytes,(uintptr_t)s,sizeof(*s)))return 0;
    struct dma_service_private_job *j=&s->jobs[job];
    struct dma_service_channel *ch=&s->channels[j->channel];
    if(j->kind!=DMA_SERVICE_I2S_STREAM || ch->owner!=slot || ch->profile!=job)return 0;
    for(unsigned n=0;n<s->job_count;++n) {
        const struct a733_dma_transfer *t=&s->jobs[n].transfer;
        const struct a733_i2s_stream_profile *p=&s->jobs[n].stream.stream;
        if((p->rx_staging&&a733_extents_overlap_prechecked((uintptr_t)out,bytes,(uintptr_t)p->rx_staging,p->rx_staging_bytes))||
           a733_extents_overlap_prechecked((uintptr_t)out,bytes,(uintptr_t)t->descriptors.cpu,t->descriptors.bytes))return 0;
        for(size_t i=0;i<t->mapping_count;++i)
            if(a733_extents_overlap_prechecked((uintptr_t)out,bytes,(uintptr_t)t->mappings[i].cpu,t->mappings[i].bytes))return 0;
    }
    return a733_i2s_stream_copy(dma_service_i2s_stream(s,j->channel),ticket,out,bytes);
}
int dma_service_send(struct dma_service *s,const struct dma_service_request *request,TickType_t wait,uint64_t *ticket)
{
    if (!request || !ticket || wait == portMAX_DELAY || !scheduler_running()) return 0;
    unsigned slot;
    /* Only an opted-in returning service needs to serialize admission against
     * retirement. Never hold the kernel critical section across a queue wait. */
    int guarded=s && s==instance && s->initialized && s->retirement_mask;
    if(guarded)taskENTER_CRITICAL();
    struct dma_service_client *c=caller(s,&slot);
    if (!c || c->pending || c->next_ticket == UINT64_MAX){
        if(guarded)taskEXIT_CRITICAL();
        return 0;
    }
    struct dma_service_message m={*request,c->next_ticket+1,slot};
    c->pending=m.ticket;
    if(guarded){++s->retirement_senders;taskEXIT_CRITICAL();}
    BaseType_t sent=xQueueSend(s->requests,&m,wait);
    if(guarded)taskENTER_CRITICAL();
    if(guarded)--s->retirement_senders;
    if(sent!=pdTRUE){
        c->pending=0;
        if(guarded)taskEXIT_CRITICAL();
        if(guarded&&atomic_load_explicit(&s->quiesce_requested,memory_order_acquire)){
#ifdef SUNSTONE_A733_OS
            xTaskNotifyGive(s->worker);
#else
            if(s->irq_bound)xTaskNotifyGive(s->worker);
#endif
        }
        return 0;
    }
    c->next_ticket=m.ticket; *ticket=m.ticket;
    if(guarded)taskEXIT_CRITICAL();
#ifdef SUNSTONE_A733_OS
    xTaskNotifyGive(s->worker);
#else
    if (s->irq_bound) xTaskNotifyGive(s->worker);
#endif
    return 1;
}
int dma_service_collect(struct dma_service *s,uint64_t ticket,struct dma_service_reply *out,TickType_t wait)
{
    if (!out || !ticket || wait == portMAX_DELAY || !scheduler_running()) return 0;
    unsigned slot;
    struct dma_service_client *c=caller(s,&slot);
    if(!c && s && s==instance && s->initialized && s->retirement_ticket==ticket &&
       s->retirement_client<DMA_SERVICE_CLIENTS &&
       s->clients[s->retirement_client].task==xTaskGetCurrentTaskHandle())
        c=&s->clients[s->retirement_client];
    (void)slot;
    if (!c || c->pending != ticket) return 0;
    struct dma_service_reply reply;
    if (xQueueReceive(c->replies,&reply,wait) != pdTRUE) return 0;
    configASSERT(reply.ticket == ticket);
    if(s->retirement_mask)taskENTER_CRITICAL();
    c->pending=0; *out=reply;
    if(s->retirement_ticket==ticket && c==&s->clients[s->retirement_client] &&
       atomic_load_explicit(&s->activation_state,memory_order_acquire)==SERVICE_RETIRING){
        atomic_store_explicit(&s->retirement_collected,1,memory_order_release);
        xTaskNotifyGive(s->worker);
    }
    if(s->retirement_mask)taskEXIT_CRITICAL();
    return 1;
}
