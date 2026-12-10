#ifndef SUNSTONE_NETWORK_FREERTOS_CONFIG_H
#define SUNSTONE_NETWORK_FREERTOS_CONFIG_H
#define FREERTOS_CONFIG_H
#include "../../include/FreeRTOSConfig.h"
#ifdef SUNSTONE_BOARD_RADIO_HEAP
#undef configSUPPORT_DYNAMIC_ALLOCATION
#define configSUPPORT_DYNAMIC_ALLOCATION 1
#endif
#define configUSE_MALLOC_FAILED_HOOK 0
#define INCLUDE_xTaskGetCurrentTaskHandle 1
#define INCLUDE_xTaskGetSchedulerState 1
#define INCLUDE_vTaskDelete 1
#endif
