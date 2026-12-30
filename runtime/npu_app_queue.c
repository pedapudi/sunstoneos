#include "sunstone_npu_queue_service.h"
#include "sunstone_npu_service.h"
#include <string.h>
enum { UNBOUND, IDLE, OPEN_REQUEST, READY, CLOSE_REQUEST, CLOSED, FAILED };
static _Atomic(struct ss_npu_queue *) bound;
#ifndef SS_NPU_QUEUE_AFTER_IDLE_CLEAR
#define SS_NPU_QUEUE_AFTER_IDLE_CLEAR(q) ((void)(q))
#endif
static int producer(struct ss_npu_queue *q)
{return q && q == bound && q->producer == q->backend.identity(q->context) && q->backend.on_core(q->context);}
static int ready(struct ss_npu_queue *q)
{return producer(q) && atomic_load_explicit(&q->state,memory_order_acquire)==READY;}
int ss_npu_queue_service_bind(struct ss_npu_queue *q,const struct ss_npu_queue_backend *b,void *ctx)
{
    if(bound||!q||!q->tables||atomic_load(&q->state)!=UNBOUND||!b||!b->identity||!b->on_core||!b->request||!b->open||!b->close||
       !b->start||!b->finish||!b->cache||!b->cache_complete||!b->doorbell||!b->notify||!b->wait)return 0;
    q->backend=*b;q->context=ctx;
    atomic_store_explicit(&q->state,IDLE,memory_order_relaxed);
    atomic_store_explicit(&bound,q,memory_order_release);
    return 1;
}
int ss_npu_queue_open_linked(unsigned depth,unsigned sequences,const struct ss_npu_queue_edge *links,size_t count,
    struct ss_npu_queue **out)
{
    if(!ss_npu_service_ready())return -1;
    struct ss_npu_queue *q=atomic_load_explicit(&bound,memory_order_acquire);
    if(!q||!out||!depth||depth>q->entry_capacity||!q->backend.on_core(q->context))return -1;
    unsigned s=atomic_load_explicit(&q->state,memory_order_acquire);
    if(s==IDLE){
        if(count>q->requested_capacity||(count&&!links))return -1;
        q->depth=depth;q->sequences=sequences;
        q->lane[SS_ACCEL_NORMAL].entry=q->entry;q->lane[SS_ACCEL_NORMAL].depth=depth;q->producer=q->backend.identity(q->context);
        if(!q->producer)return -1;
        if(count)memcpy(q->requested,links,count*sizeof(*links));
        q->requested_links=count;
        /* A stop can fail the idle queue while the producer copies links. */
        if(!atomic_compare_exchange_strong_explicit(&q->state,&s,OPEN_REQUEST,
            memory_order_release,memory_order_relaxed))return -1;
        q->backend.request(q->context);return 0;
    }
    if(!producer(q)||depth!=q->depth||sequences!=q->sequences)return -1;
    if(s==READY){*out=q;return 1;}return s==OPEN_REQUEST?0:-1;
}
int ss_npu_queue_open(unsigned depth,unsigned sequences,struct ss_npu_queue **out)
{return ss_npu_queue_open_linked(depth,sequences,NULL,0,out);}
static int started(struct ss_npu_queue *q)
{
    for(unsigned i=0;i<3;++i)
        if(atomic_load_explicit(&q->lane[i].published,memory_order_acquire))return 1;
    return 0;
}
int ss_npu_queue_partition(struct ss_npu_queue *q,unsigned high,unsigned low)
{
    if(!ready(q)||started(q)||high>=q->depth||low>=q->depth-high)return 0;
    unsigned normal=q->depth-high-low;
    q->lane[SS_ACCEL_NORMAL].depth=normal;
    q->lane[SS_ACCEL_HIGH].entry=q->entry+normal;
    q->lane[SS_ACCEL_HIGH].depth=high;
    q->lane[SS_ACCEL_LOW].entry=q->entry+normal+high;
    q->lane[SS_ACCEL_LOW].depth=low;
    return 1;
}
static int within(struct ss_npu_tensor t,struct ss_npu_cache_span s)
{return t.data&&t.bytes&&!((uintptr_t)t.data&63)&&t.bytes<=SIZE_MAX-63&&
    ((t.bytes+63)&~(size_t)63)<=s.bytes&&(uintptr_t)t.data>=s.cpu&&
    (uintptr_t)t.data-s.cpu<=s.bytes-((t.bytes+63)&~(size_t)63);}
