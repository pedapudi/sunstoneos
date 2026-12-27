/* Actual application queue calls (drivers/gpu/gpu_queue.c) on the real FreeRTOS kernel
 * under the host shim (checks/host/). Tasks, completion queues, ticks and timeouts are the
 * kernel's. The GPU service and its worker are modeled at their boundary: the service
 * replies to requests and the worker's effects complete jobs and clear recovery. */
#include "pvr_compute_queue.h"
#include "pvr_gpu_service.h"
#include "gpu-share.h"
#include "os.h"
#include "sunstone_rt.h"
#include "aarch64_device_memory.h"
#ifndef GPU_CLIENT_BASELINE
#include "pvr_compute_fast.h"
#endif
#include "host_rtos.h"
#include "queue.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static struct pvr_compute_queue q;
static struct pvr_gpu_service service;
static QueueHandle_t requests_queue;
static StaticQueue_t requests_state;
#ifdef GPU_CLIENT_BASELINE
static StaticQueue_t owner_state;
#endif
static uint8_t requests_storage[sizeof(struct pvr_gpu_service_request)];
#ifdef GPU_CLIENT_BASELINE
static uint8_t owner_storage[sizeof(struct gpu_queue_record)];
#endif
static TaskHandle_t owner_task,peer_task,second_peer_task,stranger_task,worker_task;
#ifndef GPU_CLIENT_BASELINE
static struct pvr_compute_queue_client submitters[3];
#endif
static unsigned phase=PVR_GPU_SERVICE_READY,operation,delay_reply;
static uint64_t ticket_counter;
#ifndef GPU_CLIENT_BASELINE
/* With job_irq_ack unset the queued client path
 * must never reach the caller-submission fast path or EL0 translation, nor take its
 * fast-path notification index. */
