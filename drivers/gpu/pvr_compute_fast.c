/* Caller-owned compute rings and interrupt-owned fence publication. */
#include "pvr_compute_queue.h"
#include "pvr_gpu_service.h"
#include "a733_mmio.h"
#include "a733_gpu_queue.h"
#include "pvr_compute_job.h"
#include "pvr_gpu_crumb.h"
#include <string.h>

static int latch(struct pvr_compute_queue *q,unsigned error,uint32_t input,unsigned line)
{
    unsigned unclaimed=0;
    if (atomic_compare_exchange_strong_explicit(&q->fast.fault_claimed,&unclaimed,1,
            memory_order_acq_rel,memory_order_relaxed)) {
        q->fast.fault_observed=input;
        q->fast.fault_submitted=atomic_load_explicit(&q->fast.submitted,memory_order_acquire);
        q->fast.fault_line=line;
        atomic_store_explicit(&q->fast.irq_error,error,memory_order_release);
        return 1;
    }
    return 0;
}

int pvr_compute_fast_lock(struct pvr_compute_queue *q)
{
    unsigned unlocked=0;
    return atomic_compare_exchange_strong_explicit(&q->fast.locked,&unlocked,1,
        memory_order_acquire,memory_order_relaxed);
}
static void notify_waiters(struct pvr_compute_queue *q)
{
    uint32_t completed=atomic_load_explicit(&q->fast.completed,memory_order_acquire);
    for(unsigned i=0;i<GPU_QUEUE_CLIENTS;++i){
        if(atomic_exchange_explicit(&q->fast.lock_waiter[i],0,memory_order_acq_rel))
            xTaskNotifyGiveIndexed(q->fast.task[i],PVR_COMPUTE_FAST_NOTIFY);
        unsigned target=atomic_load_explicit(&q->fast.waiter[i],memory_order_acquire);
        if(target && ((target<=completed && !atomic_load(&q->fast.irq_error)) ||
                target<=atomic_load_explicit(&q->fast.fault_through[i],memory_order_acquire)) &&
            atomic_compare_exchange_strong(&q->fast.waiter[i],&target,0))
            xTaskNotifyGiveIndexed(q->fast.task[i],PVR_COMPUTE_FAST_NOTIFY);
    }
}
void pvr_compute_fast_unlock(struct pvr_compute_queue *q)
{
    atomic_store_explicit(&q->fast.locked,0,memory_order_release);
#ifdef SUNSTONE_A733_OS
    if(atomic_exchange_explicit(&q->owner_waiting,0,memory_order_acq_rel))xTaskNotifyGive(q->service->worker);
    unsigned waiting=0;
    for(unsigned i=0;i<GPU_QUEUE_CLIENTS;++i)
        waiting|=atomic_load_explicit(&q->fast.lock_waiter[i],memory_order_acquire) |
            atomic_load_explicit(&q->fast.waiter[i],memory_order_acquire);
    /* A waiter published after this test sees the released lock in its
     * mandatory recheck. Only an existing waiter needs serialized delivery. */
    if(waiting){
        taskENTER_CRITICAL();notify_waiters(q);taskEXIT_CRITICAL();
    }
    if(atomic_load_explicit(&q->lifecycle_waiting,memory_order_acquire))pvr_gpu_service_notify_clients(q->service);
#else
    notify_waiters(q);
#endif
}

