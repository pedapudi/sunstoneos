/* Execute the real producer/consumer with modeled hardware effects. */
#include "sunstone_npu_queue_service.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static void idle_race(struct ss_npu_queue *);
#define SS_NPU_QUEUE_AFTER_IDLE_CLEAR(q) idle_race(q)
#include "../runtime/npu_app_queue.c"
#include "../drivers/npu/npu_queue.c"
static int admitted;
int ss_npu_service_ready(void){return admitted;}
static struct ss_npu_queue q;
enum { PACK = 145 };
static _Alignas(64) unsigned char input[PACK][64],output[PACK][64];
static unsigned sparse,staged,literal;
static uint64_t expected_timeout=100;
static uint64_t now_us=42;
static unsigned counter_reads;
uint64_t ss_counter_ticks(void){++counter_reads;return now_us*24;}
static unsigned cache_batches,completed_ranges;
static unsigned starts,finishes,bells,cache_calls,requests,notifications,waits;
static unsigned running,race,fault,inside,closed,linked,admission_failure;
/* The joined sequence (mode 10): the backend's registrations, its answer (1 joins, 0 refuses, -1 retains), the hardware
 * completions, and a job that outlasts its timeout, which the completion check reports as a failure. */
static unsigned sequence_calls,events,timed_out;
static int sequence_answer=1;
static struct npu_queue native_queue;
static struct npu_queue_command native_command[3];
static struct npu_queue_job native_job;
static uintptr_t task=1;
static unsigned identities,core_checks;
static struct ss_npu_fence injected;
static uintptr_t identity(void *c){(void)c;++identities;return task;}
static uintptr_t cancel_open(void *c)
{
    ss_npu_queue_service_fail(&q,0);
    return identity(c);
}
static int on_core(void *c){(void)c;++core_checks;return 1;}
static void request(void *c){(void)c;++requests;}
static int open_backend(void *c,unsigned depth)
{
    (void)c;assert(depth==3);
    for(unsigned i=0;i<(sparse?PACK:2+staged);++i){
        unsigned char *source=input[i];
        if((linked&&i==1)||(staged&&i==2)||(sparse&&i==PACK-1))source=output[0];
        if(sparse&&i==31)source=output[PACK-1];
        struct ss_npu_tensor a={source,admission_failure==7&&i==1?32:64},b={output[i],64};
        if(literal&&!i){
            const struct ss_npu_cache_span empty={0},write={(uintptr_t)output[i],64};
            assert(!ss_npu_queue_service_handle(&q,&a,1,&b,1,empty,write));
            assert(ss_npu_queue_service_handle(&q,NULL,0,&b,1,empty,write));
            continue;
        }
        assert(ss_npu_queue_service_handle(&q,&a,1,&b,1,
            (struct ss_npu_cache_span){(uintptr_t)input[i],64},
            (struct ss_npu_cache_span){(uintptr_t)output[i],64}));
    }
    if(sparse){
        /* Admit the downstream edge first, moving both consumers into group 0. */
        const struct ss_npu_queue_edge edges[]={{PACK-1,0,31,0},{0,0,PACK-1,0}};
        assert(ss_npu_queue_service_edges(&q,edges,2));
    }else if(staged){
        const struct ss_npu_queue_edge edge={0,0,2,0};
        assert(ss_npu_queue_service_edges(&q,&edge,1));
    }else if(linked){
        const struct ss_npu_queue_edge edges[2]={{0,0,1,0},{0,0,1,0}};
        if(admission_failure){
            if(admission_failure==4)assert(!ss_npu_queue_service_edges(&q,NULL,0));
            else if(admission_failure==5){
                const struct ss_npu_queue_edge bad={0,0,1,1};
                assert(!ss_npu_queue_service_edges(&q,&bad,1));
            } else assert(!ss_npu_queue_service_edges(&q,edges,admission_failure==6?2:1));
            return -1;
        }
        assert(ss_npu_queue_service_edges(&q,edges,1));
    }
    return 1;
}
static int close_backend(void *c){(void)c;++closed;return 1;}
static int validate_native(void *c,const struct a733_npu_command *cmd)
{(void)c;return cmd->device>=1&&cmd->device<=3;}
static int start_native(void *c,const struct a733_npu_command *cmd,uint64_t timeout)
{
    (void)c;assert(!running&&timeout==expected_timeout);++starts;running=cmd->device;
    return fault==1?-1:1;
}
static int complete_native(void *c){(void)c;return fault==2||timed_out?-1:1;}
static void notify_native(void *c){(void)c;}
static int start(void *c,unsigned h,uint64_t timeout)
{
    (void)c;
    assert(completed_ranges==cache_calls);
    assert(!running&&h&&h<=2+(native_command[2].owner!=NULL)&&timeout==expected_timeout);
    return npu_queue_submit(&native_queue,&native_job,&native_command[h-1],
                            (struct npu_queue_fence){0},timeout,&native_job.fence);
}
static int finish(void *c)
{
    (void)c;assert(!running&&native_job.fence.value==finishes+1);++finishes;
    return npu_queue_release(&native_queue,&native_job)?1:-1;
}
static void cache(void *c,uintptr_t addr,size_t bytes)
{
    (void)c;assert(bytes==64&&!(addr&63));
    if(sparse){
        const unsigned char *const initial[]={input[0],output[0],output[31],output[PACK-1]};
        const unsigned char *const repeat[]={output[0],output[31],output[PACK-1],output[0]};
        assert(addr==(uintptr_t)(cache_calls<4?initial[cache_calls]:repeat[cache_calls%4]));
    }
    ++cache_calls;
}
static void cache_complete(void *c)
{
    (void)c;
    assert(cache_calls>completed_ranges);
    if(sparse){
        /* Each pass first lends the group, then takes it back. At completion
         * the old owner still holds it and this submit is not yet published. */
        const unsigned acquire=cache_batches%2;
        assert(q.group[q.handle[0].group].device_owned==acquire);
        assert(atomic_load(&q.lane[SS_ACCEL_NORMAL].published)==cache_batches/2+acquire);
        assert(cache_calls-completed_ranges==(acquire?3u:cache_batches?1u:4u));
    }
    completed_ranges=cache_calls;
    ++cache_batches;
}
static int doorbell(void *c)
{
    (void)c;++bells;
    if(inside)return 1;
    return ss_npu_queue_service_progress(&q,0,0);
}
static void notify(void *c,uintptr_t t,int isr)
{(void)c;(void)isr;assert(t==1);++notifications;}
static int complete(void)
{
    assert(running);unsigned h=running-1;
    /* Device 3 either consumes the first output or runs both parts as one joined job. */
    if(literal&&h==0)memset(output[0],71,64);
    else if(h==2&&staged)memcpy(output[2],output[0],64);
    else if(h==2){memcpy(output[0],input[0],64);memcpy(output[1],linked?output[0]:input[1],64);}
    else memcpy(output[h],linked&&h==1?output[0]:input[h],64);
    running=0;inside=1;++events;
    npu_queue_irq(&native_queue);
    int result=ss_npu_queue_service_progress(&q,1,1);inside=0;
    return result;
}
static void timeout_during_acquire(void *c)
{
    cache_complete(c);
    timed_out=1;
    complete();
}
static unsigned requests_during_wait, producer_wakes;
static void wake_producer(uintptr_t t){assert(t==1);++producer_wakes;}
static int wait(void *c,uint64_t until_us)
{
    (void)c;++waits;
    if(requests_during_wait){
        unsigned fail=requests_during_wait==2;requests_during_wait=0;
        task=2;
        assert(ss_npu_queue_wait_any(&q,0)==-1);
        assert(ss_npu_queue_wake(&q)&&ss_npu_queue_wake(&q));
        task=1;
        return fail?-1:1;
    }
    if(until_us==UINT64_MAX){complete();return 1;}
    assert(until_us>now_us);
    now_us=until_us;
    return 0;
}
/* The OS's half of a registration: join handles 1 and 2 into the native command of device 3, which the direct queue accepts
 * only before its first job. */
