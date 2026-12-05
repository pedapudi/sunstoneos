#ifndef SS_CAUSE_HOST_FREERTOS_H
#define SS_CAUSE_HOST_FREERTOS_H
#ifdef SS_CAUSE_HOST_GENERIC_SGI
#define configNUMBER_OF_CORES 8
#define configUNIQUE_INTERRUPT_PRIORITIES 16
#else
#define SUNSTONE_SECURE_MONITOR 1
#include "../../platform/a733-smp-cached/FreeRTOSConfig.h"
#endif
#endif
