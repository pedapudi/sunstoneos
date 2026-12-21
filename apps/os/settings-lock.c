/* The lock of apps/os/settings-lock.h. */
#include "settings-lock.h"
#include "os-mutex.h"

static StaticSemaphore_t storage;
static _Atomic(SemaphoreHandle_t) handle;

void os_settings_lock(void)
{
    const BaseType_t taken = xSemaphoreTake(os_mutex(&handle, &storage), portMAX_DELAY);
    configASSERT(taken == pdTRUE);
}
void os_settings_unlock(void)
{
    const BaseType_t given = xSemaphoreGive(atomic_load_explicit(&handle, memory_order_relaxed));
    configASSERT(given == pdTRUE);
}
