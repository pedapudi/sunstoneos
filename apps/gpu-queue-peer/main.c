/* SPDX-License-Identifier: MIT */
#include "peer.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdatomic.h>
#define PEER_ELEMENTS 65u
#define PEER_OFFSET 1024u
#define PEER_WAIT_TICKS 4000u
#define PEER_ACCEPT_TICKS 50u
static atomic_uint released,accepted,completed,resets;
void gpu_queue_peer_release(void)
{atomic_store_explicit(&released,1,memory_order_release);}
int gpu_queue_peer_accepted(uint32_t ticks)
{
    TickType_t began=xTaskGetTickCount();
    while (!atomic_load_explicit(&accepted,memory_order_acquire)) {
        if (ss_live()<0 || xTaskGetTickCount()-began>=ticks) return 0;
        ss_progress();vTaskDelay(1);
    }
    return 1;
}
int gpu_queue_peer_wait(uint32_t ticks)
{
    TickType_t began=xTaskGetTickCount();
    while (!atomic_load_explicit(&completed,memory_order_acquire)) {
        if (ss_live()<0 || xTaskGetTickCount()-began>=ticks) return 0;
        ss_progress();vTaskDelay(1);
    }
    return 1;
}
unsigned gpu_queue_peer_resets(void)
{return atomic_load_explicit(&resets,memory_order_acquire);}
static void fill(uint32_t *input,uint32_t a,uint32_t b,uint32_t c)
{for (unsigned i=0;i<PEER_ELEMENTS;++i) {input[i]=a*i;input[PEER_ELEMENTS+i]=b*i+c;}}
static int submit(struct gpu_queue_context c,const struct gpu_queue_job *job,uint32_t ticks)
{
    TickType_t began=xTaskGetTickCount();
    int r;
    while ((r=gpu_queue_submit(c,job))==GPU_QUEUE_PARKED) {
        if (ss_live()<0 || xTaskGetTickCount()-began>=ticks) return r;
        ss_progress();vTaskDelay(1);
    }
    return r;
}
void gpu_queue_peer_main(const struct ss_grant *grant)
{
    if (grant->devices!=SS_DEVICE_GPU || grant->region_count!=0) ss_fail(0x760);
    while (!atomic_load_explicit(&released,memory_order_acquire)) {
        if (ss_live()<0) ss_fail(0x761);
        ss_progress();vTaskDelay(1);
    }
    struct gpu_queue_context c;
    struct gpu_queue_lease_info leases[GPU_QUEUE_INLINE_LEASES];
    if (gpu_queue_context_join(&c,leases)!=GPU_QUEUE_OK) ss_fail(0x762);
    /* The owner's leases, in its order: the output, which the GPU writes, then the input, which the GPU reads. */
    if (leases[0].bytes<PEER_OFFSET+4u*PEER_ELEMENTS || leases[1].bytes<PEER_OFFSET+8u*PEER_ELEMENTS) ss_fail(0x763);
    uint32_t *input=(void *)((unsigned char *)(uintptr_t)leases[1].address+PEER_OFFSET);
    const volatile uint32_t *output=(void *)((unsigned char *)(uintptr_t)leases[0].address+PEER_OFFSET);
    fill(input,11u,5u,3u);
    struct gpu_queue_job job={.sequence=1,.bindings=2,.argument_bytes=4,.groups={3,1,1},
        .binding={{.lease=0,.address=PEER_OFFSET,.sync_offset=PEER_OFFSET,.sync_bytes=4u*PEER_ELEMENTS},
                  {.lease=1,.address=PEER_OFFSET,.sync_offset=PEER_OFFSET,.sync_bytes=8u*PEER_ELEMENTS}}};
    job.arguments[0]=PEER_ELEMENTS;
    int submitted=submit(c,&job,PEER_ACCEPT_TICKS);
    if (submitted==GPU_QUEUE_PARKED) ss_fail(0x764);
    if (submitted!=GPU_QUEUE_OK) ss_fail(0x765);
    atomic_store_explicit(&accepted,1,memory_order_release);
    struct gpu_queue_record record;
    uint32_t expect_a=16u,expect_c=3u;
    int waited=gpu_queue_wait(c,&record,PEER_WAIT_TICKS);
    if (waited==GPU_QUEUE_FAULT && record.sequence==1 && record.result==GPU_QUEUE_FAULT &&
        record.detail==GPU_QUEUE_RESET) {
        /* A reset lost this job: the driver does not replay it, so the peer
         * resubmits once, with new inputs whose sums prove the second run. */
        atomic_store_explicit(&resets,1,memory_order_release);
        fill(input,13u,7u,1u);
        expect_a=20u;expect_c=1u;job.sequence=2;
        if (submit(c,&job,PEER_WAIT_TICKS)!=GPU_QUEUE_OK) ss_fail(0x768);
        waited=gpu_queue_wait(c,&record,PEER_WAIT_TICKS);
    }
    if (waited!=GPU_QUEUE_OK || record.sequence!=job.sequence || record.result!=GPU_QUEUE_OK) ss_fail(0x766);
    for (unsigned i=0;i<PEER_ELEMENTS;++i) if (output[i]!=expect_a*i+expect_c) ss_fail(0x767);
    atomic_store_explicit(&completed,1,memory_order_release);
}
