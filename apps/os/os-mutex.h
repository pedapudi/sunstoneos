#ifndef SUNSTONE_APPS_OS_MUTEX_H
#define SUNSTONE_APPS_OS_MUTEX_H
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include <stdatomic.h>

/* A mutex of the OS that its first caller creates. That caller may be an application task: counting an OS lock across the
 * creation makes the mutex the OS's and not the application's own (include/os_space.h). */
static inline SemaphoreHandle_t os_mutex(_Atomic(SemaphoreHandle_t) *handle, StaticSemaphore_t *storage)
{
    SemaphoreHandle_t m = atomic_load_explicit(handle, memory_order_acquire);
    if (m) return m;
    taskENTER_CRITICAL();
    m = atomic_load_explicit(handle, memory_order_relaxed);
    if (!m) {
#ifdef SUNSTONE_OS_SPACE_H
        os_space_lock_count(1);
#endif
        m = xSemaphoreCreateMutexStatic(storage);
#ifdef SUNSTONE_OS_SPACE_H
        os_space_lock_count(-1);
#endif
        configASSERT(m);
        atomic_store_explicit(handle, m, memory_order_release);
    }
    taskEXIT_CRITICAL();
    return m;
}
#endif
