/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_PRIORITY_ORDER_H
#define SUNSTONE_OS_PRIORITY_ORDER_H
/* Runtime enforcement of the call-dependency priority rule: every task that
 * hands a request to an owner task and waits for its completion must have base
 * priority at or below the owner's base priority. Owner calls use notifications
 * and queues rather than mutexes, so priority inheritance does not rescue an
 * inversion. Checking at the submit/call primitives observes real call edges
 * directly instead of relying on a separate hand-maintained edge list. */
#include "FreeRTOS.h"
#include "task.h"

static inline void os_owner_priority_check(TaskHandle_t owner)
{
#if defined(INCLUDE_uxTaskPriorityGet) && INCLUDE_uxTaskPriorityGet == 1 && \
    defined(configUSE_MUTEXES) && configUSE_MUTEXES == 1
    if (!owner) return;
#if defined(INCLUDE_xTaskGetSchedulerState) && INCLUDE_xTaskGetSchedulerState == 1
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return;
#endif
    const TaskHandle_t caller = xTaskGetCurrentTaskHandle();
    if (!caller || caller == owner) return;
    configASSERT(uxTaskBasePriorityGet(caller) <= uxTaskBasePriorityGet(owner));
#else
    (void)owner;
#endif
}
#endif
