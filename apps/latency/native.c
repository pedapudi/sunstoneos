/* The same bounded CPU workload through the existing returning OS lifetime.
 * Native DMA is absent until the OS admits and drains a real DMA0 service. */
#include "sunstone_app.h"
#include "FreeRTOS.h"
#include "task.h"
#include "workload.h"
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
#include "top.h"
#include <stddef.h>
#include <string.h>
#endif
#ifdef SUNSTONE_LATENCY_DMA
#include "sunstone_dma.h"
#define latency_init latency_dma_init
#define latency_main latency_dma_main
enum { DMA_OPEN, DMA_FILL, DMA_SUBMIT, DMA_WAIT, DMA_REAP, DMA_CLOSE, DMA_RETIRE, DMA_DONE };
static struct {
    struct ss_dma_buffers buffers;
    unsigned active,stage,stopping,jobs;
} copy;
static void dma_progress(void)
{
    if(!copy.active||copy.stage==DMA_DONE)return;
    int r=0;
    switch(copy.stage){
    case DMA_OPEN:r=ss_dma_open(&copy.buffers);if(r==1)copy.stage=DMA_FILL;break;
    case DMA_FILL:{
        uint8_t *source=copy.buffers.source;
        for(unsigned i=0;i<copy.buffers.bytes;++i)source[i]=(uint8_t)(i^copy.jobs);
        copy.stage=DMA_SUBMIT;break;}
    case DMA_SUBMIT:r=ss_dma_submit();if(r==1)copy.stage=DMA_WAIT;break;
    case DMA_WAIT:
        r=ss_dma_complete();
        if(r==1){
            const uint8_t *data=copy.buffers.destination;
            for(unsigned i=0;i<copy.buffers.bytes;++i)
                if(data[i]!=(uint8_t)(i^copy.jobs))ss_fail(0xc00|(copy.jobs&255));
            ++copy.jobs;copy.stage=DMA_REAP;
        }
        break;
    case DMA_REAP:r=ss_dma_reap();if(r==1)copy.stage=copy.stopping?DMA_CLOSE:DMA_FILL;break;
    case DMA_CLOSE:r=ss_dma_close();if(r==1)copy.stage=DMA_RETIRE;break;
    case DMA_RETIRE:r=ss_dma_retire();if(r==1)copy.stage=DMA_DONE;break;
    default:ss_fail(0xb10);
    }
    if(r<0)ss_fail(0xb80|(copy.stage<<4)|(copy.jobs&15));
}
void latency_dma_native_start(void)
{copy.active=1;copy.stage=DMA_OPEN;}
unsigned latency_dma_native_stop(void)
{
    copy.stopping=1;
    TickType_t start=xTaskGetTickCount();
    while(copy.stage!=DMA_DONE){
        if((TickType_t)(xTaskGetTickCount()-start)>=100)ss_fail(0xb20|copy.stage);
        latency_workload_progress();vTaskDelay(1);
    }
    if(copy.jobs<2)ss_fail(0xb30);
    return copy.jobs;
}
#endif

static struct {
    struct latency_result latency;
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    struct latency_workload_report workload;
    struct latency_top_report top;
#endif
} result;
_Static_assert(sizeof(result) <= LATENCY_RESULT_LIMIT, "session result capacity");
void latency_workload_progress(void)
{
#ifdef SUNSTONE_LATENCY_DMA
    dma_progress();
#endif
    if (ss_live() < 0) ss_fail(0xb01);
    if (ss_throttled()) ss_fail(0xb05);
    ss_progress();
}
void latency_main(const struct ss_grant *grant);
void latency_init(void);
#ifdef SUNSTONE_LATENCY_RT_CORES
const struct ss_rt_cores ss_rt_cores = { .mask = SUNSTONE_LATENCY_RT_CORES };
#endif