uint32_t __real_ulTaskGenericNotifyTake(UBaseType_t index,BaseType_t clear,TickType_t wait);
uint32_t __wrap_ulTaskGenericNotifyTake(UBaseType_t index,BaseType_t clear,TickType_t wait)
{
    if (index == PVR_COMPUTE_FAST_NOTIFY)
        assert(service.config.job_irq_ack && atomic_load(&q.clients[0].lock_waiter));
    return __real_ulTaskGenericNotifyTake(index,clear,wait);
}
static int mock_irq(void *unused) { (void)unused; return 1; }
int pvr_gpu_call(unsigned operation, void *argument)
{
    (void)argument;
    assert(service.config.job_irq_ack && atomic_load(&q.fast.locked));
    return operation == 2 ? GPU_QUEUE_BUSY : PVR_COMPUTE_FAST_LOCKED;
}
int aarch64_device_translate_el0(uintptr_t address,int write,struct aarch64_translation *out)
{(void)address;(void)write;(void)out;assert(!"queued path translated an EL0 address");return -1;}
int pvr_compute_fast_lock(struct pvr_compute_queue *queue)
{ (void)queue; assert(!"worker client attempted a direct transport lock"); return 0; }
void pvr_compute_fast_unlock(struct pvr_compute_queue *queue)
{ (void)queue; assert(!"worker client attempted a direct transport unlock"); }
void pvr_compute_queue_read_leave(struct pvr_compute_queue *queue, BaseType_t *woken)
{ (void)queue; (void)woken; assert(!"worker client attempted to observe attached contexts"); }
int pvr_compute_fast_submit(struct pvr_compute_queue *queue,unsigned slot,const struct gpu_queue_job *job,uint32_t *serial)
{(void)queue;(void)slot;(void)job;(void)serial;assert(!"queued path used fast submission");return -1;}
int pvr_compute_fast_submit_batch(struct pvr_compute_queue *queue,unsigned slot,const struct gpu_queue_job *jobs,
    unsigned count,struct gpu_queue_fence *fences,uint32_t *accepted)
{(void)queue;(void)slot;(void)jobs;(void)count;(void)fences;(void)accepted;assert(!"queued path used fast batch submission");return -1;}
int pvr_compute_fast_collect(struct pvr_compute_queue *queue,unsigned slot,uint32_t serial,uint32_t sequence,
    struct gpu_queue_record *out)
{(void)queue;(void)slot;(void)serial;(void)sequence;(void)out;assert(!"queued path collected a fast fence");return -1;}
#endif
int pvr_gpu_service_bind(struct pvr_gpu_service *s,unsigned slot,TaskHandle_t task)
{
    if (!task || slot >= s->client_count || s->clients[slot].task || task==s->worker) return 0;
    for (unsigned i=0;i<s->client_count;++i) if(s->clients[i].task==task)return 0;
    s->clients[slot].task=task;return 1;
}
int pvr_gpu_service_send_epoch(struct pvr_gpu_service *s,uint64_t epoch,
    const struct pvr_gpu_service_request *r,TickType_t wait,uint64_t *out)
{
    (void)s;(void)epoch;(void)wait;operation=r->operation;*out=++ticket_counter;return 1;
}
int pvr_gpu_service_collect(struct pvr_gpu_service *s,uint64_t ticket,
    struct pvr_gpu_service_reply *out,TickType_t wait)
{
    (void)s;(void)ticket;
    if (delay_reply == operation + 1) {vTaskDelay(wait);delay_reply=0;return 0;}
    if(operation==PVR_GPU_SERVICE_CLOSE) {
        phase=PVR_GPU_SERVICE_STOPPED;
#ifdef GPU_CLIENT_BASELINE
        atomic_store(&q.slot_state,PVR_COMPUTE_QUEUE_CLOSED);
#else
        for (unsigned i=0;i<q.client_count;++i)
            atomic_store(&q.clients[i].slot_state,PVR_COMPUTE_QUEUE_CLOSED);
#endif
    }
    if(operation==PVR_GPU_SERVICE_OPEN) {
        phase=PVR_GPU_SERVICE_READY;
#ifdef GPU_CLIENT_BASELINE
        atomic_store(&q.slot_state,PVR_COMPUTE_QUEUE_IDLE);
#else
        for (unsigned i=0;i<q.client_count;++i)
            atomic_store(&q.clients[i].slot_state,PVR_COMPUTE_QUEUE_IDLE);
#endif
    }
    memset(out,0,sizeof(*out));out->result=PVR_GPU_SERVICE_OK;out->phase=phase;return 1;
}
#ifndef GPU_CLIENT_BASELINE
int pvr_compute_queue_client_view(struct pvr_compute_queue *p,unsigned client,struct pvr_compute_queue_client_view *v)
{
    if (client >= p->client_count) return 0;
    struct pvr_compute_queue_client *entry = &p->clients[client];
    *v = (struct pvr_compute_queue_client_view){entry->completions, &entry->slot_state,
        &entry->client_owed, &entry->sequence, &entry->not_after, &entry->slot};
    return 1;
}
int pvr_compute_queue_clients_idle(struct pvr_compute_queue *p)
{
    for(unsigned i=0;i<p->client_count;++i){struct pvr_compute_queue_client_view v;
        if(!pvr_compute_queue_client_view(p,i,&v))continue;
        unsigned state=atomic_load(v.slot_state);
        if((state!=PVR_COMPUTE_QUEUE_IDLE&&state!=PVR_COMPUTE_QUEUE_CLOSED)||atomic_load(v.client_owed)||uxQueueMessagesWaiting(v.completions))return 0;
    }
    return 1;
}

