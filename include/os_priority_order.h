/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_PRIORITY_ORDER_H
#define SUNSTONE_OS_PRIORITY_ORDER_H
/* Runtime enforcement of the call-dependency priority rule: every task that
 * hands a request to an owner task and waits for its completion must have base
 * priority at or below the owner's declared base priority. Owner calls use
 * notifications and queues rather than mutexes, so priority inheritance does
 * not rescue an inversion. Comparing the caller's own base priority against
 * the owner's declared constant priority avoids pinning another task's handle
 * or touching shared TCB state on every request.
 *
 * On the integrated A733 OS (SUNSTONE_A733_OS with SUNSTONE_CRUMBS), a
 * violation records a symbolized board_failure crumb with caller/owner
 * priorities and closes the board through board_fail_at() instead of calling
 * platform_panic(), which would mask core 0 interrupts and drop USB0 before
 * the host could read a reply or collect a record. Host and QEMU builds abort
 * immediately via configASSERT(). */
#include "FreeRTOS.h"
#include "task.h"
#include <stdint.h>

#if defined(SUNSTONE_A733_OS) && (defined(SUNSTONE_CRUMBS) || !defined(__aarch64__))
#include "sunstone_crumb.h"
extern void board_fail_at(uint32_t site, uint32_t value, const void *caller) __attribute__((weak));
#endif

/* Init-time helper for hardware adapters that receive a task handle before the
 * scheduler starts and store its base priority once for later checks. */
static inline UBaseType_t os_owner_priority_of(TaskHandle_t owner)
{
#if defined(INCLUDE_uxTaskPriorityGet) && INCLUDE_uxTaskPriorityGet == 1 && \
    defined(configUSE_MUTEXES) && configUSE_MUTEXES == 1
    return owner ? uxTaskBasePriorityGet(owner) : 0u;
#else
    (void)owner;
    return 0u;
#endif
}

static inline void os_owner_priority_check_at(UBaseType_t owner_priority, uint32_t site, const void *caller)
{
#if defined(INCLUDE_uxTaskPriorityGet) && INCLUDE_uxTaskPriorityGet == 1 && \
    defined(configUSE_MUTEXES) && configUSE_MUTEXES == 1
#if defined(INCLUDE_xTaskGetSchedulerState) && INCLUDE_xTaskGetSchedulerState == 1
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return;
#endif
    const UBaseType_t caller_priority = uxTaskBasePriorityGet(NULL);
    if (caller_priority <= owner_priority) return;
#if defined(SUNSTONE_A733_OS) && (defined(SUNSTONE_CRUMBS) || !defined(__aarch64__))
    if (board_fail_at) {
        board_fail_at(site, ((uint32_t)(caller_priority & 0xffu) << 8) | (uint32_t)(owner_priority & 0xffu), caller);
        return;
    }
#endif
    (void)site;
    (void)caller;
    configASSERT(caller_priority <= owner_priority);
#else
    (void)owner_priority;
    (void)site;
    (void)caller;
#endif
}

#if defined(SUNSTONE_A733_OS) && (defined(SUNSTONE_CRUMBS) || !defined(__aarch64__))
#define os_owner_priority_check(owner_priority) \
    os_owner_priority_check_at((owner_priority), SUNSTONE_CRUMB_FAIL_SITE(BOARD), SUNSTONE_CRUMB_HERE())
#else
#define os_owner_priority_check(owner_priority) \
    os_owner_priority_check_at((owner_priority), 0u, NULL)
#endif
#endif