void latency_init(void)
{
    ss_main_task(2, 8192, SS_CORE(6));
    const struct ss_grant *grant = ss_grant();
    if (!grant || grant->main_core != 6 || grant->worker_cores != 0xbf) ss_fail(0xb02);
#ifdef SUNSTONE_LATENCY_NPU
    /* The NPU ring's producer, the NPU's owner tasks and its interrupt on CPU0 (cmake/a733-os.cmake), and the session's models and
     * vectors inputs. */
    if (grant->npu_core != LATENCY_NPU_CORE || grant->region_count != 2) ss_fail_value(LATENCY_NPU_FAIL_GRANT, grant->npu_core);
#endif
    uint64_t frequency;
    __asm__ volatile("mrs %0,cntfrq_el0" : "=r"(frequency));
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    struct latency_top_options {
        uint64_t period_us;
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
        uint64_t original_irq_writer;
#endif
        uint64_t a76_bytes_per_second[2];
    } options = {0};
    if (grant->region_count != 1 ||
        (grant->regions[0].bytes != offsetof(struct latency_top_options, a76_bytes_per_second) &&
         grant->regions[0].bytes != sizeof(options)))
        ss_fail(0xb10);
    memcpy(&options, grant->regions[0].base, grant->regions[0].bytes);
    ss_latency_top_init(options.period_us);
#ifdef SUNSTONE_ACCOUNT_IRQ_COMPARE
    ss_latency_top_select_irq_writer(options.original_irq_writer);
#endif
    latency_workload_pace_a76(options.a76_bytes_per_second, frequency);
#endif
    ss_latency_init(frequency);
    latency_workload_init();
}
static int at_top(void)
{
    char clock[256];
    const char prefix[] = "CLOCK cpu_l_mhz=1794 cpu_b_mhz=2002 cpu_l_mv=1000 cpu_b_mv=1050 ";
    if (ss_clock_info(clock, sizeof(clock)) < (int)(sizeof(prefix) - 1)) return 0;
    for (unsigned i = 0; i < sizeof(prefix) - 1; ++i) if (clock[i] != prefix[i]) return 0;
    return 1;
}
void latency_main(const struct ss_grant *grant)
{
    /* The thermal service publishes reduced load until its first fresh sensor
     * set. Both it and the clock owner notify the application on readiness. */
    const uint64_t ready_by = grant->finish_by_us ? grant->finish_by_us :
        ss_counter_ticks() / 24u + SUNSTONE_LATENCY_RUN_US;
    while (!ss_clock_ready() || ss_throttled()) {
        if (ss_counter_ticks() / 24u >= ready_by || ss_live() < 0) ss_fail(0xb01);
        ss_progress();
        ss_wait_until(ready_by);
    }
    if (!at_top()) ss_fail(0xb03);
#ifdef SUNSTONE_LATENCY_FORCE_FAILURE
    /* Failure-return control: fail once the scheduler runs and the CPU clocks
     * are at their top points, before any workload task exists. The board must
     * lower CPU-B, stop every core and return to the ROM with this record. */
    ss_fail_value(0xb7f, 0x4641494c);
#endif
#ifdef SUNSTONE_LATENCY_FORCE_EL0_ABORT
    /* EL0 exception control: store to an address that no EL1 table entry maps
     * (invalid in both memory layouts), at the same point. The vector must
     * abandon this task, and the board must return to the ROM with the
     * exception's record (docs/designs/failure-return.md). */
    *(volatile uint32_t *)(uintptr_t)UINT32_C(0x7a000000) = 0x41424f52;
    ss_fail(0xb7e);
#endif
    /* The load workers' memory: taken after the checks above, as a task, and bound before the workload starts them. */
    void *traffic;
    if (ss_memory_acquire(LATENCY_CORES * LATENCY_BYTES_PER_CORE, SS_MEMORY_READ | SS_MEMORY_WRITE, &traffic) != SS_MEMORY_OK)
        ss_fail(0xb06);
    latency_workload_bind(traffic);
    ss_activity_begin();
#ifdef SUNSTONE_SCHED_PMU
    ss_sched_pmu_arm();
#endif
#ifdef SUNSTONE_LATENCY_CAUSE
    ss_latency_cause_arm();
#endif
    latency_workload_run(&result.latency);
#ifdef SUNSTONE_LATENCY_SYSINFO_TOP
    latency_workload_snapshot(&result.workload);
    ss_latency_top_snapshot(&result.top);
#endif
    if (!at_top()) ss_fail(0xb03);
    ss_activity_end(1);
    ss_finish(&result, sizeof(result));
}
/* The returning profile has no UART output authority. */
void platform_puts(const char *text)
{ (void)text; ss_fail(0xb04); }