static int sequence(void *c,const ss_npu_handle *parts,size_t count)
{
    (void)c;++sequence_calls;
    if(sequence_answer!=1)return sequence_answer;
    assert(count==2&&parts[0]==1&&parts[1]==2);
    const struct a733_npu_command cmd={.device=3};
    return npu_queue_register(&native_queue,&native_command[2],&cmd)?1:0;
}
static void idle_race(struct ss_npu_queue *unused)
{
    (void)unused;
    if(race){race=0;assert(ss_npu_queue_submit(&q,1,(struct ss_npu_fence){0},100,&injected)==1);}
}
static void linked_case(void)
{
    ss_npu_handle a,b;struct ss_npu_tensor t;
    assert(ss_npu_queue_register(&q,0,&a)&&ss_npu_queue_register(&q,1,&b));
    memset(input[0],71,64);
    struct ss_npu_fence f1,f2,f3,f4;
    assert(ss_npu_queue_partition(&q,0,1));
    assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},100,&f1)==1);
    /* A different handle still shares the producer's lease through the alias. */
    assert(ss_npu_queue_submit_until(&q,b,(struct ss_npu_fence){0},SS_ACCEL_LOW,0,100,&f2)==SS_NPU_QUEUE_INVALID);
    assert(cache_calls==3&&cache_batches==1); /* Two outputs and the external input, each once. */
    assert(ss_npu_queue_submit(&q,b,f1,100,&f2)==1&&starts==1&&bells==1&&cache_calls==3);
    assert(!ss_npu_queue_tensor(&q,b,SS_NPU_OUTPUT,0,&t));
    assert(!ss_npu_queue_dirty(&q,a,SS_NPU_INPUT,0,0,1));
    assert(!ss_npu_queue_dirty(&q,b,SS_NPU_INPUT,0,0,1));
    complete();
    assert(starts==2&&cache_calls==3&&ss_npu_queue_status(&q,f1)==1);
    assert(ss_npu_queue_acquire(&q,f1)==0&&ss_npu_queue_acquire_handle(&q,a)==0);
    complete();
    /* Only the final result needs a CPU handoff. The first lookup through
     * the consumer synchronizes the intermediate before returning it. */
    assert(ss_npu_queue_acquire(&q,f1)==1&&cache_calls==4&&output[1][0]==71);
    assert(ss_npu_queue_acquire_handle(&q,b)==1&&cache_batches==2&&completed_ranges==4);
    assert(!ss_npu_queue_dirty(&q,a,SS_NPU_OUTPUT,0,63,2)&&cache_calls==4);
    assert(ss_npu_queue_tensor(&q,b,SS_NPU_INPUT,0,&t)&&t.data==output[0]);
    assert(cache_calls==5&&cache_batches==3&&completed_ranges==5);
    assert(ss_npu_queue_release(&q,f1)&&ss_npu_queue_release(&q,f2));
    /* Writing the aliased input marks the owning producer output. */
    assert(ss_npu_queue_tensor(&q,b,SS_NPU_INPUT,0,&t));((unsigned char *)t.data)[0]=33;
    assert(ss_npu_queue_dirty(&q,b,SS_NPU_INPUT,0,0,1));
    /* The released receipt still occupies its slot. Refuse it before handoff. */
    f3=f1;
    assert(ss_npu_queue_submit(&q,b,f2,100,&f3)==SS_NPU_QUEUE_INVALID);
    assert(f3.value==f1.value&&cache_calls==5&&ss_npu_queue_tensor(&q,b,SS_NPU_INPUT,0,&t));
    assert(ss_npu_queue_submit(&q,b,(struct ss_npu_fence){0},100,&f3)==1&&cache_calls==6);
    complete();assert(output[1][0]==33&&ss_npu_queue_release(&q,f3));
    /* Reuse a wrapped receipt for another handle without returning the lease. */
    assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},100,&f4)==1&&cache_calls==6);
    complete();assert(ss_npu_queue_release(&q,f4));
    assert(ss_npu_queue_acquire(&q,f1)==-1);
    assert(ss_npu_queue_acquire_handle(&q,b)==1&&cache_calls==8&&cache_batches==5&&completed_ranges==8);
    assert(ss_npu_queue_tensor(&q,a,SS_NPU_OUTPUT,0,&t));
    /* After reacquisition the same connected group may use the low lane. */
    assert(ss_npu_queue_submit_until(&q,b,(struct ss_npu_fence){0},SS_ACCEL_LOW,0,100,&f1)==1);
    assert(ss_npu_queue_wait_any(&q,UINT64_MAX)==SS_NPU_EVENT_DONE);
    assert(ss_npu_queue_acquire(&q,f1)==1&&ss_npu_queue_release(&q,f1));
    assert(ss_npu_queue_close(&q)==0&&ss_npu_queue_service_step(&q)==1&&closed);
    puts("PASS declared alias, connected lease, dependency refill, dirty ownership and released receipt recovery");
}
/* Register handles 1 and 2 as one sequence: pending until the owner's step, then the third handle. */
static ss_npu_handle register_pair(void)
{
    const ss_npu_handle parts[2]={1,2};ss_npu_handle s=0;
    const unsigned asked=requests;
    assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==0&&requests==asked+1&&!s);
    assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==0);
    /* The handles and groups are in the application's memory: the owner's step follows none of their pointers. */
    struct ss_npu_queue_handle *const handle=q.handle;struct ss_npu_queue_group *const group=q.group;
    q.handle=NULL;q.group=NULL;
    assert(ss_npu_queue_service_step(&q)==1&&sequence_calls==1);
    q.handle=handle;q.group=group;
    /* Part 2 still belongs to a separate group until the producer collects the result. */
    struct ss_npu_fence untouched={.value=19};
    assert(ss_npu_queue_submit(&q,2,(struct ss_npu_fence){0},100,&untouched)==0);
    assert(!starts&&!cache_calls&&!untouched.queue&&untouched.value==19);
    assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==1&&s==3&&q.handles==3);
    return s;
}
/* Mode 10: joined sequences on the ring of two unlinked handles (each copies its input to its output; the joined job does both). */
static int sequence_case(const char *name)
{
    ss_npu_handle a,b;struct ss_npu_tensor t;struct ss_npu_fence f,g,h,unchanged={.value=19};
    assert(ss_npu_queue_register(&q,0,&a)&&a==1&&ss_npu_queue_register(&q,1,&b)&&b==2);
    memset(input[0],41,64);memset(input[1],43,64);
    if(!strcmp(name,"joined")){
        /* One submit runs both parts as one job: one start, one completion, both outputs. The parts' tensors are one group
         * from registration on: the first submit cleans all four, and neither part's output is the CPU's until it ends. */
        const ss_npu_handle s=register_pair();
        assert(ss_npu_queue_tensor(&q,s,SS_NPU_INPUT,0,&t)==0);   /* no tensors of its own */
        assert(ss_npu_queue_submit(&q,s,(struct ss_npu_fence){0},100,&f)==1&&starts==1&&running==3&&cache_calls==4&&cache_batches==1);
        assert(ss_npu_queue_acquire_handle(&q,b)==0&&ss_npu_queue_acquire_handle(&q,a)==0);
        assert(!ss_npu_queue_tensor(&q,b,SS_NPU_OUTPUT,0,&t));
        complete();
        assert(events==1&&finishes==1&&ss_npu_queue_status(&q,f)==1);
        assert(ss_npu_queue_acquire_handle(&q,b)==1&&cache_calls==6&&output[0][0]==41&&output[1][0]==43);
        assert(cache_batches==2&&completed_ranges==6);
        assert(ss_npu_queue_release(&q,f)==1);
        puts("PASS a joined sequence runs its parts as one job with one completion and one tensor group");return 0;
    }
    if(!strcmp(name,"single")){
        /* A refused registration changes nothing; a registered one leaves its parts usable on their own; none is made after
         * the first submit. */
        const ss_npu_handle parts[2]={1,2};ss_npu_handle s=0;
        sequence_answer=0;
        assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==0&&ss_npu_queue_service_step(&q)==1);
        assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==-1&&!s&&q.handles==2&&q.handle[0].group!=q.handle[1].group);
        sequence_answer=1;sequence_calls=0;
        s=register_pair();
        assert(ss_npu_queue_tensor(&q,a,SS_NPU_INPUT,0,&t)&&t.data==input[0]&&t.bytes==64);
        assert(ss_npu_queue_tensor(&q,b,SS_NPU_OUTPUT,0,&t)&&t.data==output[1]&&t.bytes==64);
        assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},100,&f)==1&&running==1);
        assert(ss_npu_queue_submit(&q,b,f,100,&g)==1);
        complete();complete();
        assert(events==2&&ss_npu_queue_status(&q,g)==1&&ss_npu_queue_acquire_handle(&q,b)==1);
        assert(output[0][0]==41&&output[1][0]==43&&ss_npu_queue_release(&q,f)&&ss_npu_queue_release(&q,g));
        assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==-1);
        puts("PASS the parts of a sequence run alone; a refused registration changes nothing; none follows the first job");return 0;
    }
    if(!strcmp(name,"backpressure")){
        /* The ring holds three jobs: a fourth joined submit is refused as busy, changing nothing, until one is released. */
        const ss_npu_handle s=register_pair();
        assert(ss_npu_queue_submit(&q,s,(struct ss_npu_fence){0},100,&f)==1);
        assert(ss_npu_queue_submit(&q,s,f,100,&g)==1&&ss_npu_queue_submit(&q,s,g,100,&h)==1);
        assert(ss_npu_queue_submit(&q,s,h,100,&unchanged)==0&&unchanged.value==19);
        complete();
        assert(ss_npu_queue_submit(&q,s,h,100,&unchanged)==0&&unchanged.value==19);   /* complete, not yet released */
        assert(ss_npu_queue_release(&q,f)==1&&ss_npu_queue_submit(&q,s,h,100,&unchanged)==1&&unchanged.value==4);
        complete();complete();complete();
        assert(events==4&&ss_npu_queue_status(&q,unchanged)==1);
        puts("PASS a full ring refuses a joined submit as busy and accepts it once a receipt is released");return 0;
    }
    if(!strcmp(name,"timeout")){
        /* A joined job that outlasts its timeout fails its completion check: the ring is retained, the waiter learns it, and
         * nothing is finished, released or given back to the CPU. */
        const ss_npu_handle s=register_pair();
        assert(ss_npu_queue_submit(&q,s,(struct ss_npu_fence){0},100,&f)==1);
        timed_out=1;
        assert(ss_npu_queue_wait(&q,f)==-1&&atomic_load(&q.lane[SS_ACCEL_NORMAL].completed)==0&&native_job.held);
        assert(ss_npu_queue_status(&q,f)==-1&&ss_npu_queue_acquire_handle(&q,b)==-1&&!ss_npu_queue_release(&q,f));
        assert(q.group[q.handle[0].group].device_owned&&ss_npu_queue_close(&q)==-1&&!closed);
        puts("PASS a joined job past its timeout retains the ring, its receipt and its buffers");return 0;
    }
    if(!strcmp(name,"cancel")){
        /* The OS cancels the ring (a stopping session, os_npu_queue_sdk_fail) while a registration waits for the owner: the
         * registrant is told, the owner joins nothing, and nothing can be submitted or closed. */
        const ss_npu_handle parts[2]={1,2};ss_npu_handle s=0;
        assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==0);
        ss_npu_queue_service_fail(&q,0);
        assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==-1&&!s);
        assert(ss_npu_queue_service_step(&q)==-1&&sequence_calls==0&&!native_command[2].owner);
        assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},100,&f)==-1&&starts==0&&ss_npu_queue_close(&q)==-1);
        puts("PASS a cancelled ring ends a pending registration without joining anything");return 0;
    }
    if(!strcmp(name,"close")){
        /* Close waits for a pending registration without asking the owner to close, then for the joined job's group to be
         * acquired, and then takes one owner step. */
        const ss_npu_handle parts[2]={1,2};ss_npu_handle s=0;
        assert(ss_npu_queue_register_sequence(&q,parts,2,&s)==0);
        const unsigned asked=requests;
        assert(ss_npu_queue_close(&q)==0&&requests==asked&&atomic_load(&q.state)==READY);
        assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},100,&f)==0);
        assert(ss_npu_queue_service_step(&q)==1&&ss_npu_queue_register_sequence(&q,parts,2,&s)==1&&s==3);
        assert(ss_npu_queue_submit(&q,s,(struct ss_npu_fence){0},100,&f)==1);
        complete();
        assert(ss_npu_queue_release(&q,f)==1&&ss_npu_queue_close(&q)==0&&requests==asked);   /* the group is the device's */
        assert(ss_npu_queue_acquire_handle(&q,a)==1&&ss_npu_queue_close(&q)==0&&requests==asked+1);
        assert(ss_npu_queue_service_step(&q)==1&&closed==1&&ss_npu_queue_close(&q)==1);
        puts("PASS close waits for a pending registration and the joined group, then closes in one owner step");return 0;
    }
    fprintf(stderr,"unknown sequence case %s\n",name);return 2;
}
static void priority_case(ss_npu_handle a,ss_npu_handle b)
{
    const struct ss_npu_fence none={0};
    struct ss_npu_fence first,next,urgent;
    const enum ss_accel_priority invalid = (enum ss_accel_priority)-1;
    assert(ss_npu_queue_submit_until(&q,a,none,invalid,0,100,&first)==SS_NPU_QUEUE_INVALID);
    assert(ss_npu_queue_status(&q,(struct ss_npu_fence){&q,1,invalid})==-1);
    assert(!ss_npu_queue_partition(&q,2,1)&&ss_npu_queue_partition(&q,1,0));
    assert(ss_npu_queue_submit(&q,a,none,100,&first)==1);
    assert(!ss_npu_queue_partition(&q,0,1));
    ss_npu_handle consumer;
    assert(ss_npu_queue_register(&q,2,&consumer));
    assert(ss_npu_queue_submit(&q,consumer,first,100,&next)==1);
    assert(ss_npu_queue_wake(&q)&&!producer_wakes);
    assert(ss_npu_queue_wait_any(&q,UINT64_MAX)==SS_NPU_EVENT_WAKE&&!waits);
    assert(!ss_npu_queue_wait_any(&q,0));
    requests_during_wait=1;
    assert(ss_npu_queue_wait_any(&q,UINT64_MAX)==SS_NPU_EVENT_WAKE&&producer_wakes==2);
    assert(ss_npu_queue_submit_until(&q,b,none,SS_ACCEL_HIGH,0,100,&urgent)==1&&bells==1);
    assert(urgent.priority==SS_ACCEL_HIGH&&urgent.value==first.value&&running==a&&starts==1);
    assert(ss_npu_queue_wait_until(&q,urgent,0)==0&&waits==1);
    assert(ss_npu_queue_wait_until(&q,urgent,45)==0&&waits==2&&now_us==45);
    assert(!atomic_load(&q.lane[SS_ACCEL_HIGH].waiter)&&!ss_npu_queue_acquire_handle(&q,b));
    assert(ss_npu_queue_wait_any(&q,UINT64_MAX)==SS_NPU_EVENT_DONE);
    assert(ss_npu_queue_wake(&q));
    assert(ss_npu_queue_wait_any(&q,0)==(SS_NPU_EVENT_DONE|SS_NPU_EVENT_WAKE));
    assert(running==b&&ss_npu_queue_status(&q,first)==1&&!ss_npu_queue_status(&q,urgent));
    complete();
    assert(running==consumer&&ss_npu_queue_status(&q,urgent)==1&&!ss_npu_queue_status(&q,next));
    assert(!ss_npu_queue_acquire(&q,first)&&!ss_npu_queue_acquire_handle(&q,consumer));
    assert(ss_npu_queue_acquire(&q,urgent)==1&&output[1][0]==29&&ss_npu_queue_release(&q,urgent));
    /* Both FIFOs have retired receipt 1. Only the high fence belongs here. */
    assert(ss_npu_queue_submit_until(&q,b,first,SS_ACCEL_HIGH,0,100,&urgent)==SS_NPU_QUEUE_INVALID);
    complete();
    assert(ss_npu_queue_acquire(&q,next)==1&&output[2][0]==17&&ss_npu_queue_release(&q,first)&&ss_npu_queue_release(&q,next));
    assert(ss_npu_queue_wait_any(&q,51)==0&&now_us==51);
    requests_during_wait=2;
    assert(ss_npu_queue_wait_any(&q,UINT64_MAX)==-1&&ss_npu_queue_wait_any(&q,0)==SS_NPU_EVENT_WAKE);
    assert(ss_npu_queue_close(&q)==0&&!ss_npu_queue_wake(&q)&&ss_npu_queue_wait_any(&q,0)==-1);
    puts("PASS an urgent request runs between linked stages while the device keeps their tensors");
}

