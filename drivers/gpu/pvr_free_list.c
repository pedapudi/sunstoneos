/* SPDX-License-Identifier: MIT
 * Free-list layout, reserve accounting and recovery adapted from pvr_free_list.c
 * and pvr_rogue_fwif.h. Copyright (c) 2023 Imagination Technologies Ltd.
 * See LICENSE.pvr.
 */
#include "sunstone_stack_callbacks.h"
#include "pvr_free_list.h"
#include "pvr_internal.h"
#include <string.h>

enum { ZERO_TABLE, ALLOCATE, ZERO_PAGE, PUBLISH_PAGE, INSERT, INIT_RECORD,
       REBUILD, READ_CURRENT, WRITE_STACK, CLEAR_COUNTS, RECOVER_TARGETS, SEND, WAIT };
#define put pvr_putn
#define get pvr_get32
static unsigned reserve(const struct pvr_free_list_state *l, unsigned pages)
{
    uint64_t n=(uint64_t)pages*l->config.threshold/100;
    if(n>l->config.grow_pages)n=l->config.grow_pages;
    return (unsigned)n & ~3u;
}
static enum pvr_free_list_result fail(struct pvr_free_lists *s,unsigned error)
{
    if(s->phase!=PVR_FREE_LIST_FAILED) { s->phase=PVR_FREE_LIST_FAILED; s->error=error; }
    (void)pvr_ccb_abort(s->queue); return PVR_FREE_LIST_FAULT;
}
static int reserved_range(const struct pvr_free_lists *s,const struct pvr_ccb *q,
    const struct pvr_free_list_config *configs,unsigned count,struct pvr_free_list_storage storage,unsigned index)
{
    const struct pvr_free_list_config *c=&configs[index];
    const struct pvr_free_list_page *p=&c->first;
    if (!p->cpu) return !configs[0].first.cpu && !p->physical && !p->lease;
    size_t bytes=(size_t)c->maximum_pages*4096;
    if (!configs[0].first.cpu || ((uintptr_t)p->cpu & 4095) || !p->physical || (p->physical & 4095) ||
        p->physical>(UINT64_C(1)<<36)-bytes || !p->lease || p->lease>UINT64_MAX-(c->maximum_pages-1u) ||
        !a733_ranges_disjoint_nonempty(p->cpu,bytes,s,sizeof(*s)) ||
        !a733_ranges_disjoint_nonempty(p->cpu,bytes,q,sizeof(*q))) return 0;
    for (size_t j=0; j<(size_t)count+3; ++j) {
        struct pvr_free_list_span m=pvr_free_list_metadata(configs,count,storage,j);
        if (!a733_ranges_disjoint_nonempty(p->cpu,bytes,m.cpu,m.bytes)) return 0;
    }
    for (unsigned j=0; j<index; ++j) {
        const struct pvr_free_list_config *d=&configs[j];
        size_t other=(size_t)d->maximum_pages*4096;
        if (!a733_ranges_disjoint_nonempty(p->cpu,bytes,d->first.cpu,other) ||
            !a733_extents_disjoint_prechecked(p->physical,bytes,d->first.physical,other) ||
            (p->lease+(c->maximum_pages-1u)>=d->first.lease &&
             d->first.lease+(d->maximum_pages-1u)>=p->lease)) return 0;
    }
    return 1;
}
int pvr_free_lists_init(struct pvr_free_lists *s,const struct pvr_free_list_config *configs,unsigned count,
    struct pvr_free_list_storage storage,unsigned minimum,const struct pvr_free_list_ops *ops,void *ctx,struct pvr_ccb *q,
    uint64_t now,uint64_t timeout)
{
    uint64_t deadline;
    if(!a733_span_excl_nonempty(s,sizeof(*s)) || s->phase!=PVR_FREE_LIST_NEW || !count ||
       !minimum || minimum>PVR_PM_MAX_FREELIST_PAGES || !a733_span_excl_nonempty(configs,count*sizeof(*configs)) ||
       !a733_span_excl_nonempty(ops,sizeof(*ops)) || !a733_span_excl_nonempty(q,sizeof(*q)) || !timeout ||
       timeout>INT64_MAX ||
       !a733_deadline_after(now,timeout,&deadline) || !q->epoch ||
       (q->phase!=PVR_CCB_PREPARED && q->phase!=PVR_CCB_ACTIVE) ||
       !a733_extents_disjoint_prechecked((uintptr_t)s,sizeof(*s),(uintptr_t)ops,sizeof(*ops)) ||
       !a733_extents_disjoint_prechecked((uintptr_t)s,sizeof(*s),(uintptr_t)q,sizeof(*q)) || !ops->allocate ||
       !ops->publish_page ||
       !ops->read || !ops->write || !ops->publish || !ops->recover_targets) return 0;
    if ((uintptr_t)configs % _Alignof(struct pvr_free_list_config) ||
        (uintptr_t)storage.lists % _Alignof(struct pvr_free_list_state) ||
        (uintptr_t)storage.requests % _Alignof(struct pvr_free_list_request)) return 0;
    for (size_t i = 0; i < (size_t)count + 3; ++i) {
        struct pvr_free_list_span v = pvr_free_list_metadata(configs, count, storage, i);
        if (!a733_span_excl_nonempty(v.cpu, v.bytes) ||
            !a733_ranges_disjoint_nonempty(v.cpu, v.bytes, s, sizeof(*s)) ||
            !a733_ranges_disjoint_nonempty(v.cpu, v.bytes, ops, sizeof(*ops)) ||
            !a733_ranges_disjoint_nonempty(v.cpu, v.bytes, q, sizeof(*q))) return 0;
        for (size_t j = 0; j < i; ++j) {
            struct pvr_free_list_span prev = pvr_free_list_metadata(configs, count, storage, j);
            if (!a733_ranges_disjoint_nonempty(v.cpu, v.bytes, prev.cpu, prev.bytes)) return 0;
        }
    }
    for(unsigned i=0;i<count;++i) {
        const struct pvr_free_list_config *c=&configs[i];
        if(c->resource.kind!=PVR_GPU_RESOURCE_FREELIST || !c->resource.owner || !c->resource.token ||
           (c->resource.id & (UINT32_C(1)<<31)) || /* reconstruction failure, pvr_rogue_fwif.h:1037 */
           c->maximum_pages>PVR_PM_MAX_FREELIST_PAGES || c->initial_pages<minimum ||
           c->initial_pages>c->maximum_pages || c->grow_pages>c->maximum_pages || c->threshold>100 ||
           ((c->initial_pages|c->maximum_pages|c->grow_pages)&3) ||
           (c->initial_pages<c->maximum_pages ? !c->grow_pages : c->grow_pages!=0) ||
           !c->firmware_address || (c->firmware_address&7) || c->firmware_address>UINT32_MAX-63 ||
           (c->gpu_address&15) || c->gpu_address>=(UINT64_C(1)<<40) ||
           4*(uint64_t)c->maximum_pages>(UINT64_C(1)<<40)-c->gpu_address ||
           (uintptr_t)c->pages % _Alignof(struct pvr_free_list_page) ||
           !reserved_range(s,q,configs,count,storage,i)) return 0;
        for(unsigned j=0;j<i;++j) {
            const struct pvr_free_list_config *d=&configs[j];
            if(c->resource.id==d->resource.id || c->resource.token==d->resource.token ||
               (c->gpu_address < d->gpu_address+4*(uint64_t)d->maximum_pages &&
                d->gpu_address < c->gpu_address+4*(uint64_t)c->maximum_pages) ||
               ((uint64_t)c->firmware_address < (uint64_t)d->firmware_address+64 &&
                (uint64_t)d->firmware_address < (uint64_t)c->firmware_address+64)) return 0;
        }
        for(unsigned p=0;p<c->maximum_pages;++p)
            if(c->pages[p].cpu || c->pages[p].physical || c->pages[p].lease) return 0;
    }
    struct pvr_free_lists result={0};
    result.ops=*ops; result.context=ctx; result.queue=q; result.epoch=q->epoch;
    result.timeout=timeout; result.last_now=now; result.deadline=deadline; result.count=count;
    result.lists = storage.lists; result.requests = storage.requests;
    for (unsigned i=0; i<count; ++i)
        result.lists[i]=(struct pvr_free_list_state){.config=configs[i]};
    result.phase=PVR_FREE_LIST_BUILDING; result.stage=ZERO_TABLE; result.goal=configs[0].initial_pages;
    *s=result; return 1;
}
static unsigned find_id(const struct pvr_free_lists *s, uint32_t id)
{
    for (unsigned i=0; i<s->count; ++i)
        if (s->lists[i].config.resource.id==id) return i;
    return s->count;
}
const struct pvr_gpu_event_resource *pvr_free_list_lookup(void *ctx, uint32_t id)
{
    const struct pvr_free_lists *s=ctx;
    unsigned i=find_id(s,id);
    return i==s->count ? NULL : &s->lists[i].config.resource;
}
int pvr_free_lists_event(void *ctx,const struct pvr_gpu_event *e,
    const struct pvr_gpu_event_resource *const *targets,unsigned count)
{
    struct pvr_free_lists *s=ctx; uint64_t deadline;
    if(!s || !e || s->phase==PVR_FREE_LIST_NEW || s->phase==PVR_FREE_LIST_FAILED)return 0;
    if(s->busy) { (void)fail(s,PVR_FREE_LIST_REENTRY); return 0; }
    if(s->phase==PVR_FREE_LIST_BUILDING || s->request_count==s->count ||
       s->queue->epoch!=s->epoch || s->queue->phase!=PVR_CCB_ACTIVE ||
       !a733_deadline_after(s->last_now,s->timeout,&deadline) ||
       count>PVR_GPU_EVENTS_RECONSTRUCT || (count&&!targets))return 0;
    if((e->kind==PVR_GPU_EVENT_GROW ? count!=1 :
        e->kind!=PVR_GPU_EVENT_RECONSTRUCT || count!=e->data.reconstruct.count))return 0;
    struct pvr_free_list_request r={.event=*e,.deadline=deadline,.count=count};
    for(unsigned i=0;i<count;++i) {
        uint32_t id=e->kind==PVR_GPU_EVENT_GROW ? e->data.id : e->data.reconstruct.ids[i];
        unsigned index=find_id(s,id);
        if (index==s->count || !targets[i]) return 0;
        const struct pvr_gpu_event_resource *found=&s->lists[index].config.resource, *target=targets[i];
        if (found->id!=target->id || found->kind!=target->kind ||
            found->owner!=target->owner || found->token!=target->token) return 0;
        r.lists[i]=index;
    }
    s->requests[((size_t)s->request_head+s->request_count)%s->count]=r;
    ++s->request_count; return 1;
}
static int write_publish(struct pvr_free_lists *s,enum pvr_free_list_memory memory,
                         unsigned offset,const void *data,size_t bytes)
{
    uint64_t token=s->lists[s->list].config.resource.token;
    if(SS_STACK_CALL(pvr_free_list_ops.write, s->ops.write)(s->context,token,memory,offset,data,bytes)!=1) { fail(s,PVR_FREE_LIST_MEMORY_ERROR); return 0; }
    if(s->phase==PVR_FREE_LIST_FAILED)return 0;
    if(SS_STACK_CALL(pvr_free_list_ops.publish, s->ops.publish)(s->context,token,memory,offset,bytes)!=1) { fail(s,PVR_FREE_LIST_PUBLICATION); return 0; }
    return s->phase!=PVR_FREE_LIST_FAILED;
}
static int page_valid(struct pvr_free_lists *s,unsigned index)
{
    const struct pvr_free_list_page *p=&s->lists[s->list].config.pages[index];
    const struct pvr_free_list_page *first=&s->lists[s->list].config.first;
    if (first->cpu) {
        size_t offset=(size_t)index*4096;
        return (uintptr_t)p->cpu==(uintptr_t)first->cpu+offset &&
            p->physical==first->physical+offset && p->lease==first->lease+index;
    }
    if(!a733_span_excl_nonempty(p->cpu,4096) || ((uintptr_t)p->cpu&4095) || !p->physical || (p->physical&4095) ||
       p->physical>=(UINT64_C(1)<<36) || !p->lease ||
       !a733_extents_disjoint_prechecked((uintptr_t)p->cpu,4096,(uintptr_t)s,sizeof(*s)) ||
       !a733_extents_disjoint_prechecked((uintptr_t)p->cpu,4096,(uintptr_t)s->queue,sizeof(*s->queue)) ||
       !a733_ranges_disjoint_nonempty(p->cpu,4096,s->lists,s->count*sizeof(*s->lists)) ||
       !a733_ranges_disjoint_nonempty(p->cpu,4096,s->requests,s->count*sizeof(*s->requests)))return 0;
    for(unsigned i=0;i<s->count;++i) {
        const struct pvr_free_list_state *l=&s->lists[i];
        if(!a733_extents_disjoint_prechecked((uintptr_t)p->cpu,4096,(uintptr_t)l->config.pages,(size_t)l->config.maximum_pages*sizeof(*p)))return 0;
        for(unsigned j=0;j<l->acquired;++j) {
            if(i==s->list && j==index)continue;
            const struct pvr_free_list_page *a=&l->config.pages[j];
            if(p->physical==a->physical || p->lease==a->lease ||
                !a733_extents_disjoint_prechecked((uintptr_t)p->cpu,4096,(uintptr_t)a->cpu,4096))return 0;
        }
    }
    return 1;
}
static void response_grow(struct pvr_free_lists *s,unsigned delta)
{
    struct pvr_free_list_state *l=&s->lists[s->list];
    memset(s->response,0,sizeof(s->response)); put(s->response,PVR_CCB_MAGIC|110u,4);
    put(s->response+8,l->config.firmware_address,4); put(s->response+12,delta,4);
    put(s->response+16,l->active,4); put(s->response+20,l->ready,4); s->stage=SEND;
}
static void response_reconstruct(struct pvr_free_lists *s)
{
    const struct pvr_free_list_request *r=&s->requests[s->request_head];
    memset(s->response,0,sizeof(s->response)); put(s->response,PVR_CCB_MAGIC|112u,4);
    put(s->response+8,r->count,4);
    for(unsigned i=0;i<r->count;++i)put(s->response+12+4*i,r->event.data.reconstruct.ids[i],4);
    s->stage=SEND;
}
static enum pvr_free_list_result step(struct pvr_free_lists *s,uint64_t now)
{
    if(s->phase==PVR_FREE_LIST_IDLE) {
        if(!s->request_count)return PVR_FREE_LIST_OK;
        const struct pvr_free_list_request *r=&s->requests[s->request_head];
        s->deadline=r->deadline; s->request_index=0; s->phase=PVR_FREE_LIST_WORKING;
        if(!r->count) { response_reconstruct(s); return PVR_FREE_LIST_AGAIN; }
        s->list=r->lists[0]; s->cursor=0;
        struct pvr_free_list_state *l=&s->lists[s->list];
        if(r->event.kind==PVR_GPU_EVENT_RECONSTRUCT)s->stage=REBUILD;
        else {
            l->current=l->active; l->ready=0; s->old_active=l->active;
            if(!l->config.grow_pages || l->config.grow_pages>l->config.maximum_pages-l->active)
                response_grow(s,0);
            else { s->goal=l->active+l->config.grow_pages; s->stage=ALLOCATE; }
        }
        return PVR_FREE_LIST_AGAIN;
    }
    struct pvr_free_list_state *l=&s->lists[s->list];
    unsigned char data[PVR_FREE_LIST_CHUNK*4]={0};
    switch(s->stage) {
    case ZERO_TABLE: {
        unsigned n=l->config.maximum_pages-s->cursor; if(n>PVR_FREE_LIST_CHUNK)n=PVR_FREE_LIST_CHUNK;
        if(!write_publish(s,PVR_FREE_LIST_TABLE,s->cursor*4,data,n*4))return PVR_FREE_LIST_FAULT;
        s->cursor+=n; if(s->cursor==l->config.maximum_pages) { s->cursor=0; s->stage=ALLOCATE; }
        break;
    }
    case ALLOCATE: {
        if(l->acquired>=s->goal) { s->cursor=l->active; s->stage=INSERT; break; }
        unsigned slot=l->acquired;
        struct pvr_free_list_page page={0};
        int result=SS_STACK_CALL(pvr_free_list_ops.allocate, s->ops.allocate)(s->context,s->epoch,l->config.resource.owner,l->config.resource.token,slot,&page);
        /* Preserve returned ownership before inspecting result or making any
         * other callback. The current list/slot also identify a failed attempt. */
        l->config.pages[slot]=page;
        if(result || page.cpu || page.physical || page.lease)++l->acquired;
        if(s->phase==PVR_FREE_LIST_FAILED)return PVR_FREE_LIST_FAULT;
        if(result==0 && !page.cpu && !page.physical && !page.lease) {
            if(s->phase==PVR_FREE_LIST_BUILDING)return fail(s,PVR_FREE_LIST_ALLOCATION);
            response_grow(s,0); break;
        }
        if(result!=1 || !page_valid(s,slot))return fail(s,PVR_FREE_LIST_ALLOCATION);
        s->stage=ZERO_PAGE; break;
    }
    case ZERO_PAGE:
        memset(l->config.pages[l->acquired-1].cpu,0,4096); s->stage=PUBLISH_PAGE; break;
    case PUBLISH_PAGE:
        if(SS_STACK_CALL(pvr_free_list_ops.publish_page, s->ops.publish_page)(s->context,&l->config.pages[l->acquired-1])!=1)return fail(s,PVR_FREE_LIST_PUBLICATION);
        if(s->phase==PVR_FREE_LIST_FAILED)return PVR_FREE_LIST_FAULT;
        s->stage=ALLOCATE; break;
    case INSERT: {
        unsigned n=s->goal-s->cursor; if(n>PVR_FREE_LIST_CHUNK)n=PVR_FREE_LIST_CHUNK;
        for(unsigned i=0;i<n;++i)put(data+i*4,l->config.pages[s->cursor+i].physical>>12,4);
        unsigned offset=(l->config.maximum_pages-s->goal+s->cursor-l->active)*4;
        if(!write_publish(s,PVR_FREE_LIST_TABLE,offset,data,n*4))return PVR_FREE_LIST_FAULT;
        s->cursor+=n;
        if(s->cursor==s->goal) {
            l->active=s->goal; l->ready=reserve(l,l->active); l->current=l->active-l->ready;
            if(s->phase==PVR_FREE_LIST_BUILDING)s->stage=INIT_RECORD;
            else response_grow(s,l->active-s->old_active);
        }
        break;
    }
    case INIT_RECORD:
        put(data,l->config.gpu_address,8);
        put(data+8,(l->config.gpu_address+4*(uint64_t)(l->config.maximum_pages-l->current))&~UINT64_C(15),8);
        put(data+16,l->current-1,4); put(data+20,l->config.maximum_pages,4); put(data+24,l->config.grow_pages,4);
        put(data+28,l->current,4); put(data+40,l->config.resource.id,4); put(data+48,l->ready,4);
        if(!write_publish(s,PVR_FREE_LIST_FIRMWARE,0,data,64))return PVR_FREE_LIST_FAULT;
        if(++s->list==s->count) { s->list=0; s->phase=PVR_FREE_LIST_IDLE; return PVR_FREE_LIST_OK; }
        s->goal=s->lists[s->list].config.initial_pages; s->cursor=0; s->stage=ZERO_TABLE; break;
    case REBUILD: {
        if(s->cursor==l->active) { s->stage=READ_CURRENT; break; }
        unsigned block=s->cursor<l->config.initial_pages ? 0 : l->config.initial_pages+
            ((s->cursor-l->config.initial_pages)/l->config.grow_pages)*l->config.grow_pages;
        unsigned size=block ? l->config.grow_pages : l->config.initial_pages;
        unsigned n=block+size-s->cursor; if(n>PVR_FREE_LIST_CHUNK)n=PVR_FREE_LIST_CHUNK;
        for(unsigned i=0;i<n;++i)put(data+4*i,l->config.pages[s->cursor+i].physical>>12,4);
        unsigned offset=(l->config.maximum_pages-block-size+s->cursor-block)*4;
        if(!write_publish(s,PVR_FREE_LIST_TABLE,offset,data,n*4))return PVR_FREE_LIST_FAULT;
        s->cursor+=n; break;
    }
    case READ_CURRENT:
        if(SS_STACK_CALL(pvr_free_list_ops.read, s->ops.read)(s->context,l->config.resource.token,PVR_FREE_LIST_FIRMWARE,28,data,4)!=1)
            return fail(s,PVR_FREE_LIST_MEMORY_ERROR);
        if(s->phase==PVR_FREE_LIST_FAILED)return PVR_FREE_LIST_FAULT;
        s->firmware_current=get(data);
        if(s->firmware_current>l->active)return fail(s,PVR_FREE_LIST_MEMORY_ERROR);
        l->current=l->active-l->ready; s->stage=WRITE_STACK; break;
    case WRITE_STACK:
        put(data,s->firmware_current-1,4);
        if(!write_publish(s,PVR_FREE_LIST_FIRMWARE,16,data,4))return PVR_FREE_LIST_FAULT;
        s->stage=CLEAR_COUNTS; break;
    case CLEAR_COUNTS:
        if(!write_publish(s,PVR_FREE_LIST_FIRMWARE,32,data,8))return PVR_FREE_LIST_FAULT;
        s->stage=RECOVER_TARGETS; break;
    case RECOVER_TARGETS: {
        if(SS_STACK_CALL(pvr_free_list_ops.recover_targets, s->ops.recover_targets)(s->context,l->config.resource.token)!=1)return fail(s,PVR_FREE_LIST_RECOVERY);
        if(s->phase==PVR_FREE_LIST_FAILED)return PVR_FREE_LIST_FAULT;
        const struct pvr_free_list_request *r=&s->requests[s->request_head];
        if(++s->request_index==r->count)response_reconstruct(s);
        else { s->list=r->lists[s->request_index]; s->cursor=0; s->stage=REBUILD; }
        break;
    }
    case SEND: {
        enum pvr_ccb_result r=pvr_ccb_submit(s->queue,s->response,now,s->deadline,&s->response_token);
        if(r==PVR_CCB_AGAIN)break;
        if(r!=PVR_CCB_OK)return fail(s,PVR_FREE_LIST_QUEUE_ERROR);
        s->stage=WAIT; break;
    }
    case WAIT: {
        uint32_t status;
        enum pvr_ccb_result r=pvr_ccb_collect(s->queue,s->response_token,&status);
        if(r==PVR_CCB_AGAIN)break;
        if(r!=PVR_CCB_OK || status!=1)return fail(s,PVR_FREE_LIST_QUEUE_ERROR);
        s->request_head=(s->request_head+1)%s->count; --s->request_count;
        s->phase=PVR_FREE_LIST_IDLE; return s->request_count ? PVR_FREE_LIST_AGAIN : PVR_FREE_LIST_OK;
    }
    default:return fail(s,PVR_FREE_LIST_INVALID);
    }
    return PVR_FREE_LIST_AGAIN;
}
enum pvr_free_list_result pvr_free_lists_poll(struct pvr_free_lists *s,uint64_t now)
{
    if(!s || s->phase==PVR_FREE_LIST_NEW || s->phase==PVR_FREE_LIST_FAILED)return PVR_FREE_LIST_FAULT;
    if(s->busy)return fail(s,PVR_FREE_LIST_REENTRY);
    if(s->queue->epoch!=s->epoch ||
       (s->queue->phase!=PVR_CCB_PREPARED && s->queue->phase!=PVR_CCB_ACTIVE))return fail(s,PVR_FREE_LIST_QUEUE_ERROR);
    if(now<s->last_now || now<s->queue->last_now)return fail(s,PVR_FREE_LIST_CLOCK);
    s->last_now=now;
    uint64_t deadline=s->phase==PVR_FREE_LIST_IDLE && s->request_count ? s->requests[s->request_head].deadline : s->deadline;
    if((s->phase!=PVR_FREE_LIST_IDLE || s->request_count) && now>=deadline)return fail(s,PVR_FREE_LIST_TIMEOUT);
    s->busy=1; enum pvr_free_list_result result=step(s,now); s->busy=0; return result;
}