/* The caller checks the tensor budget. Each table is initialized at first use. */
static void *carve(struct ss_npu_queue *q,size_t n)
{
    n=(n+7u)&~(size_t)7;
    void *p=q->at;q->at+=n;return p;
}
int ss_npu_queue_service_tables(struct ss_npu_queue *q,unsigned handles,size_t tensors,size_t links,unsigned depth,
                                void *memory,size_t bytes)
{
    const size_t need=ss_npu_queue_tables_bytes(handles,tensors,links,depth);
    if(!q||bound||atomic_load(&q->state)!=UNBOUND||q->tables||!handles||!tensors||!depth||bytes<need||!memory||
       ((uintptr_t)memory&7))return 0;
    q->tables=memory;q->table_bytes=need;q->at=q->tables;
    q->handle=carve(q,(size_t)handles*sizeof(*q->handle));q->group=carve(q,(size_t)handles*sizeof(*q->group));
    q->requested=carve(q,links*sizeof(*q->requested));
    q->sequence_parts=carve(q,(size_t)handles*sizeof(*q->sequence_parts));
    q->entry=carve(q,(size_t)depth*sizeof(*q->entry));q->entry_capacity=depth;
    q->handle_capacity=handles;q->tensor_capacity=(unsigned)tensors;q->requested_capacity=links;
    /* The per-tensor tables are carved as handles are added, from the tensor budget, in this order and sizes. */
    return 1;
}
int ss_npu_queue_service_handle(struct ss_npu_queue *q,const struct ss_npu_tensor *in,unsigned ni,
    const struct ss_npu_tensor *out,unsigned no,struct ss_npu_cache_span read,struct ss_npu_cache_span write)
{
    /* Inputs without a read span need an earlier producer. service_edges checks each alias exactly. */
    if(!q||atomic_load(&q->state)!=OPEN_REQUEST||q->edges_admitted||q->handles==q->handle_capacity||q->tensors_used>q->tensor_capacity||
       (ni&&!in)||!out||!no||ni>q->tensor_capacity-q->tensors_used||no>q->tensor_capacity-q->tensors_used-ni||
       (ni&&!read.bytes&&!q->handles)||!!read.cpu!=!!read.bytes||!write.cpu||!write.bytes||((read.cpu|read.bytes|write.cpu|write.bytes)&63)||
       read.bytes>UINTPTR_MAX-read.cpu||write.bytes>UINTPTR_MAX-write.cpu)return 0;
    for(unsigned i=0;i<ni;++i)
        if(!in[i].data||!in[i].bytes||((uintptr_t)in[i].data&63)||in[i].bytes>SIZE_MAX-63)return 0;
    for(unsigned i=0;i<no;++i)if(!within(out[i],write))return 0;
    struct ss_npu_queue_handle *h=&q->handle[q->handles++];
    h->input=carve(q,ni*sizeof(*in));h->output=carve(q,no*sizeof(*out));
    h->dirty[SS_NPU_INPUT]=carve(q,ni*sizeof(struct ss_npu_dirty_range));h->dirty[SS_NPU_OUTPUT]=carve(q,no*sizeof(struct ss_npu_dirty_range));
    h->alias=carve(q,ni*sizeof(struct ss_npu_queue_alias));
    q->tensors_used+=ni+no;
    if(ni)memcpy(h->input,in,ni*sizeof(*in));
    memcpy(h->output,out,no*sizeof(*out));
    h->inputs=ni;h->outputs=no;h->read=read;h->write=write;
    /* EL0 can write the pool between reservation and open. */
    memset(h->alias,0,ni*sizeof(*h->alias));
    for(unsigned i=0;i<ni;++i)h->dirty[SS_NPU_INPUT][i]=(struct ss_npu_dirty_range){0,in[i].bytes};
    for(unsigned i=0;i<no;++i)h->dirty[SS_NPU_OUTPUT][i]=(struct ss_npu_dirty_range){0,out[i].bytes};
    return 1;
}
static int overlaps(struct ss_npu_cache_span a,struct ss_npu_cache_span b)
{return a.cpu<b.cpu+b.bytes&&b.cpu<a.cpu+a.bytes;}
/* Only before the first submit, while both groups are idle. Insert the
 * source members in order so each list is traversed at most once. */