static void expiry_case(ss_npu_handle a,ss_npu_handle b)
{
    const struct ss_npu_fence none={0};
    struct ss_npu_fence first,late,other,dependent,reuse;
    assert(ss_npu_queue_submit_until(&q,a,none,SS_ACCEL_NORMAL,43,100,&first)==1);
    assert(ss_npu_queue_submit_until(&q,b,none,SS_ACCEL_NORMAL,43,100,&late)==1);
    assert(ss_npu_queue_submit(&q,a,none,100,&other)==1);
    now_us=43;
    assert(complete()==SS_NPU_QUEUE_MORE&&!running);
    assert(ss_npu_queue_service_progress(&q,0,0)==1);
    assert(ss_npu_queue_status(&q,first)==1&&ss_npu_queue_status(&q,late)==SS_NPU_QUEUE_EXPIRED);
    assert(running==a&&starts==2&&ss_npu_queue_release(&q,first));
    /* While job 3 runs, publish job 4 after job 2. Job 5 reuses job 2's
     * slot before job 4 can inspect the result stored there. */
    assert(ss_npu_queue_submit(&q,b,late,100,&dependent)==1);
    assert(ss_npu_queue_release(&q,late)&&ss_npu_queue_submit(&q,a,none,100,&reuse)==1);
    assert(complete()==SS_NPU_QUEUE_MORE&&!running);
    assert(ss_npu_queue_service_progress(&q,0,0)==1);
    assert(ss_npu_queue_wait(&q,dependent)==SS_NPU_QUEUE_CANCELLED);
    assert(running==a&&native_job.fence.value==3&&reuse.value==5);
    assert(ss_npu_queue_acquire_handle(&q,b)==1&&output[1][0]==0);
    assert(ss_npu_queue_release(&q,other)&&ss_npu_queue_release(&q,dependent));
    complete();
    assert(ss_npu_queue_acquire(&q,reuse)==1&&ss_npu_queue_release(&q,reuse));
    assert(ss_npu_queue_submit(&q,b,late,100,&dependent)==SS_NPU_QUEUE_INVALID);
    assert(finishes==3&&npu_queue_idle(&native_queue));
    puts("PASS queued expiry cancels dependent work across slot reuse without consuming hardware fences");
}