unsigned pvr_compute_fast_snapshot_locked(struct pvr_compute_queue *q
#ifdef SUNSTONE_GPU_FAST_TIMING
    ,uint64_t irq_counter
#endif
    )
{
    if (!atomic_load_explicit(&q->fast.enabled,memory_order_acquire)) return 0;
    /* Completion condition: firmware UPDATE reaches the uncached timeline.
     * The device EVENT clear completes before this acquire, as pvr_device.c
     * processes timelines after clearing the MIPS interrupt. */
#if defined(__aarch64__)
    uint32_t value=a733_mmio_read32_dmb_oshld_after((uintptr_t)q->firmware[5].storage.cpu);
#elif defined(__arm__)
    uint32_t value=a733_mmio_read32_dsb_sy_after((uintptr_t)q->firmware[5].storage.cpu);
#else
    uint32_t value=a733_mmio_read32((uintptr_t)q->firmware[5].storage.cpu);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
    uint32_t submitted=atomic_load_explicit(&q->fast.submitted,memory_order_acquire);
    uint32_t completed=atomic_load_explicit(&q->fast.completed,memory_order_relaxed);
    if (value<completed || value>submitted) {
        latch(q,GPU_QUEUE_TIMELINE,value,__LINE__);
        return 0;
    }
    if (value>completed) {
        uint64_t now;
        if (!q->service->config.job_now ||
            !q->service->config.job_now(q->service->config.context,&now) || value-completed>PVR_COMPUTE_FAST_DEPTH) {
            latch(q,GPU_QUEUE_SERVICE,value,__LINE__);
            return 0;
        }
        for (unsigned serial=completed;serial<value;++serial) {
            atomic_store_explicit(&q->fast.done_us[serial%PVR_COMPUTE_FAST_DEPTH],now,memory_order_relaxed);
#ifdef SUNSTONE_GPU_FAST_TIMING
            atomic_store_explicit(&q->fast.irq_counter[serial%PVR_COMPUTE_FAST_DEPTH],irq_counter,memory_order_relaxed);
#endif
        }
        atomic_store_explicit(&q->fast.completed,value,memory_order_release);
    }
    unsigned mask=0;
    for (unsigned i=0;i<GPU_QUEUE_CLIENTS;++i) {
        unsigned target=atomic_load_explicit(&q->fast.waiter[i],memory_order_acquire);
        if (target && target<=value && atomic_compare_exchange_strong_explicit(
                &q->fast.waiter[i],&target,0,memory_order_acq_rel,memory_order_relaxed))
            mask|=1u<<i;
    }
    return mask;
}
void pvr_compute_fast_notify_mask(struct pvr_compute_queue *q,unsigned mask,BaseType_t *woken)
{
    for (unsigned i=0;i<GPU_QUEUE_CLIENTS;++i) {
        if (!(mask&(1u<<i))) continue;
        if (woken) vTaskNotifyGiveIndexedFromISR(q->fast.task[i],PVR_COMPUTE_FAST_NOTIFY,woken);
        else xTaskNotifyGiveIndexed(q->fast.task[i],PVR_COMPUTE_FAST_NOTIFY);
    }
}
void pvr_compute_fast_snapshot(struct pvr_compute_queue *q,BaseType_t *woken
#ifdef SUNSTONE_GPU_FAST_TIMING
    ,uint64_t irq_counter
#endif
    )
{
    unsigned mask=pvr_compute_fast_snapshot_locked(q
#ifdef SUNSTONE_GPU_FAST_TIMING
        ,irq_counter
#endif
        );
    if (mask) pvr_compute_fast_notify_mask(q,mask,woken);
}
void pvr_compute_fast_ready(struct pvr_compute_queue *q)
{
    const struct pvr_gpu_service_config *c=&q->service->config;
    if (c->job_kick) q->service->queue.direct=(struct pvr_ccb_direct){
        c->resources[PVR_FW_HOST_CONTROL].storage.cpu,c->resources[PVR_FW_HOST_COMMANDS].storage.cpu,
        c->resources[PVR_FW_RETURNS].storage.cpu,c->job_kick,c->context};
    q->fast.task[0]=q->service->clients[0].task;
    q->fast.task[1]=q->peer.task;
    atomic_store_explicit(&q->fast.submitted,q->timeline_serial,memory_order_release);
    atomic_store_explicit(&q->fast.completed,q->timeline_serial,memory_order_release);
#ifdef SUNSTONE_A733_OS
    atomic_store_explicit(&q->fast.armed_deadline,0,memory_order_release);
#endif
    pvr_gpu_service_irq_lock(q->service);
    atomic_store_explicit(&q->fast.enabled,1,memory_order_release);
    pvr_gpu_service_irq_unlock(q->service);
}
void pvr_compute_fast_seal(struct pvr_compute_queue *q)
{
    q->service->queue.direct=(struct pvr_ccb_direct){0};
#ifdef SUNSTONE_A733_OS
    atomic_store_explicit(&q->fast.armed_deadline,0,memory_order_release);
#endif
    /* Same per-GPU IRQ lock as the interrupt dispatcher: no device ACK or
     * timeline read can cross power retirement after this seal. */
    pvr_gpu_service_irq_lock(q->service);
    atomic_store_explicit(&q->fast.enabled,0,memory_order_release);
    pvr_gpu_service_irq_unlock(q->service);
}

