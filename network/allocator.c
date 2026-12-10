#include "FreeRTOS.h"
#include "task.h"
#include "sunstone_net_memory.h"
#include <stdatomic.h>
#include <stdint.h>

extern uint8_t __device_pool_end[], __uncached_pool_start[];
static atomic_int prepared;

void *sunstone_net_memory(size_t bytes)
{
    int state = atomic_load_explicit(&prepared, memory_order_acquire);
    if (!state) {
        taskENTER_CRITICAL();
        state = atomic_load_explicit(&prepared, memory_order_relaxed);
        if (!state) {
            /* The standalone board has no OS ledger. Its write-back device
             * pool ends on a page boundary below the uncached pool. Everything
             * between those linker reservations is free write-back RAM. */
            uintptr_t low = (uintptr_t)__device_pool_end;
            uintptr_t high = (uintptr_t)__uncached_pool_start;
            state = -1;
            if (high > low && !((low | high) & 4095u)) {
                const HeapRegion_t regions[] = {{__device_pool_end, high - low}, {NULL, 0}};
                vPortDefineHeapRegions(regions);
                state = 1;
            }
            atomic_store_explicit(&prepared, state, memory_order_release);
        }
        taskEXIT_CRITICAL();
    }
    return state > 0 ? pvPortMalloc(bytes) : NULL;
}

void sunstone_net_memory_release(void *memory) { vPortFree(memory); }
