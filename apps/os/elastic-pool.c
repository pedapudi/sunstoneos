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

static int npu_declared(void)
{
    return &ss_npu_queue_edges != NULL && ss_npu_queue_edges.count != 0;
}

uint32_t os_elastic_pool_mask(void)
{
    const uint32_t base = a733_rt_effective_app_mask();
    if (npu_declared() || atomic_load_explicit(&elastic_npu_open, memory_order_acquire)) {
        const uint32_t without_npu = base & ~OS_NPU_AFFINITY;
        if (without_npu) return without_npu;
    }
    return base;
}

void os_elastic_pool_register(TaskHandle_t task)
{
    /* Owners start with os_elastic_affinity(). A declared queue fixes that mask for the image. */
    if (!task || npu_declared()) return;
    const int running = xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
    if (running) taskENTER_CRITICAL();
    int found = 0;
    for (unsigned i = 0; i < elastic_count; ++i)
        if (elastic_tasks[i] == task) { found = 1; break; }
    if (!found && elastic_count < OS_ELASTIC_MAX)
        elastic_tasks[elastic_count++] = task;
    if (!running) return;
    taskEXIT_CRITICAL();
#if configNUMBER_OF_CORES > 1
    /* Only live creation can race an NPU transition before registration. */
    uint32_t mask = os_elastic_pool_mask();
    for (;;) {
        vTaskCoreAffinitySet(task, mask);
        const uint32_t now = os_elastic_pool_mask();
        if (now == mask) break;
        mask = now;
    }
#endif
}

void os_elastic_pool_exclude_npu(int exclude)
{
    if (npu_declared()) return;
    const int running = xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED;
    if (running) taskENTER_CRITICAL();
    atomic_store_explicit(&elastic_npu_open, exclude != 0, memory_order_release);
    /* Registration only appends. Later entries apply the current mask themselves. */
    const unsigned count = elastic_count;
    if (running) taskEXIT_CRITICAL();
#if configNUMBER_OF_CORES > 1
    const uint32_t mask = os_elastic_pool_mask();
    for (unsigned i = 0; i < count; ++i)
        vTaskCoreAffinitySet(elastic_tasks[i], mask);
#else
    (void)count;
#endif
}