static void merge_group(struct ss_npu_queue *q,unsigned to,unsigned from)
{
    if(from==to)return;
    unsigned *at=&q->group[to].first;
    unsigned id=q->group[from].first;
    q->group[from].first=0;
    while(id){
        while(*at&&*at<id)at=&q->handle[*at-1].next;
        struct ss_npu_queue_handle *h=&q->handle[id-1];
        unsigned next=h->next;
        h->group=to;
        h->next=*at;
        *at=id;
        at=&h->next;
        id=next;
    }
}
int ss_npu_queue_service_edges(struct ss_npu_queue *q,const struct ss_npu_queue_edge *edges,size_t count)
{
    if(!q||atomic_load(&q->state)!=OPEN_REQUEST||q->edges_admitted||!q->handles||
       count>q->tensor_capacity||(!edges&&count))return 0;
    for(unsigned i=0;i<q->handles;++i){
        struct ss_npu_queue_handle *h=&q->handle[i];
        if(overlaps(h->read,h->write))return 0;
        for(unsigned j=0;j<i;++j){
            struct ss_npu_queue_handle *p=&q->handle[j];
            if(overlaps(h->read,p->read)||overlaps(h->read,p->write)||
               overlaps(h->write,p->read)||overlaps(h->write,p->write))return 0;
        }
        h->group=i;
        h->next=0;
        h->private_output=0;
        /* EL0 can write the pool before open. A stale device_owned flag
         * would skip cache maintenance on the first submit. */
        q->group[i]=(struct ss_npu_queue_group){.first=i+1};
    }
    for(size_t i=0;i<count;++i){
        const struct ss_npu_queue_edge *e=&edges[i];
        if(e->producer>=q->handles||e->consumer>=q->handles||e->producer==e->consumer)return 0;
        struct ss_npu_queue_handle *p=&q->handle[e->producer],*c=&q->handle[e->consumer];
        if(e->output>=p->outputs||e->input>=c->inputs||c->alias[e->input].handle||
           c->input[e->input].data!=p->output[e->output].data||
           c->input[e->input].bytes!=p->output[e->output].bytes)return 0;
        c->alias[e->input].handle=e->producer+1;c->alias[e->input].output=e->output;
        if(p->outputs==1)p->private_output=1;
        /* The output's initial dirty range owns this physical allocation. */
        c->dirty[SS_NPU_INPUT][e->input]=(struct ss_npu_dirty_range){0};
        merge_group(q,p->group,c->group);
    }
    for(unsigned i=0;i<q->handles;++i)
        for(unsigned j=0;j<q->handle[i].inputs;++j)
            if(!q->handle[i].alias[j].handle&&!within(q->handle[i].input[j],q->handle[i].read))return 0;
    q->edges_admitted=1;return 1;
}
void ss_npu_queue_service_fail(struct ss_npu_queue *q,int isr)
{
    if(!q)return;
    unsigned previous=atomic_exchange_explicit(&q->state,FAILED,memory_order_acq_rel);
    /* OPEN_REQUEST publishes the producer. Until then no task can be waiting. */
    if(previous!=UNBOUND&&previous!=IDLE&&previous!=FAILED)
        q->backend.notify(q->context,q->producer,isr);
}
/* A sequence shares its parts' lease and has no tensors of its own. */
static void add_sequence(struct ss_npu_queue *q)
{
    const unsigned to=q->handle[q->sequence_parts[0]-1].group;
    for(size_t i=1;i<q->sequence_count;++i)
        merge_group(q,to,q->handle[q->sequence_parts[i]-1].group);
    const unsigned h=q->handles;
    q->handle[h]=(struct ss_npu_queue_handle){0};
    q->group[h]=(struct ss_npu_queue_group){.first=h+1};
    merge_group(q,to,h);
    q->handles=h+1;
}
/* The owner's half of ss_npu_queue_register_sequence: the backend joins the parts' command streams. It reads the list once
 * and checks what it read. The handles and groups are the application's own records in the application's memory, so the
 * application adds the sequence to them and the owner follows no index or pointer of theirs. */
