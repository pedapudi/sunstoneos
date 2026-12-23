#include "os-task.h"
#include "npu-placement.h"
#include "sunstone_npu_queue.h"
#include <stdatomic.h>

extern const struct ss_npu_queue_edges ss_npu_queue_edges __attribute__((weak));

/* Elastic A55 pool for heavy movable OS owners (docs/designs/service-placement.md): cores 1..5 minus declared
 * real-time cores, and minus core 1 (OS_NPU_CORE) while the NPU is open or statically declared. */
#define OS_ELASTIC_MAX 16u
static TaskHandle_t elastic_tasks[OS_ELASTIC_MAX];
static unsigned elastic_count;
static atomic_uint elastic_npu_open;

static uint32_t elastic_mask_for(unsigned npu_open)
{
    const uint32_t base = a733_rt_effective_app_mask();
    const unsigned declared = &ss_npu_queue_edges != NULL && ss_npu_queue_edges.count != 0;
    if (npu_open || declared) {
        const uint32_t without_npu = base & ~(1u << OS_NPU_CORE);
        if (without_npu) return without_npu;
    }
    return base;
}

uint32_t os_elastic_pool_mask(void)
{
    return elastic_mask_for(atomic_load_explicit(&elastic_npu_open, memory_order_acquire));
}

void os_elastic_pool_register(TaskHandle_t task)
{
    if (!task) return;
    uint32_t mask = 0;
    const int running = xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
    if (running) taskENTER_CRITICAL();
    int found = 0;
    for (unsigned i = 0; i < elastic_count; ++i)
        if (elastic_tasks[i] == task) { found = 1; break; }
    if (!found && elastic_count < OS_ELASTIC_MAX)
        elastic_tasks[elastic_count++] = task;
    mask = elastic_mask_for(atomic_load_explicit(&elastic_npu_open, memory_order_acquire));
    if (running) taskEXIT_CRITICAL();
#if configNUMBER_OF_CORES > 1
    for (;;) {
        vTaskCoreAffinitySet(task, mask);
        const uint32_t now = os_elastic_pool_mask();
        if (now == mask) break;
        mask = now;
    }
#else
    (void)mask;
#endif
}

void os_elastic_pool_exclude_npu(int exclude)
{
    const unsigned want = exclude ? 1u : 0u;
    TaskHandle_t snapshot[OS_ELASTIC_MAX];
    unsigned count = 0;
    uint32_t mask = 0;
    const int running = xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
    if (running) taskENTER_CRITICAL();
    atomic_store_explicit(&elastic_npu_open, want, memory_order_release);
    mask = elastic_mask_for(want);
    count = elastic_count;
    for (unsigned i = 0; i < count; ++i) snapshot[i] = elastic_tasks[i];
    if (running) taskEXIT_CRITICAL();
#if configNUMBER_OF_CORES > 1
    for (unsigned i = 0; i < count; ++i)
        vTaskCoreAffinitySet(snapshot[i], mask);
#else
    (void)snapshot;
    (void)count;
    (void)mask;
#endif
}