/* Calls made as the peer and as a task that is registered for nothing. */
static struct gpu_queue_context peer_ctx,second_peer_ctx,owner_ctx;
static struct gpu_queue_lease_info lease_info[GPU_QUEUE_INLINE_LEASES];
static struct gpu_queue_job job;
static struct gpu_queue_record record;
static int rc;
static void peer_join(void *unused){(void)unused;rc=gpu_queue_context_join(&peer_ctx,lease_info);}
static void second_peer_join(void *unused){(void)unused;rc=gpu_queue_context_join(&second_peer_ctx,lease_info);}
static void second_peer_submit(void *unused){(void)unused;rc=gpu_queue_submit(second_peer_ctx,&job);}
static void second_peer_wait(void *unused){(void)unused;rc=gpu_queue_wait(second_peer_ctx,&record,0);}
static void stranger_join(void *unused){(void)unused;struct gpu_queue_context c;rc=gpu_queue_context_join(&c,lease_info);}
static void peer_close(void *unused){(void)unused;rc=gpu_queue_close(peer_ctx,10);}
static void peer_submit_owner(void *unused){(void)unused;rc=gpu_queue_submit(owner_ctx,&job);}
static void peer_submit_stale(void *unused){(void)unused;rc=gpu_queue_submit((struct gpu_queue_context){8,1},&job);}
static void peer_submit(void *unused){(void)unused;rc=gpu_queue_submit(peer_ctx,&job);}
static void peer_wait(void *unused){(void)unused;rc=gpu_queue_wait(peer_ctx,&record,0);}
static void recovery_done(void *unused){(void)unused;atomic_store(&q.recovering,0);phase=PVR_GPU_SERVICE_READY;}
#endif
static void initialize(void)
{
    q.service=&service;q.generation=7;q.create_done=1;q.lease_count=1;
#ifdef GPU_CLIENT_BASELINE
    q.lease[0].bytes=4096;
#else
    static struct gpu_queue_lease_info lease = {.address=0x44000000,.bytes=4096};
    q.lease = &lease;
    q.max_bindings = 1;
#endif
    requests_queue=xQueueCreateStatic(1,sizeof(struct pvr_gpu_service_request),requests_storage,&requests_state);
    static struct pvr_gpu_service_client clients[4];
    service.clients=clients;service.client_count=sizeof(clients)/sizeof(clients[0]);
    service.clients[0].task=owner_task;service.worker=worker_task;service.worker_priority=2;service.requests=requests_queue;
    assert(xTaskGetSchedulerState()==taskSCHEDULER_NOT_STARTED);
#ifdef GPU_CLIENT_BASELINE
    q.slot_state=PVR_COMPUTE_QUEUE_IDLE;
    q.completions=xQueueCreateStatic(1,sizeof(struct gpu_queue_record),owner_storage,&owner_state);
    assert(pvr_compute_queue_client_bind(&q));
#else
    assert(!pvr_compute_queue_client_bind(&q, submitters, 4)); /* One service caller is thermal. */
    assert(pvr_compute_queue_client_bind(&q, submitters, sizeof(submitters)/sizeof(submitters[0])));
#endif
}
#ifndef GPU_CLIENT_BASELINE
const struct ss_rt_cores ss_rt_cores = {.mask=SS_CORE(5)};
/* The worker's effect: it publishes the completion record, then returns the slot. */
static void complete(unsigned client,unsigned sequence,unsigned result)
{
    struct pvr_compute_queue_client_view v;assert(pvr_compute_queue_client_view(&q,client,&v));
    struct gpu_queue_record r={.sequence=sequence,.result=result};
    assert(atomic_load(v.client_owed)&&!uxQueueMessagesWaiting(v.completions));
    assert(xQueueSend(v.completions,&r,0)==pdTRUE);
    atomic_store(v.sequence,sequence);atomic_store(v.slot_state,PVR_COMPUTE_QUEUE_IDLE);
}
static void peer_entry(void){}
static void admission(void)
{
    struct gpu_queue_program program={0};
    struct ss_gpu_share share={"peer",2,4096,peer_entry,&program};
    const uint32_t pinned=SS_CORE(2), migrating=pinned|SS_CORE(3);
    uint32_t core=8;
    assert(os_gpu_share_admit(&share,"owner",2,pinned,0,&core) && core==3);
    share.stack_bytes=32768;
    assert(os_worker_cores(migrating,ss_rt_cores.mask)==(SS_CORE(0)|SS_CORE(1)|SS_CORE(4)));
    uint32_t assigned=0;
    /* Main on 2 and 3, RT on 5. Use both free application A55s, then A76s, then core 0. */
    const unsigned order[]={4,1,6,7,0};
    for(unsigned i=0;i<sizeof(order)/sizeof(order[0]);++i){
        assert(os_gpu_share_admit(&share,"owner",2,migrating,assigned,&core) && core==order[i]);
        assigned |= SS_CORE(core);
    }
    assert(!os_gpu_share_admit(&share,"owner",2,migrating,assigned,&core));
    const uint32_t all_non_rt_a55=SS_CORES_A55 & ~ss_rt_cores.mask;
    assert(!os_worker_cores(all_non_rt_a55,ss_rt_cores.mask));
    assert(os_gpu_share_admit(&share,"owner",2,all_non_rt_a55,0,&core) && core==6);
    for(unsigned i=0;i<10;++i){struct ss_gpu_share a=share;uint32_t affinity=migrating;unsigned owner_priority=2;const char *owner="owner";
        switch(i){case 0:affinity=0;break;case 1:affinity=1u<<31;break;
        case 2:a.stack_bytes=16392;break;case 3:a.stack_bytes=8;break;case 4:a.stack_bytes=24;break;
        case 5:a.name="Peer";break;case 6:a.name="peer_x";break;case 7:a.priority=3;break;case 8:owner="peer";break;
        case 9:a.program=NULL;break;}
        core=8;
        assert(!os_gpu_share_admit(&a,owner,owner_priority,affinity,0,&core)&&core==8);
    }
}
#endif

