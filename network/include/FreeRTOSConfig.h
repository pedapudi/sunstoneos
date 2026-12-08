#ifndef SUNSTONE_NETWORK_FREERTOS_CONFIG_H
#define SUNSTONE_NETWORK_FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H
#include "../../include/FreeRTOSConfig.h"
#undef configSUPPORT_DYNAMIC_ALLOCATION
#define configSUPPORT_DYNAMIC_ALLOCATION 1
/* The kernel's own allocations: the network service's sockets, the radio record and the PMU result. The network stack's
 * large storage (its streams, segment table, buffers and event queue) comes from sunstone_net_memory
 * (FreeRTOSIPConfig.h), which in the OS image is the unified ledger. The network models have no ledger and take that
 * storage from this heap; cmake/radio-network.cmake sizes theirs with SUNSTONE_NET_HEAP_BYTES. */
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