static int register_step(struct ss_npu_queue *q)
{
    int r=0;
    if(q->backend.sequence)
        r=q->backend.sequence(q->context,q->sequence_parts,q->sequence_count);
    if(r<0){ss_npu_queue_service_fail(q,0);return -1;}
    atomic_store_explicit(&q->registration,r==1?2u:3u,memory_order_release);
    q->backend.notify(q->context,q->producer,0);return 1;
}
int ss_npu_queue_service_step(struct ss_npu_queue *q)
{
    unsigned s=atomic_load_explicit(&q->state,memory_order_acquire);int r;
    if(s==FAILED)return -1;
    if(s==READY&&atomic_load_explicit(&q->registration,memory_order_acquire)==1)return register_step(q);
    if(s!=OPEN_REQUEST&&s!=CLOSE_REQUEST)return 0;
    r=s==OPEN_REQUEST?q->backend.open(q->context,q->depth):q->backend.close(q->context);
    if(r==0)return 0;
    if(r<0||(s==OPEN_REQUEST&&(!q->handles||(!q->edges_admitted&&!ss_npu_queue_service_edges(q,NULL,0))))){ss_npu_queue_service_fail(q,0);return -1;}
    /* A concurrent failure can never be overwritten by readiness. */
    unsigned expected=s;
    if(!atomic_compare_exchange_strong_explicit(&q->state,&expected,s==OPEN_REQUEST?READY:CLOSED,
        memory_order_release,memory_order_relaxed))return -1;
    q->backend.notify(q->context,q->producer,0);return 1;
}
int ss_npu_queue_register(struct ss_npu_queue *q,unsigned entry,ss_npu_handle *out)
{if(!ready(q)||!out||entry>=q->handles)return 0;*out=entry+1;return 1;}
int ss_npu_queue_register_sequence(struct ss_npu_queue *q,const ss_npu_handle *parts,size_t count,ss_npu_handle *out)
{
    if(!ready(q)||!out)return -1;
    const unsigned r=atomic_load_explicit(&q->registration,memory_order_acquire);
    if(!r){
        if(!q->backend.sequence||!parts||!count||count>q->handle_capacity||q->handles>=q->handle_capacity||
           started(q))return -1;
        for(size_t i=0;i<count;++i)if(!parts[i]||parts[i]>q->handles)return -1;
        memcpy(q->sequence_parts,parts,count*sizeof(*parts));q->sequence_count=count;
        atomic_store_explicit(&q->registration,1,memory_order_release);
        q->backend.request(q->context);return 0;
    }
    if(r==1)return 0;
    atomic_store_explicit(&q->registration,0,memory_order_relaxed);
    if(r!=2)return -1;
    add_sequence(q);*out=q->handles;return 1;
}
static void cache_output(struct ss_npu_queue *q,struct ss_npu_tensor t)
{q->backend.cache(q->context,(uintptr_t)t.data,(t.bytes+63)&~(size_t)63);}

/* Both names of a link designate the producer's output and dirty range.
 * The caller may retain the pointer across acquisitions after this call. */