static void test(void *unused)
{
    (void)unused;
    assert(xTaskGetSchedulerState()==taskSCHEDULER_RUNNING);
#ifdef GPU_CLIENT_BASELINE
    assert(gpu_queue_close((struct gpu_queue_context){.generation=7},10)==GPU_QUEUE_OK);
    assert(!atomic_load(&q.final_close));
    puts("PASS reversible close regression");
#else
    struct gpu_queue_context owner=owner_ctx=(struct gpu_queue_context){7,0};
    host_call(stranger_task,stranger_join,NULL);assert(rc==GPU_QUEUE_REFUSED);
    host_call(peer_task,peer_join,NULL);assert(rc==GPU_QUEUE_OK&&peer_ctx.client==1);
    host_call(second_peer_task,second_peer_join,NULL);assert(rc==GPU_QUEUE_OK&&second_peer_ctx.client==2);
    host_call(peer_task,peer_close,NULL);assert(rc==GPU_QUEUE_REFUSED);
    job=(struct gpu_queue_job){.sequence=1,.bindings=1,.groups={1,1,1}};
    host_call(peer_task,peer_submit_owner,NULL);assert(rc==GPU_QUEUE_REFUSED);
    host_call(peer_task,peer_submit_stale,NULL);assert(rc==GPU_QUEUE_REFUSED);
    host_call(peer_task,peer_submit,NULL);assert(rc==GPU_QUEUE_OK);
    assert(gpu_queue_submit(peer_ctx,&job)==GPU_QUEUE_REFUSED); /* The owner may not use the peer context. */
    assert(gpu_queue_submit(owner,&job)==GPU_QUEUE_OK);
    assert(q.clients[0].slot.sequence==1&&q.clients[1].slot.sequence==1);
    complete(1,1,GPU_QUEUE_OK);
    host_call(peer_task,peer_wait,NULL);assert(rc==GPU_QUEUE_OK&&record.sequence==1);
    host_call(second_peer_task,second_peer_submit,NULL);assert(rc==GPU_QUEUE_OK);
    assert(q.clients[2].slot.sequence==1);
    complete(0,1,GPU_QUEUE_OK);
    assert(gpu_queue_wait(owner,&record,0)==GPU_QUEUE_OK&&record.sequence==1);
    assert(gpu_queue_close(owner,10)==GPU_QUEUE_BUSY);
    complete(2,1,GPU_QUEUE_OK);
    host_call(second_peer_task,second_peer_wait,NULL);assert(rc==GPU_QUEUE_OK&&record.sequence==1);
    job.sequence=2;
    for(unsigned cycle=0;cycle<10;++cycle){
        assert(gpu_queue_close(owner,10)==GPU_QUEUE_OK&&!atomic_load(&q.final_close));
        assert(gpu_queue_submit(owner,&job)==GPU_QUEUE_PARKED);
        assert(gpu_queue_open(owner,10)==GPU_QUEUE_OK);
    }
    job.sequence=2;assert(gpu_queue_submit(owner,&job)==GPU_QUEUE_OK);
    complete(0,2,GPU_QUEUE_FAULT);q.recovering=1;
    host_run_at(host_time_us()+3000,recovery_done,NULL);
    assert(gpu_queue_recover(owner,1)==GPU_QUEUE_TIMEOUT);
    assert(atomic_load(&q.clients[0].client_owed));
    assert(gpu_queue_recover(owner,10)==GPU_QUEUE_OK);
    assert(gpu_queue_wait(owner,&record,0)==GPU_QUEUE_FAULT&&record.sequence==2);
    assert(!atomic_load(&q.clients[0].client_owed));
    delay_reply=PVR_GPU_SERVICE_CLOSE+1;
    assert(gpu_queue_close(owner,1)==GPU_QUEUE_TIMEOUT && q.close_ticket==ticket_counter);
    assert(gpu_queue_open(owner,10)==GPU_QUEUE_BUSY);
    uint64_t late=q.close_ticket;
    assert(pvr_compute_queue_finish_lifetime(host_time_us()+10000)==GPU_QUEUE_OK);
    assert(ticket_counter==late && !q.close_ticket && !q.close_pending && phase==PVR_GPU_SERVICE_STOPPED);
    assert(gpu_queue_open(owner,10)==GPU_QUEUE_OK);
    q.priority=SS_ACCEL_LOW;
    job.sequence=3;
    assert(gpu_queue_submit(owner,&job)==GPU_QUEUE_OK);
    assert(gpu_queue_wait_until(owner,&record,0)==GPU_QUEUE_TIMEOUT);
    complete(0,3,GPU_QUEUE_EXPIRED);
    host_call(peer_task,peer_submit,NULL);assert(rc==GPU_QUEUE_BUSY);
    assert(gpu_queue_wait_until(owner,&record,UINT64_MAX)==GPU_QUEUE_EXPIRED&&record.sequence==3);
    host_call(peer_task,peer_submit,NULL);assert(rc==GPU_QUEUE_OK);
    complete(1,3,GPU_QUEUE_OK);
    host_call(peer_task,peer_wait,NULL);assert(rc==GPU_QUEUE_OK);

    service.config.job_irq_ack=mock_irq;
    atomic_store(&q.fast.locked,(uintptr_t)peer_task);
    struct gpu_queue_job batch[2]={job,job};
    struct gpu_queue_fence fences[2];
    uint32_t accepted=1;
    uint64_t until=host_time_us()+2000;
    batch[1].not_after_us=until;
    assert(gpu_queue_submit_batch(owner,batch,2,fences,&accepted)==GPU_QUEUE_EXPIRED);
    assert(host_time_us()==until && !accepted && !atomic_load(&q.clients[0].lock_waiter));
    struct gpu_queue_fence fence={owner,3,3};
    assert(gpu_queue_wait_fence_until(fence,&record,until+1000)==GPU_QUEUE_TIMEOUT);
    assert(host_time_us()==until+1000 && !atomic_load(&q.clients[0].lock_waiter));
    atomic_store(&q.fast.locked,0);
    service.config.job_irq_ack=NULL;
    q.lost=1;q.clients[0].client_owed=1;
    assert(gpu_queue_wait(owner,&record,0)==GPU_QUEUE_TIMEOUT&&atomic_load(&q.clients[0].client_owed));
    assert(gpu_queue_recover(owner,10)==GPU_QUEUE_FAULT);
    admission();
    puts("PASS GPU clients: ten close/open cycles, task ownership, independent pending jobs, retained recovery record, timeout tickets, permanent isolation loss and two independently registered peers");
#endif
}
int main(void)
{
    owner_task=host_rtos_prepare(test,NULL,2,1000000);
    peer_task=host_server_create("peer",2);
    second_peer_task=host_server_create("second-peer",2);
    stranger_task=host_server_create("stranger",2);
    worker_task=host_server_create("worker",2);
    initialize();
#ifndef GPU_CLIENT_BASELINE
    /* Two declared peers fit. Neither duplicate tasks nor undeclared peers
     * receive records or service tickets. */
    assert(!pvr_compute_queue_client_register(&q,owner_task));
    assert(pvr_compute_queue_client_register(&q,peer_task));
    assert(!pvr_compute_queue_client_register(&q,peer_task));
    assert(pvr_compute_queue_client_register(&q,second_peer_task));
    assert(q.client_count==3 && uxQueueGetQueueLength(q.clients[2].completions)==1);
    assert(!pvr_compute_queue_client_register(&q,stranger_task));
    for (unsigned i=0;i<q.client_count;++i) atomic_store(&q.clients[i].slot_state,PVR_COMPUTE_QUEUE_IDLE);
#endif
#ifndef GPU_CLIENT_BASELINE
    static struct gpu_queue_binding slot_bindings[sizeof(submitters)/sizeof(submitters[0])];
    for (unsigned i = 0; i < q.client_count; ++i) q.clients[i].slot.binding_data = &slot_bindings[i];
#endif
    host_rtos_start();
    return 0;
}
