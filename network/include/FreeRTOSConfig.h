#ifndef SUNSTONE_NETWORK_FREERTOS_CONFIG_H
#define SUNSTONE_NETWORK_FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H
#include "../../include/FreeRTOSConfig.h"
#undef configSUPPORT_DYNAMIC_ALLOCATION
#define configSUPPORT_DYNAMIC_ALLOCATION 1
/* The kernel's own allocations, such as the radio record and the PMU result. The network task's large storage comes from
 * sunstone_net_memory (network/allocator.c), which in the OS image is the unified ledger. A host model has no ledger and
 * takes that storage from this heap, sized with SUNSTONE_NET_HEAP_BYTES. */
#ifdef SUNSTONE_NET_HEAP_BYTES
#define configTOTAL_HEAP_SIZE SUNSTONE_NET_HEAP_BYTES
#else
#define configTOTAL_HEAP_SIZE (256u * 1024u)
#endif
#define configAPPLICATION_ALLOCATED_HEAP 1
#define configUSE_MALLOC_FAILED_HOOK 0
#define INCLUDE_xTaskGetCurrentTaskHandle 1
#define INCLUDE_xTaskGetSchedulerState 1
#define INCLUDE_vTaskDelete 1
#endif
