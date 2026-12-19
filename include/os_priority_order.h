/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_PRIORITY_ORDER_H
#define SUNSTONE_OS_PRIORITY_ORDER_H
/* Priority order on the calls that hand a request to an owner task and wait for it.
 *
 * Owner calls go through notifications, queues and flags, not mutexes, so a mutex's priority inheritance does not
 * reach them. A caller above its owner would wait while every task between the two priorities runs ahead of the
 * owner: an unbounded wait (priority inversion). Two rules keep the wait bounded.
 *
 * The OS's own tasks follow the call-dependency table (apps/os/os-services.h): an OS task's base priority is at or
 * below that of every owner it calls. os_owner_priority_check enforces it on every submit path. A violation is a defect
 * of the table, so on the integrated A733 OS (SUNSTONE_A733_OS with SUNSTONE_CRUMBS) it records a symbolized
 * board_failure crumb with the caller's and the owner's priorities and closes the board through board_fail_at() instead
 * of calling platform_panic(), which would mask core 0 interrupts and drop USB0 before the host could read a reply or
 * collect a record. Host and QEMU builds abort through configASSERT().
 *
 * An application task chooses any priority (docs/designs/scheduler-realtime.md, "Priorities"), so it may outrank the
 * owner it calls, and an OS task may run above its base on a priority an application lent it. Such a caller lends the
 * owner its priority for as long as it waits (kernel/scheduler/freertos.c, ss_kernel_lend): the owner serves the work
 * queued ahead of the caller and the caller's own request at the caller's priority, and a task between the two delays
 * the caller no more than the owner's own work does. os_owner_lend makes the check, begins the loan when the caller's
 * priority is above the owner's declared priority, and returns whether it lent; a call from at or below the owner costs
 * one priority read. os_owner_lend_end ends the loan once the caller stops waiting, after the request completed or when
 * the caller gives up on it, so every return path after os_owner_lend passes through it. Before the scheduler starts
 * nothing runs between, and nothing is lent. */
#include "FreeRTOS.h"
#include "task.h"
#include <stdint.h>

#if defined(SUNSTONE_A733_OS) && (defined(SUNSTONE_CRUMBS) || !defined(__aarch64__))
#include "sunstone_crumb.h"
extern void board_fail_at(uint32_t site, uint32_t value, const void *caller) __attribute__((weak));
#endif

/* The kernel's lending (kernel/scheduler/freertos.c; the host model in checks/host/host_rtos.c). */
void ss_kernel_lend(TaskHandle_t server);
void ss_kernel_lend_end(void);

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

/* An application's task carries the application's tag (include/os_space.h). */
static inline int os_owner_caller_is_application(void)
{
#if defined(configUSE_APPLICATION_TASK_TAG) && configUSE_APPLICATION_TASK_TAG == 1
    return xTaskGetApplicationTaskTag(NULL) != NULL;
#else
    return 0;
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
    if (caller_priority <= owner_priority || os_owner_caller_is_application()) return;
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

#if defined(INCLUDE_uxTaskPriorityGet) && INCLUDE_uxTaskPriorityGet == 1 && \
    defined(INCLUDE_xTaskGetSchedulerState) && INCLUDE_xTaskGetSchedulerState == 1
#define os_owner_lend(owner, owner_priority) \
    (os_owner_priority_check(owner_priority), os_owner_lend_to((owner), (owner_priority)))
static inline int os_owner_lend_to(TaskHandle_t owner, UBaseType_t owner_priority)
{
    if (!owner || xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED ||
        uxTaskPriorityGet(NULL) <= owner_priority) return 0;
    ss_kernel_lend(owner);
    return 1;
}
static inline void os_owner_lend_end(int lent)
{
    if (lent) ss_kernel_lend_end();
}
#else
#define os_owner_lend(owner, owner_priority) ((void)(owner), (void)(owner_priority), 0)
#define os_owner_lend_end(lent) ((void)(lent))
#endif
#endif
