#ifndef SUNSTONE_BOARD_FREERTOS_CONFIG_H
#define SUNSTONE_BOARD_FREERTOS_CONFIG_H
/* The OS image's kernel configuration: the cached eight-core platform's, the three task and mutex queries the OS
 * uses, then the network stack's additions. */
#include "../../../platform/a733-smp-cached/FreeRTOSConfig.h"
#define INCLUDE_xTaskGetSchedulerState 1
#define INCLUDE_xTaskGetCurrentTaskHandle 1
#define INCLUDE_xSemaphoreGetMutexHolder 1
#include "../../../network/include/FreeRTOSConfig.h"
#endif
