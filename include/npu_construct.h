#ifndef SUNSTONE_NPU_CONSTRUCT_H
#define SUNSTONE_NPU_CONSTRUCT_H
/* When the NPU's objects may be constructed. Prepare, bind and the service's initialization write records that the NPU's
 * tasks later read without a lock, so they run only while no such task can run: before the scheduler starts, or, in an
 * image whose NPU owner constructs at the service's first open (apps/os/npu.c), in that one owner task while it names
 * itself here. The service's worker, which such a construction creates under a running scheduler, waits until the name
 * is cleared before it reads anything (drivers/npu/npu_service.c worker). An image that constructs before the scheduler
 * defines no constructor. */
#include "FreeRTOS.h"
#include "task.h"
extern TaskHandle_t npu_constructor __attribute__((weak));
static inline int npu_constructing(void)
{
    return xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED ||
        (&npu_constructor && npu_constructor && xTaskGetCurrentTaskHandle() == npu_constructor);
}
/* The worker's side: 1 while a constructor is still at work. */
static inline int npu_construction_pending(void) { return &npu_constructor && npu_constructor; }
#endif