static int failed(struct pvr_compute_queue *q,unsigned detail,uint32_t input,unsigned line)
{
    if (latch(q,detail,input,line))
        pvr_gpu_crumb_fail(PVR_GPU_CRUMB_QUEUE,detail,line,input,PVR_GPU_CRUMB_HERE());
    q->error=detail;
    return GPU_QUEUE_FAULT;
}
#define FAILED(q,d,i) failed((q),(d),(i),__LINE__)
static int clock_now(struct pvr_compute_queue *q,uint64_t *now)
{
    if (!q->service->config.job_now(q->service->config.context,now) || *now<q->fast.last_now) return 0;
    q->fast.last_now=*now; return 1;
}
static int conflicts(struct pvr_compute_queue *q,const struct gpu_queue_job *job)
{
    for (unsigned n=0;n<PVR_COMPUTE_FAST_DEPTH;++n) {
        const struct pvr_compute_fast_entry *e=&q->fast.entry[n];
        if (!e->serial) continue;
        for (unsigned i=0;i<job->bindings;++i) {
            const struct gpu_queue_binding *a=&job->binding[i];
            if (!(q->lease[a->lease].access&SS_ACCESS_GPU_WRITE)) continue;
            uint64_t af=a->sync_bytes?a->sync_offset:0,an=a->sync_bytes?a->sync_bytes:q->lease[a->lease].bytes;
            for (unsigned j=0;j<e->job.bindings;++j) {
                const struct gpu_queue_binding *b=&e->job.binding[j];
                if (a->lease!=b->lease) continue;
                uint64_t bf=b->sync_bytes?b->sync_offset:0,bn=b->sync_bytes?b->sync_bytes:q->lease[b->lease].bytes;
                if (af<bf+bn && bf<af+an) return 1;
            }
        }
    }
    return 0;
}
static int submit_one_locked(struct pvr_compute_queue *q,unsigned client,const struct gpu_queue_job *job,
    uint32_t *fence,unsigned *arm_owner)
{
    if (pvr_compute_queue_admit_job(q,client,job,1)) return GPU_QUEUE_REFUSED;
    unsigned index=q->fast.head;
    if (q->fast.entry[index].serial || conflicts(q,job)) return GPU_QUEUE_BUSY;
    uint64_t now;
    if (job->not_after_us) {
        if (!clock_now(q,&now)) return FAILED(q,GPU_QUEUE_SERVICE,job->sequence);
        if (now>=job->not_after_us) return GPU_QUEUE_REFUSED;
    }
    unsigned char *page=q->job_cpu+index*PVR_COMPUTE_FAST_STRIDE;
    uint64_t gpu=q->job_gpu+index*PVR_COMPUTE_FAST_STRIDE;
    if (!pvr_compute_queue_stage_slot(q,page,gpu,&q->fast.payload[index].binding0,
            q->fast.payload[index].groups,job,0,(int)q->payload_cache))
        return FAILED(q,GPU_QUEUE_MAINTENANCE,job->sequence);
    if (!clock_now(q,&now) || UINT64_MAX-now<q->job_us) return FAILED(q,GPU_QUEUE_SERVICE,job->sequence);
    if (job->not_after_us && now>=job->not_after_us) return GPU_QUEUE_REFUSED;
    unsigned char command[96]={0},update[8];
    pvr_compute_job_command(command,0,gpu+PVR_COMPUTE_QUEUE_CDM,q->resume);
    uint32_t serial=q->timeline_serial+1;
    memcpy(update,&q->firmware_address[5],4);memcpy(update+4,&serial,4);
    const struct pvr_cccb_command commands[2]={
        {PVR_CCB_MAGIC|PVR_CCCB_TASK|205u,96,job->sequence,serial,command},
        {PVR_CCB_MAGIC|213u,8,0,0,update}};
    struct pvr_compute_fast_entry *e=&q->fast.entry[index];
    *e=(struct pvr_compute_fast_entry){.job=*job,.kicked=now,.deadline=now+q->job_us,.serial=serial,.client=client};
    /* Publish all fence ownership before the KICK: firmware may complete
     * and interrupt on another core before this call returns. */
    atomic_store_explicit(&q->fast.submitted,serial,memory_order_release);
    enum pvr_cccb_result sent=pvr_cccb_try_submit(&q->client,commands,2,now,e->deadline);
    if (sent==PVR_CCCB_AGAIN || sent==PVR_CCCB_INVALID) {
        e->serial=0;atomic_store_explicit(&q->fast.submitted,q->timeline_serial,memory_order_release);
        return sent==PVR_CCCB_AGAIN?GPU_QUEUE_BUSY:GPU_QUEUE_REFUSED;
    }
    /* An uncertain doorbell retains this entry for isolation and recovery. */
    q->fast.head=(index+1)%PVR_COMPUTE_FAST_DEPTH;++q->fast.used;
    q->timeline_serial=serial;q->sequence=job->sequence;q->active_client=client;q->owed=1;
    q->phase=PVR_COMPUTE_QUEUE_IN_FLIGHT;q->kicked=now;q->deadline=e->deadline;
    struct pvr_compute_queue_client_view v;
    (void)pvr_compute_queue_client_view(q,client,&v);
    atomic_store(v.sequence,job->sequence);
    if (!atomic_fetch_add(v.client_owed,1)) atomic_store_explicit(&q->fast.pending[client],serial,memory_order_release);
    atomic_store(v.slot_state,PVR_COMPUTE_QUEUE_TAKEN);
    *fence=serial;
#ifdef SUNSTONE_A733_OS
    uint64_t armed=atomic_load_explicit(&q->fast.armed_deadline,memory_order_relaxed);
    if (!armed || e->deadline<armed) *arm_owner=1;
#else
    (void)arm_owner;
#endif
    return sent==PVR_CCCB_OK?GPU_QUEUE_OK:FAILED(q,GPU_QUEUE_SERVICE,job->sequence);
}
int pvr_compute_fast_submit_batch(struct pvr_compute_queue *q,unsigned client,const struct gpu_queue_job *jobs,
    unsigned count,uint32_t *fences,uint32_t *accepted)
{
    if (accepted) *accepted=0;
    if (!count || count>PVR_COMPUTE_FAST_DEPTH || !jobs || !fences) return GPU_QUEUE_REFUSED;
    if (!pvr_compute_fast_lock(q)) return GPU_QUEUE_BUSY;
    int result=GPU_QUEUE_PARKED;
    unsigned arm_owner=0;
    if (atomic_load(&q->lost) || atomic_load(&q->fast.irq_error)) {result=GPU_QUEUE_FAULT;goto out;}
    if (!atomic_load_explicit(&q->fast.enabled,memory_order_acquire) || q->held || atomic_load(&q->close_pending) ||
        atomic_load(&q->recovering) || atomic_load(&q->final_close) || q->service->phase!=PVR_GPU_SERVICE_READY) goto out;
    result=GPU_QUEUE_OK;
    for (unsigned i=0;i<count;++i) {
        fences[i]=0;
        int r=submit_one_locked(q,client,&jobs[i],&fences[i],&arm_owner);
        if (r!=GPU_QUEUE_OK) {
            if (r==GPU_QUEUE_FAULT && fences[i] && accepted) ++*accepted;
            result=r;
            break;
        }
        if (accepted) ++*accepted;
    }
out:
#ifdef SUNSTONE_A733_OS
    if (atomic_load_explicit(&q->fast.irq_error,memory_order_acquire)) arm_owner=1;
#endif
    pvr_compute_fast_unlock(q);
#ifdef SUNSTONE_A733_OS
    if (arm_owner) xTaskNotifyGive(q->service->worker);
#else
    (void)arm_owner;
#endif
    return result;
}
int pvr_compute_fast_submit(struct pvr_compute_queue *q,unsigned client,const struct gpu_queue_job *job,uint32_t *fence)
{
    uint32_t accepted=0;
    return pvr_compute_fast_submit_batch(q,client,job,1,fence,&accepted);
}
int pvr_compute_fast_collect(struct pvr_compute_queue *q,unsigned client,uint32_t serial,uint32_t sequence,
    struct gpu_queue_record *out)
{
    if (!pvr_compute_fast_lock(q)) return GPU_QUEUE_BUSY;
    if (atomic_load(&q->lost)) {pvr_compute_fast_unlock(q);return GPU_QUEUE_FAULT;}
    struct pvr_compute_fast_entry *e=NULL;
    for (unsigned i=0;i<PVR_COMPUTE_FAST_DEPTH;++i)
        if (q->fast.entry[i].serial && q->fast.entry[i].client==client &&
            (!serial || (q->fast.entry[i].serial==serial && q->fast.entry[i].job.sequence==sequence)) &&
            (!e || q->fast.entry[i].serial<e->serial)) e=&q->fast.entry[i];
    int result=GPU_QUEUE_REFUSED;
#ifdef SUNSTONE_A733_OS
    unsigned wake_owner=0;
#endif
    if (!e) goto done;
    if (!e->fault && (atomic_load(&q->fast.irq_error) || atomic_load(&q->recovering))) {result=PVR_COMPUTE_FAST_PENDING;goto done;}
    if (!e->fault && e->serial>atomic_load_explicit(&q->fast.completed,memory_order_acquire)) {result=PVR_COMPUTE_FAST_PENDING;goto done;}
    uint64_t completed=atomic_load_explicit(&q->fast.done_us[(e->serial-1)%PVR_COMPUTE_FAST_DEPTH],memory_order_relaxed);
    if (!e->fault && (completed<e->kicked || completed>=e->deadline)) {
        FAILED(q,GPU_QUEUE_HANG,e->serial);result=PVR_COMPUTE_FAST_PENDING;goto done;
    }
    if (!e->fault && !pvr_compute_queue_maintain(q,&e->job,1)) {FAILED(q,GPU_QUEUE_MAINTENANCE,e->serial);result=PVR_COMPUTE_FAST_PENDING;goto done;}
    result=e->fault?GPU_QUEUE_FAULT:GPU_QUEUE_OK;
    *out=(struct gpu_queue_record){e->job.sequence,(uint16_t)result,(uint16_t)e->fault,
        e->fault?0:(uint32_t)(completed-e->kicked),0};
#ifdef SUNSTONE_GPU_FAST_TIMING
    atomic_store_explicit(&q->fast.last_irq[client],e->fault?0:
        atomic_load_explicit(&q->fast.irq_counter[(e->serial-1)%PVR_COMPUTE_FAST_DEPTH],memory_order_relaxed),memory_order_release);
#endif
    if (!e->fault) ++q->completed_jobs;
    e->serial=0;--q->fast.used;
    if (!q->fast.used && !atomic_load(&q->recovering) &&
        (q->phase==PVR_COMPUTE_QUEUE_IN_FLIGHT || q->phase==PVR_COMPUTE_QUEUE_READY)) {
        q->phase=PVR_COMPUTE_QUEUE_READY;q->owed=0;
    }
    uint32_t next=0;
    for (unsigned i=0;i<PVR_COMPUTE_FAST_DEPTH;++i)
        if (q->fast.entry[i].serial && q->fast.entry[i].client==client &&
            (!next || q->fast.entry[i].serial<next)) next=q->fast.entry[i].serial;
    atomic_store_explicit(&q->fast.pending[client],next,memory_order_release);
    struct pvr_compute_queue_client_view v;
    (void)pvr_compute_queue_client_view(q,client,&v);
    if (atomic_fetch_sub(v.client_owed,1)==1) atomic_store(v.slot_state,
        atomic_load(&q->fast.enabled)?PVR_COMPUTE_QUEUE_IDLE:PVR_COMPUTE_QUEUE_CLOSED);
done:
#ifdef SUNSTONE_A733_OS
    wake_owner=result==PVR_COMPUTE_FAST_PENDING &&
        atomic_load_explicit(&q->fast.irq_error,memory_order_acquire);
#endif
    pvr_compute_fast_unlock(q);
#ifdef SUNSTONE_A733_OS
    if (wake_owner) xTaskNotifyGive(q->service->worker);
    if (result==GPU_QUEUE_OK || result==GPU_QUEUE_FAULT) pvr_gpu_service_notify_clients(q->service);
#endif
    return result;
}
int pvr_compute_fast_poll(struct pvr_compute_queue *q)
{
    unsigned error=atomic_load_explicit(&q->fast.irq_error,memory_order_acquire);
    if (error) {q->error=error;return -1;}
    uint32_t completed=atomic_load_explicit(&q->fast.completed,memory_order_acquire);
    uint64_t now;
    if (!clock_now(q,&now)) {FAILED(q,GPU_QUEUE_SERVICE,q->timeline_serial);return -1;}
    struct pvr_compute_fast_entry *first=NULL;
    for (unsigned i=0;i<PVR_COMPUTE_FAST_DEPTH;++i) {
        struct pvr_compute_fast_entry *e=&q->fast.entry[i];
        if (!e->serial || e->fault || e->serial<=completed) continue;
        if (!first || e->serial<first->serial) first=e;
    }
    if (!first) {q->phase=PVR_COMPUTE_QUEUE_READY;q->owed=0;return 0;}
    q->phase=PVR_COMPUTE_QUEUE_IN_FLIGHT;q->deadline=first->deadline;q->kicked=first->kicked;q->owed=1;
    if (now>=first->deadline) {FAILED(q,GPU_QUEUE_HANG,first->serial);return -1;}
    return 0;
}
int pvr_compute_fast_recovered(struct pvr_compute_queue *q)
{
    pvr_compute_fast_seal(q);
    for (unsigned i=0;i<PVR_COMPUTE_FAST_DEPTH;++i) {
        struct pvr_compute_fast_entry *e=&q->fast.entry[i];
        if (e->serial) e->fault=q->error?q->error:GPU_QUEUE_RESET;
    }
    for (unsigned i=0;i<GPU_QUEUE_CLIENTS;++i) {
        atomic_store_explicit(&q->fast.fault_through[i],q->timeline_serial,memory_order_seq_cst);
        if (atomic_exchange_explicit(&q->fast.waiter[i],0,memory_order_seq_cst) && q->fast.task[i])
            xTaskNotifyGiveIndexed(q->fast.task[i],PVR_COMPUTE_FAST_NOTIFY);
    }
    atomic_store(&q->fast.irq_error,0);
    atomic_store(&q->fast.fault_claimed,0);
    q->reset_pending=0;q->held=0;q->owed=0;q->phase=PVR_COMPUTE_QUEUE_READY;
    return 1;
}
