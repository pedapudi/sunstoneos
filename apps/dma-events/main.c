/* Finite consumer of the OS RAM-copy owner; no direct device access. */
#include "sunstone_app.h"
#include "sunstone_dma.h"
#include "report.h"
#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_task_capacity.h"
#include <stdatomic.h>
#include <string.h>

/* The report is larger than the 48-byte fixed record. */
const uint32_t ss_result_bytes=sizeof(struct dma_event_result);

void dma_events_main(void);
void dma_events_init(void);
static uint64_t now(void){return ss_counter_ticks()/24;}
static StaticTask_t worker;
SS_LINKED_TASKS(dma_client, worker);
static StackType_t stack[2048];
static struct dma_event_result result;
static atomic_uint completed;

static void wait_reply(void)
{
    if (ss_dma_wait_until(UINT64_MAX) != 1) ss_fail(0xd11);
}
static void accepted(int (*operation)(void),unsigned site)
{
    int r;
    while(!(r=operation()))wait_reply();
    if(r<0)ss_fail(site);
}
static void top(void)
{
    char line[256];
    const char expected[]="CLOCK cpu_l_mhz=1794 cpu_b_mhz=2002 cpu_l_mv=1000 cpu_b_mv=1050 ";
    while(!ss_clock_ready()||ss_throttled()){ ss_progress(); ss_wait_until(UINT64_MAX); }
    if(ss_clock_info(line,sizeof(line))<(int)(sizeof(expected)-1)||memcmp(line,expected,sizeof(expected)-1))ss_fail(0xd03);
}
void dma_events_init(void)
{
    ss_main_task(2, 16384, SS_CORE(6));
}
static void transfer(void *receiver)
{
    result=(struct dma_event_result){.magic=UINT64_C(0x31545645414d444f),.version=2};
    struct ss_dma_buffers buffers;
    int r;while(!(r=ss_dma_open(&buffers)))wait_reply();if(r<0||buffers.bytes!=4096)ss_fail(0xd05);
    /* Let the OPEN publication leave the worker's notification before the
     * declared one-second no-event observation window. */
    if(!ss_sleep_until(now()+DMA_EVENT_IDLE_US))ss_fail(0xd06);
    if(!ss_dma_owner_stats(&result.before)||!result.before.waiting)ss_fail(0xd06);
    result.idle_begin_us=now();
    if(!ss_sleep_until(result.idle_begin_us+DMA_EVENT_IDLE_US))ss_fail(0xd07);
    result.idle_end_us=now();
    if(!ss_dma_owner_stats(&result.after)||!result.after.waiting||
       result.after.wakes!=result.before.wakes||result.after.idle_timeouts!=result.before.idle_timeouts||
       result.after.irqs!=result.before.irqs)ss_fail(0xd07);
    ss_activity_begin();
    for(unsigned job=0;job<DMA_EVENT_JOBS;++job){
        struct ss_dma_owner_stats started,completed;
        if(!ss_dma_owner_stats(&started))ss_fail(0xd0f);
        uint8_t *source=buffers.source,*destination=buffers.destination;
        for(unsigned i=0;i<buffers.bytes;++i){source[i]=(uint8_t)(i*17u+job*31u);destination[i]=0xa5;}
        /* Different offsets inside different lines. Preserve both dirty margins. */
        const uint32_t src=job?77u:0u,dst=job?157u:0u,bytes=job?1025u:buffers.bytes;
        while(!(r=ss_dma_submit(src,dst,bytes)))wait_reply();
        if(r<0)ss_fail(0xd08);
        accepted(ss_dma_complete,0xd09);
        for(unsigned i=0;i<buffers.bytes;++i){
            const uint8_t expected=i>=dst&&i<dst+bytes?(uint8_t)((src+i-dst)*17u+job*31u):0xa5u;
            if(destination[i]!=expected)ss_fail_value(0xd0a,i);
        }
        if(!ss_dma_owner_stats(&completed)||completed.irqs<=started.irqs||
           completed.deadline_expiries!=started.deadline_expiries)ss_fail(0xd10);
        result.job_irqs[job]=completed.irqs-started.irqs;
        result.job_deadline_expiries[job]=completed.deadline_expiries-started.deadline_expiries;
        ++result.jobs;result.compared_bytes+=bytes;accepted(ss_dma_reap,0xd0b);
    }
    accepted(ss_dma_close,0xd0c);accepted(ss_dma_retire,0xd0d);
    atomic_store_explicit(&completed,1,memory_order_release);
    xTaskNotifyGive((TaskHandle_t)receiver);
    for (;;) vTaskSuspend(NULL);
}

void dma_events_main(void)
{
    top();
    /* Two idle intervals, two 500 ms DMA timeouts and a second for setup and retirement. */
    const uint64_t end=now()+2*DMA_EVENT_IDLE_US+2000000;
    if (!ss_task_create_static_affinity_set(transfer,"dma-copy",sizeof(stack)/sizeof(*stack),
            xTaskGetCurrentTaskHandle(),2,stack,&worker,ss_worker_cores())) ss_fail(0xd12);
    while (!atomic_load_explicit(&completed,memory_order_acquire)) {
        if (now()>=end) ss_fail(0xd13);
        ss_progress();
        (void)ulTaskNotifyTake(pdTRUE,pdMS_TO_TICKS(250));
    }
    if(!ss_dma_owner_stats(&result.stopped)||!result.stopped.retired||
       result.stopped.irqs-result.after.irqs<DMA_EVENT_JOBS)ss_fail(0xd0e);
    ss_activity_end(1);ss_finish(&result,sizeof(result));
}