int main(int argc,char **argv)
{
    const int mode=argc>1?atoi(argv[1]):0;
    literal=mode==17;
    sparse=mode==11;
    staged=mode==14||mode==16;
    if(literal||(mode>=3&&mode<=7))linked=1;
    if(mode>=4&&mode<=7)admission_failure=(unsigned)mode;
    const struct ss_npu_queue_backend b={identity,on_core,request,open_backend,close_backend,
        start,finish,cache,cache_complete,doorbell,notify,wait,sequence,wake_producer};
    const struct npu_queue_ops ops={validate_native,start_native,complete_native,notify_native};
    assert(npu_queue_init(&native_queue,&ops,&q));
    for(unsigned i=0;i<2+staged;++i){
        struct a733_npu_command cmd={.device=i+1};
        assert(npu_queue_register(&native_queue,&native_command[i],&cmd));
    }
    const unsigned handles=sparse?PACK:4,tensors=sparse?2*PACK:16;
    const unsigned depth=getenv("NPU_QUEUE_DEPTH")?(unsigned)strtoul(getenv("NPU_QUEUE_DEPTH"),NULL,0):64u;
    const size_t table_bytes=ss_npu_queue_tables_bytes(handles,tensors,4,depth);
    unsigned char *tables=aligned_alloc(8,(table_bytes+7)&~(size_t)7);
    assert(tables&&!ss_npu_queue_service_tables(&q,handles,tensors,4,depth,tables,64));
    assert(!ss_npu_queue_service_tables(&q,handles,tensors,4,depth,tables,table_bytes-1));   /* one byte short of the ring: refused */
    assert(ss_npu_queue_service_tables(&q,handles,tensors,4,depth,tables,table_bytes));
    /* The application can write all the reserved tables before open. */
    memset(q.tables,0xa5,q.table_bytes);
    struct ss_npu_queue *pub=NULL;
    assert(ss_npu_queue_open(3,0,&pub)==-1&&!requests&&!pub);
    assert(ss_npu_queue_service_bind(&q,&b,NULL));
    assert(ss_npu_queue_open(3,0,&pub)==-1&&!requests&&!pub);
    admitted=1;
    if(mode==12){
        /* Stop after the producer sees IDLE, before it publishes its identity. */
        q.backend.identity=cancel_open;
        assert(ss_npu_queue_open(3,0,&pub)==-1);
        q.backend.identity=identity;
        assert(ss_npu_queue_open(3,0,&pub)==-1&&ss_npu_queue_service_step(&q)==-1);
        assert(!pub&&!requests&&!notifications&&!starts);
        puts("PASS cancellation during open leaves the queue failed without posting a request");return 0;
    }
    if(argc>1&&atoi(argv[1])==8){
        /* The ring holds the depth the application declared: one more is refused and exactly that many is accepted,
         * whatever that number is. */
        assert(ss_npu_queue_open(depth+1,0,&pub)==-1&&requests==0);
        assert(ss_npu_queue_open(depth,0,&pub)==0&&requests==1);
        printf("PASS a ring of %u entries is accepted and one more is refused\n",depth);return 0;
    }
    if(argc>1&&atoi(argv[1])==9){
        /* Links chosen at open: copied once into the queue for the backend, refused when malformed, ignored when polling. */
        const struct ss_npu_queue_edge want[2]={{0,0,1,0},{1,0,0,0}};
        assert(ss_npu_queue_open_linked(3,0,want,5,&pub)==-1&&requests==0);
        assert(ss_npu_queue_open_linked(3,0,NULL,1,&pub)==-1&&requests==0);
        assert(ss_npu_queue_open_linked(3,0,want,2,&pub)==0&&requests==1);
        assert(q.requested_links==2&&!memcmp(q.requested,want,sizeof(want)));
        struct ss_npu_queue_edge other={1,1,0,1};
        assert(ss_npu_queue_open_linked(3,0,&other,1,&pub)==0&&requests==1&&q.requested_links==2&&!memcmp(q.requested,want,sizeof(want)));
        puts("PASS links chosen at open reach the backend once and a malformed table is refused");return 0;
    }
    assert(ss_npu_queue_open(3,0,&pub)==0&&requests==1);
    if(admission_failure){
        assert(ss_npu_queue_service_step(&q)==-1&&!starts&&!cache_calls);
        assert(ss_npu_queue_open(3,0,&pub)==-1&&ss_npu_queue_close(&q)==-1);
        puts("PASS undeclared or malformed tensor alias refused before device/cache work");return 0;
    }
    assert(ss_npu_queue_service_step(&q)==1&&notifications==1);
    assert(ss_npu_queue_open(3,0,&pub)==1&&pub==&q);
    if(sparse){
        /* The tensor budget is full. Only output tensors left alias space unused. */
        assert(q.at+PACK*sizeof(struct ss_npu_queue_alias)==tables+table_bytes);
        /* Recycle the ring while reacquiring through the intermediate handle. */
        assert(q.handle[31].group==q.handle[0].group&&q.handle[PACK-1].group==q.handle[0].group);
        /* A pointer obtained even before first submit stays visible on
         * every acquisition. The other producer is exposed via dirty(). */
        struct ss_npu_tensor tensor;
        assert(ss_npu_queue_tensor(&q,PACK,SS_NPU_OUTPUT,0,&tensor)&&!cache_calls);
        struct ss_npu_fence f={0};
        for(unsigned i=0;i<1024;++i){
            assert(ss_npu_queue_dirty(&q,PACK,SS_NPU_INPUT,0,0,1));
            assert(ss_npu_queue_submit(&q,1,(struct ss_npu_fence){0},100,&f)==1&&f.value==i+1);
            assert(ss_npu_queue_acquire_handle(&q,PACK)==0);
            complete();
            assert(ss_npu_queue_release(&q,f)&&ss_npu_queue_acquire_handle(&q,PACK)==1);
            /* First use cleans the external input and all three outputs.
             * Later submits clean one dirty alias. Every acquire touches three outputs. */
            assert(cache_calls==7+i*4&&completed_ranges==cache_calls&&cache_batches==2*(i+1));
        }
        assert(ss_npu_queue_close(&q)==0&&ss_npu_queue_service_step(&q)==1&&closed);
        puts("PASS transitive aliases share one lease across ring wraps");return 0;
    }
    if(literal){
        struct ss_npu_tensor t;
        struct ss_npu_fence a,b;
        assert(!ss_npu_queue_tensor(&q,1,SS_NPU_INPUT,0,&t));
        assert(ss_npu_queue_submit(&q,1,(struct ss_npu_fence){0},100,&a)==1);
        assert(ss_npu_queue_submit(&q,2,a,100,&b)==1&&cache_calls==2);
        complete();complete();
        assert(ss_npu_queue_acquire(&q,b)==1&&cache_calls==3&&output[1][0]==71);
        assert(ss_npu_queue_release(&q,a)&&ss_npu_queue_release(&q,b));
        return 0;
    }
    if(linked){linked_case();return 0;}
    if(mode==10)return sequence_case(argc>2?argv[2]:"");
    ss_npu_handle a=0,bh=0;assert(ss_npu_queue_register(&q,0,&a)&&a==1);
    assert(ss_npu_queue_register(&q,1,&bh)&&bh==2);
    assert(!ss_npu_queue_register(&q,2+staged,&bh));
    struct ss_npu_tensor tensor;
    assert(ss_npu_queue_tensor(&q,a,SS_NPU_INPUT,0,&tensor)&&tensor.data==input[0]);
    memset(input[0],17,64);memset(input[1],29,64);
    if(mode==14){priority_case(a,bh);return 0;}
    if(mode==15){expiry_case(a,bh);return 0;}
    if(argc>1)fault=(unsigned)atoi(argv[1]);
    struct ss_npu_fence f1,f2,f3,unchanged={.value=19};
    assert(ss_npu_queue_submit_until(&q,a,(struct ss_npu_fence){0},SS_ACCEL_NORMAL,42,0,&unchanged)==SS_NPU_QUEUE_INVALID);
    assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},1000001,&unchanged)==SS_NPU_QUEUE_INVALID);
    assert(ss_npu_queue_submit_until(&q,a,(struct ss_npu_fence){0},SS_ACCEL_NORMAL,42,100,&unchanged)==SS_NPU_QUEUE_EXPIRED);
    assert(!unchanged.queue&&unchanged.value==19&&!cache_calls&&!bells&&!atomic_load(&q.lane[SS_ACCEL_NORMAL].published));
    assert(ss_npu_queue_tensor(&q,a,SS_NPU_INPUT,0,&tensor));
    expected_timeout=1000000;
    int first=ss_npu_queue_submit_until(&q,a,(struct ss_npu_fence){0},SS_ACCEL_NORMAL,43,1000000,&f1);
    expected_timeout=100;
    if(fault==1){assert(first==-1&&f1.value==1&&q.group[q.handle[0].group].device_owned);goto retained;}
    assert(first==1&&bells==1&&starts==1&&cache_calls==(staged?3u:2u));
    assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){&q,2,SS_ACCEL_NORMAL},100,&unchanged)==SS_NPU_QUEUE_INVALID&&unchanged.value==19);
    assert(ss_npu_queue_submit(&q,bh,f1,100,&f2)==1);
    const unsigned reads=counter_reads;
    if(mode==16){
        /* Failure during the first CPU lookup must keep the pointer private. */
        complete();
        assert(running==2&&ss_npu_queue_acquire(&q,f1)==1&&cache_calls==6);
        q.backend.cache_complete=timeout_during_acquire;
        assert(!ss_npu_queue_tensor(&q,a,SS_NPU_OUTPUT,0,&tensor));
        assert(tensor.data==input[0]&&q.handle[0].private_output&&native_job.held);
        goto retained;
    }
    if(mode==13){
        /* The second job times out while the CPU invalidates the first job's output. */
        complete();
        assert(running==2&&ss_npu_queue_status(&q,f1)==1);
        q.backend.cache_complete=timeout_during_acquire;
        assert(ss_npu_queue_acquire(&q,f1)==-1);
        assert(q.group[0].device_owned&&q.group[1].device_owned&&native_job.held);
        goto retained;
    }
    assert(ss_npu_queue_submit(&q,a,f2,100,&f3)==1&&bells==1&&cache_calls==4);
    assert(ss_npu_queue_submit(&q,a,f3,1000001,&unchanged)==SS_NPU_QUEUE_INVALID);
    assert(ss_npu_queue_submit_until(&q,a,f3,SS_ACCEL_NORMAL,42,1000000,&unchanged)==0&&unchanged.value==19);
    assert(counter_reads==reads);
    assert(!ss_npu_queue_tensor(&q,a,SS_NPU_OUTPUT,0,&tensor));
    assert(!ss_npu_queue_dirty(&q,a,SS_NPU_INPUT,0,0,1));
    assert(ss_npu_queue_close(&q)==0);
    assert(!ss_npu_queue_release(&q,f2));
    complete();
    if(fault==2){assert(q.group[q.handle[0].group].device_owned);goto retained;}
    assert(ss_npu_queue_status(&q,f1)==1&&ss_npu_queue_acquire(&q,f1)==0);
    assert(ss_npu_queue_release(&q,f1)==1);
    struct ss_npu_fence f4;
    assert(ss_npu_queue_submit(&q,a,f3,100,&f4)==1&&bells==1&&cache_calls==4);
    /* Complete only the requested final waiter; intermediate IRQs do not wake. */
    identities=core_checks=0;
    assert(ss_npu_queue_wait(&q,f4)==1&&waits==3&&notifications==2);
    /* Check the caller on entry and after each wait, including early wakes. */
    assert(identities==1+waits&&core_checks==1+waits&&!atomic_load(&q.lane[SS_ACCEL_NORMAL].waiter));
