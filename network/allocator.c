#include "FreeRTOS.h"
#include <stddef.h>
#include <stdint.h>
/* The pinned kernel heap_4 owns this finite arena. No host heap or ISR allocator. */
_Alignas(16) uint8_t ucHeap[configTOTAL_HEAP_SIZE];
/* The network stack's large storage (network/include/FreeRTOSIPConfig.h). The OS image replaces these with the unified
 * ledger (apps/os/radio.c); an image without the ledger takes the storage from the heap above. */
__attribute__((weak)) void *sunstone_net_memory(size_t bytes) { return pvPortMalloc(bytes); }
__attribute__((weak)) void sunstone_net_memory_release(void *memory) { vPortFree(memory); }
