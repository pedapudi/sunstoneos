#include "application.h"
#include "../board/application.h"
#include <stdbool.h>
#include "semphr.h"
#include <stdatomic.h>

static StaticSemaphore_t directory_storage;
static _Atomic(SemaphoreHandle_t) directory_mutex;

const char *os_obs_app_name(void)
{
    return ss_application.name;
}

bool os_obs_app_lifetime_ended(void)
{
    return os_application_finished() || atomic_load_explicit(&board.fatal, memory_order_acquire);
}

/* Startup registration runs serially on the boot CPU before scheduling.
 * At runtime directory operations can sleep; the sampler of an already open
 * published record does not enter FreeRTOS. */
void os_obs_directory_lock(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return;
    SemaphoreHandle_t lock = atomic_load_explicit(&directory_mutex, memory_order_acquire);
    if (!lock) {
        taskENTER_CRITICAL();
        lock = atomic_load_explicit(&directory_mutex, memory_order_relaxed);
        if (!lock) {
            lock = xSemaphoreCreateMutexStatic(&directory_storage);
            configASSERT(lock);
            atomic_store_explicit(&directory_mutex, lock, memory_order_release);
        }
        taskEXIT_CRITICAL();
    }
    BaseType_t taken = xSemaphoreTake(lock, portMAX_DELAY);
    configASSERT(taken == pdTRUE);
}

void os_obs_directory_unlock(void)
{
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) return;
    BaseType_t given = xSemaphoreGive(atomic_load_explicit(&directory_mutex, memory_order_relaxed));
    configASSERT(given == pdTRUE);
}