static int access_tensor(struct ss_npu_queue *q,ss_npu_handle handle,
    enum ss_npu_tensor_kind kind,unsigned index,struct ss_npu_tensor *out,size_t offset,size_t bytes)
{
    if(!ready(q)||!handle||handle>q->handles||(unsigned)kind>SS_NPU_OUTPUT)return 0;
    struct ss_npu_queue_handle *h=&q->handle[handle-1];
    struct ss_npu_queue_group *g=&q->group[h->group];
    if(g->device_owned||index>=(kind==SS_NPU_INPUT?h->inputs:h->outputs))return 0;
    if(kind==SS_NPU_INPUT&&h->alias[index].handle){
        struct ss_npu_queue_alias a=h->alias[index];
        h=&q->handle[a.handle-1];index=a.output;kind=SS_NPU_OUTPUT;
    }
    struct ss_npu_tensor t=kind==SS_NPU_INPUT?h->input[index]:h->output[index];
    if(!out&&(!bytes||offset>t.bytes||bytes>t.bytes-offset))return 0;
    if(kind==SS_NPU_OUTPUT&&h->private_output){
        if(g->last_use){
            cache_output(q,t);
            q->backend.cache_complete(q->context);
            if(atomic_load_explicit(&q->state,memory_order_acquire)!=READY)return 0;
        }
        h->private_output=0;
    }
    if(out)*out=t;
    else{
        struct ss_npu_dirty_range *d=&h->dirty[kind][index];
        if(!d->end||offset<d->first)d->first=offset;
        if(offset+bytes>d->end)d->end=offset+bytes;
    }
    return 1;
}
int ss_npu_queue_tensor(struct ss_npu_queue *q,ss_npu_handle handle,enum ss_npu_tensor_kind kind,
    unsigned index,struct ss_npu_tensor *out)
{return out&&access_tensor(q,handle,kind,index,out,0,0);}
int ss_npu_queue_dirty(struct ss_npu_queue *q,ss_npu_handle handle,
    enum ss_npu_tensor_kind kind,unsigned index,size_t offset,size_t bytes)
{return access_tensor(q,handle,kind,index,NULL,offset,bytes);}
static unsigned clean_dirty(struct ss_npu_queue *q,struct ss_npu_queue_handle *h,unsigned kind)
{
    unsigned pending=0;
    unsigned count=kind==SS_NPU_INPUT?h->inputs:h->outputs;
    struct ss_npu_tensor *t=kind==SS_NPU_INPUT?h->input:h->output;
    for(unsigned i=0;i<count;++i){
        struct ss_npu_dirty_range *d=&h->dirty[kind][i];
        if(!d->end)continue;
        size_t first=d->first&~(size_t)63,end=(d->end+63)&~(size_t)63;
        q->backend.cache(q->context,(uintptr_t)t[i].data+first,end-first);
        pending=1;
        d->first=d->end=0;
    }
    return pending;
}
static void cache_group(struct ss_npu_queue *q,struct ss_npu_queue_group *g,unsigned to_device)
{
    unsigned pending=0;
    for(unsigned id=g->first;id;){
        struct ss_npu_queue_handle *h=&q->handle[id-1];
        if(to_device){
            pending|=clean_dirty(q,h,SS_NPU_INPUT);
            pending|=clean_dirty(q,h,SS_NPU_OUTPUT);
        }else if(!h->private_output){
            pending|=h->outputs;
            for(unsigned i=0;i<h->outputs;++i)cache_output(q,h->output[i]);
        }
        id=h->next;
    }
    if(pending)q->backend.cache_complete(q->context);
}
int ss_npu_queue_submit_until(struct ss_npu_queue *q,ss_npu_handle handle,struct ss_npu_fence after,
    enum ss_accel_priority priority,uint64_t not_after_us,uint64_t timeout,struct ss_npu_fence *out)
{
    if(!ready(q))return -1;
    if(!out||!handle||handle>q->handles||!timeout||timeout>SS_NPU_QUEUE_TIMEOUT_MAX_US||
       !ss_accel_priority_valid(priority))return SS_NPU_QUEUE_INVALID;
    struct ss_npu_lane *lane=&q->lane[priority];
    const uint64_t tail=atomic_load_explicit(&lane->published,memory_order_relaxed);
    const uint64_t released=atomic_load_explicit(&lane->released,memory_order_acquire);
    if(!lane->depth||tail==UINT64_MAX||
       (after.value?(after.queue!=q||after.priority!=priority||after.value>tail||
                     after.value<=released):after.queue!=NULL))return SS_NPU_QUEUE_INVALID;
    /* Registration can still merge two groups until the producer collects it. */
    const unsigned registration=atomic_load_explicit(&q->registration,memory_order_acquire);
    if(registration==1||registration==2||tail-released>=lane->depth)return 0;
    struct ss_npu_queue_group *g=&q->group[q->handle[handle-1].group];
    if(g->device_owned&&g->priority!=priority)return SS_NPU_QUEUE_INVALID;
    if(not_after_us&&ss_now_us()>=not_after_us)return SS_NPU_QUEUE_EXPIRED;
    if(!g->device_owned){
        cache_group(q,g,1);
        g->priority=priority;g->device_owned=1;
    }
    if(atomic_load_explicit(&q->state,memory_order_acquire)!=READY)return -1;
    struct ss_npu_queue_entry *entry=&lane->entry[tail%lane->depth];
    /* Preserve result until retirement. Every admitted dependency is at most
     * depth positions back, so even slot reuse cannot erase it too early. */
    entry->handle=handle;entry->after=after.value;entry->timeout=timeout;entry->not_after_us=not_after_us;
    g->last_use=tail+1;
    atomic_store_explicit(&lane->published,tail+1,memory_order_seq_cst);
    *out=(struct ss_npu_fence){q,tail+1,priority};
    /* SC exchanges and the consumer's SC clear/recheck forbid both sides
     * observing the pre-publication idle state. No producer syscall occurs
     * between queued jobs, including a chain published during an IRQ. */
    if(!atomic_exchange_explicit(&q->active,1,memory_order_seq_cst)&&q->backend.doorbell(q->context)!=1){
        ss_npu_queue_service_fail(q,0);return -1;
    }
    return atomic_load_explicit(&q->state,memory_order_acquire)==FAILED?-1:1;
}
int ss_npu_queue_submit(struct ss_npu_queue *q,ss_npu_handle handle,struct ss_npu_fence after,
    uint64_t timeout,struct ss_npu_fence *out)
{
    return ss_npu_queue_submit_until(q,handle,after,SS_ACCEL_NORMAL,0,timeout,out);
}
static struct ss_npu_lane *pending(struct ss_npu_queue *q)
{
    static const unsigned order[]={SS_ACCEL_HIGH,SS_ACCEL_NORMAL,SS_ACCEL_LOW};
    for(unsigned i=0;i<3;++i){
        struct ss_npu_lane *lane=&q->lane[order[i]];
        if(lane->depth&&atomic_load_explicit(&lane->published,memory_order_seq_cst)!=
           atomic_load_explicit(&lane->completed,memory_order_relaxed))return lane;
    }
    return NULL;
}
static struct ss_npu_lane *next_lane(struct ss_npu_queue *q)
{
    struct ss_npu_lane *lane=pending(q);
    if(lane)return lane;
    atomic_store_explicit(&q->active,0,memory_order_seq_cst);
    SS_NPU_QUEUE_AFTER_IDLE_CLEAR(q);
    lane=pending(q);
    if(lane)atomic_exchange_explicit(&q->active,1,memory_order_seq_cst);
    return lane;
}
static void retire(struct ss_npu_queue *q,struct ss_npu_lane *lane,int result,int isr)
{
    uint64_t done=atomic_load_explicit(&lane->completed,memory_order_relaxed);
    lane->entry[done%lane->depth].result=result;
    atomic_store_explicit(&lane->completed,done+1,memory_order_seq_cst);
    /* Pair with the waiter's arm then recheck. Neither can miss the other. */
    if(atomic_load_explicit(&lane->waiter,memory_order_seq_cst)==done+1){
        atomic_store_explicit(&lane->waiter,0,memory_order_release);
        q->backend.notify(q->context,q->producer,isr);
    }
}
int ss_npu_queue_service_progress(struct ss_npu_queue *q,int completed,int isr)
{
    if(!q||atomic_load_explicit(&q->state,memory_order_acquire)!=READY)return -1;
    if(completed){
        if(!q->consuming||q->backend.finish(q->context)!=1)goto fail;
        retire(q,q->consuming,1,isr);
        q->consuming=NULL;
    }
    if(q->consuming)return 1;
    struct ss_npu_lane *lane=next_lane(q);
    if(!lane)return 1;
    uint64_t done=atomic_load_explicit(&lane->completed,memory_order_relaxed);
    const struct ss_npu_queue_entry *e=&lane->entry[done%lane->depth];
    if(!e->handle||e->handle>q->handles||e->after>done||!e->timeout||e->timeout>SS_NPU_QUEUE_TIMEOUT_MAX_US)goto fail;
    int skipped;
    if(e->after&&lane->entry[(e->after-1)%lane->depth].result!=1)skipped=SS_NPU_QUEUE_CANCELLED;
    else if(e->not_after_us&&ss_now_us()>=e->not_after_us)skipped=SS_NPU_QUEUE_EXPIRED;
    else{
        q->consuming=lane;
        int result=q->backend.start(q->context,e->handle,e->timeout);
        if(result==SS_NPU_QUEUE_DEFER)q->consuming=NULL;
        else if(result!=1)goto fail;
        return 1;
    }
    retire(q,lane,skipped,isr);
    /* A caller-sized chain of cancellations must not run with IRQs masked. */
    return next_lane(q)?SS_NPU_QUEUE_MORE:1;
fail:ss_npu_queue_service_fail(q,isr);return -1;
}
static int fence_result(struct ss_npu_queue *q,struct ss_npu_lane *lane,uint64_t value)
{
    if(atomic_load_explicit(&q->state,memory_order_acquire)!=READY)return -1;
    uint64_t done=atomic_load_explicit(&lane->completed,memory_order_seq_cst);
    if(done<value)return 0;
    return lane->entry[(value-1)%lane->depth].result;
}
int ss_npu_queue_status(struct ss_npu_queue *q,struct ss_npu_fence f)
{
    if(!producer(q)||f.queue!=q||!f.value||!ss_accel_priority_valid(f.priority))return -1;
    struct ss_npu_lane *lane=&q->lane[f.priority];
    if(f.value<=atomic_load_explicit(&lane->released,memory_order_relaxed)||
       f.value>atomic_load_explicit(&lane->published,memory_order_acquire))return -1;
    return fence_result(q,lane,f.value);
}
/* Both callers have checked the producer. Recheck failure before touching the group. */
static int acquire_handle(struct ss_npu_queue *q,ss_npu_handle handle)
{
    if(atomic_load_explicit(&q->state,memory_order_acquire)!=READY||!handle||handle>q->handles)return -1;
    struct ss_npu_queue_group *g=&q->group[q->handle[handle-1].group];
    if(atomic_load_explicit(&q->lane[g->priority].completed,memory_order_acquire)<g->last_use)return 0;
    if(g->device_owned){
        cache_group(q,g,0);
        /* Another job can fail during output invalidation. Keep the lease on failure. */
        if(atomic_load_explicit(&q->state,memory_order_acquire)!=READY)return -1;
        g->device_owned=0;
    }
    return 1;
}
int ss_npu_queue_acquire_handle(struct ss_npu_queue *q,ss_npu_handle handle)
{return producer(q)?acquire_handle(q,handle):-1;}
int ss_npu_queue_acquire(struct ss_npu_queue *q,struct ss_npu_fence f)
{
    int r=ss_npu_queue_status(q,f);if(r!=1)return r;
    struct ss_npu_lane *lane=&q->lane[f.priority];
    return acquire_handle(q,lane->entry[(f.value-1)%lane->depth].handle);
}
int ss_npu_queue_release(struct ss_npu_queue *q,struct ss_npu_fence f)
{
    int r=ss_npu_queue_status(q,f);
    if(r!=1&&r!=SS_NPU_QUEUE_EXPIRED&&r!=SS_NPU_QUEUE_CANCELLED)return 0;
    struct ss_npu_lane *lane=&q->lane[f.priority];
    if(f.value!=atomic_load_explicit(&lane->released,memory_order_relaxed)+1)return 0;
    atomic_store_explicit(&lane->released,f.value,memory_order_release);return 1;
}
int ss_npu_queue_wait_until(struct ss_npu_queue *q,struct ss_npu_fence f,uint64_t until_us)
{
#ifdef SUNSTONE_NPU_WAKE_TIMING
    q->wake.resumed=0;
#endif
    int r=ss_npu_queue_status(q,f);if(r||!until_us)return r;
    struct ss_npu_lane *lane=&q->lane[f.priority];
    atomic_store_explicit(&lane->waiter,f.value,memory_order_seq_cst);
    /* Publication is monotonic. Recheck failure and completion after arming
     * the waiter, and revalidate the caller after each blocking wait. */
    r=fence_result(q,lane,f.value);
    while(!r){
        int wake=q->backend.wait(q->context,until_us);
#ifdef SUNSTONE_NPU_WAKE_TIMING
        /* The waiting task runs again: the GPU's wake definition (drivers/gpu/gpu_queue.c, direct_wait), kept only for the
         * return that finds the fence complete. */
        uint64_t resumed;
#ifdef __aarch64__
        __asm__ volatile("isb\n mrs %0,cntvct_el0":"=r"(resumed)::"memory");
#else
        resumed=1;
#endif
#endif
        r=producer(q)?fence_result(q,lane,f.value):-1;
#ifdef SUNSTONE_NPU_WAKE_TIMING
        if(r)q->wake.resumed=resumed;
#endif
        if(!r&&wake<=0){r=wake;break;}
    }
    atomic_store_explicit(&lane->waiter,0,memory_order_release);return r;
}
int ss_npu_queue_wait(struct ss_npu_queue *q,struct ss_npu_fence f)
{return ss_npu_queue_wait_until(q,f,UINT64_MAX);}
enum { INBOX_ARMED=1u, INBOX_PENDING=2u };
int ss_npu_queue_wake(struct ss_npu_queue *q)
{
    if(!q||q!=bound||atomic_load_explicit(&q->state,memory_order_acquire)!=READY||!q->backend.wake)return 0;
    /* Keep ARMED set until the producer returns. Another sender may
     * preempt the first between publishing the hint and notifying. */
    if(atomic_fetch_or(&q->inbox,INBOX_PENDING)&INBOX_ARMED)
        q->backend.wake(q->producer);
    return 1;
}
int ss_npu_queue_wait_any(struct ss_npu_queue *q,uint64_t until_us)
{
    if(!ready(q)||!q->backend.wake)return -1;
    /* A receipt remains ready until release. Reuse the per-lane waiter
     * so ordinary fence waits and IRQ retirement pay no extra cost. */
    for(unsigned i=0;i<3;++i){
        struct ss_npu_lane *lane=&q->lane[i];
        uint64_t head=atomic_load_explicit(&lane->released,memory_order_relaxed);
        if(head!=atomic_load_explicit(&lane->published,memory_order_relaxed))
            atomic_store_explicit(&lane->waiter,head+1,memory_order_seq_cst);
    }
    int events=0, wait=1;
    atomic_fetch_or(&q->inbox,INBOX_ARMED);
    for(;;){
        for(unsigned i=0;i<3;++i){
            struct ss_npu_lane *lane=&q->lane[i];
            if(atomic_load_explicit(&lane->completed,memory_order_seq_cst)!=
               atomic_load_explicit(&lane->released,memory_order_relaxed))events|=SS_NPU_EVENT_DONE;
        }
        if(!ready(q)||wait<0){events=-1;break;}
        if(events||!until_us||!wait||(atomic_load(&q->inbox)&INBOX_PENDING))break;
        wait=q->backend.wait(q->context,until_us);
    }
    for(unsigned i=0;i<3;++i)atomic_store_explicit(&q->lane[i].waiter,0,memory_order_release);
    if(events<0){
        /* A wait error must not consume a concurrent request. */
        atomic_fetch_and(&q->inbox,~INBOX_ARMED);
    }else if(atomic_exchange(&q->inbox,0)&INBOX_PENDING)events|=SS_NPU_EVENT_WAKE;
    return events;
}
int ss_npu_queue_close(struct ss_npu_queue *q)
{
    if(!producer(q))return -1;
    unsigned s=atomic_load_explicit(&q->state,memory_order_acquire);
    if(s==CLOSED)return 1;if(s==CLOSE_REQUEST)return 0;if(s!=READY)return -1;
    if(atomic_load_explicit(&q->registration,memory_order_acquire)==1)return 0;
    for(unsigned i=0;i<3;++i)
        if(atomic_load_explicit(&q->lane[i].published,memory_order_acquire)!=
           atomic_load_explicit(&q->lane[i].released,memory_order_acquire))return 0;
    for(unsigned i=0;i<q->handles;++i)if(q->group[i].device_owned)return 0;
    unsigned expected=READY;
    if(!atomic_compare_exchange_strong_explicit(&q->state,&expected,CLOSE_REQUEST,memory_order_acq_rel,memory_order_acquire))return -1;
    q->backend.request(q->context);return 0;
}