#ifdef SUNSTONE_NPU_WAKE_TIMING
    assert(q.wake.resumed&&ss_npu_queue_wait(&q,f4)==1&&!q.wake.resumed);
#endif
    identities=core_checks=0;
    assert(ss_npu_queue_acquire(&q,f2)==1&&output[1][0]==29);
    assert(ss_npu_queue_acquire(&q,f3)==1&&output[0][0]==17&&cache_calls==6);
    assert(identities==2&&core_checks==2);
    assert(ss_npu_queue_release(&q,f2)&&ss_npu_queue_release(&q,f3)&&ss_npu_queue_release(&q,f4));
    assert(ss_npu_queue_acquire(&q,f3)==-1);
    assert(ss_npu_queue_tensor(&q,a,SS_NPU_INPUT,0,&tensor));
    assert(!ss_npu_queue_dirty(&q,a,(enum ss_npu_tensor_kind)-1,0,0,1));
    memset(tensor.data,53,64);
    assert(!ss_npu_queue_dirty(&q,a,SS_NPU_INPUT,0,63,2));
    assert(ss_npu_queue_dirty(&q,a,SS_NPU_INPUT,0,0,64));
    struct ss_npu_fence f5;
    assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},100,&f5)==1&&bells==2&&cache_calls==7);
    race=1;complete(); /* Publication after idle clear is rechecked. */
    assert(injected.value==6&&running==1&&starts==6&&bells==3);
    complete();assert(ss_npu_queue_acquire(&q,injected)==1&&output[0][0]==53);
    assert(ss_npu_queue_release(&q,f5)&&ss_npu_queue_release(&q,injected));
    task=2;assert(ss_npu_queue_status(&q,f5)==-1);task=1;
    struct ss_npu_fence f7,f8;
    /* Both groups return to the device without any new CPU writes. */
    const unsigned batches=cache_batches;
    assert(ss_npu_queue_submit(&q,a,(struct ss_npu_fence){0},100,&f7)==1);
    complete();assert(ss_npu_queue_release(&q,f7));
    assert(ss_npu_queue_submit(&q,bh,(struct ss_npu_fence){0},100,&f8)==1);
    complete();assert(ss_npu_queue_release(&q,f8));
    assert(cache_batches==batches&&cache_calls==8);
    /* Recycled receipts cannot strand independent handle leases either. */
    assert(ss_npu_queue_acquire(&q,f1)==-1);
    assert(ss_npu_queue_acquire_handle(&q,a)==1&&ss_npu_queue_acquire_handle(&q,bh)==1);
    atomic_store(&q.lane[SS_ACCEL_NORMAL].published,UINT64_MAX);
    atomic_store(&q.lane[SS_ACCEL_NORMAL].completed,UINT64_MAX);
    atomic_store(&q.lane[SS_ACCEL_NORMAL].released,UINT64_MAX);
    assert(ss_npu_queue_submit(&q,a,injected,100,&unchanged)==SS_NPU_QUEUE_INVALID&&unchanged.value==19);
    assert(ss_npu_queue_close(&q)==0&&requests==2);
    assert(ss_npu_queue_service_step(&q)==1&&closed==1&&ss_npu_queue_close(&q)==1);
    assert(ss_npu_queue_open(3,0,&pub)==-1&&requests==2);
    puts("PASS two resident handles, dependencies, backpressure, wrap, ownership, final wait and idle race");return 0;
retained:
    assert(ss_npu_queue_status(&q,f1)==-1&&ss_npu_queue_acquire(&q,f1)==-1);
    assert(!ss_npu_queue_release(&q,f1)&&ss_npu_queue_close(&q)==-1&&!closed);
    puts("PASS retained failure preserves receipts and device buffer leases");return 0;
}
