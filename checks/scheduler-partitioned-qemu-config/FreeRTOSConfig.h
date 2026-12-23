#ifndef SS_PARTITIONED_QEMU_CONFIG_H
#define SS_PARTITIONED_QEMU_CONFIG_H
#include "../../platform/qemu-smp/FreeRTOSConfig.h"
#ifdef SS_QEMU_DYNAMIC_LIFECYCLE
#undef configSUPPORT_DYNAMIC_ALLOCATION
#define configSUPPORT_DYNAMIC_ALLOCATION 1
#define configTOTAL_HEAP_SIZE (128U * 1024U)
#endif
#define configUSE_TRACE_FACILITY 1
#define INCLUDE_uxTaskPriorityGet 1
#define INCLUDE_vTaskPrioritySet 1
#define INCLUDE_eTaskGetState 1
#define INCLUDE_xTaskGetSchedulerState 1
#define INCLUDE_xTaskAbortDelay 1
#define configUSE_TASK_PREEMPTION_DISABLE 1
#ifdef SS_QEMU_IDLE_TIMER
/* The first counter tick wraps the low word. */
#define configINITIAL_TICK_COUNT UINT32_MAX
#define INCLUDE_xTaskGetIdleTaskHandle 1
#undef configUSE_PASSIVE_IDLE_HOOK
#define configUSE_PASSIVE_IDLE_HOOK 1
#endif
#if defined(SUNSTONE_LATENCY_MODEL) && defined(SUNSTONE_LATENCY_CAUSE)
/* Suspend an idle vCPU until its next timer or SGI. An idle loop on one
 * TCG thread would otherwise spend guest time between ping exchanges. */
#undef configUSE_PASSIVE_IDLE_HOOK
#define configUSE_PASSIVE_IDLE_HOOK 1
#ifndef __ASSEMBLER__
#include "a733_cpu_power.h"
#define vApplicationPassiveIdleHook a733_cpu_idle
#endif
#endif
/* Measurement: list integrity values on every list operation (-DSUNSTONE_LIST_CHECK=1). */
#ifdef SUNSTONE_LIST_CHECK
#define configUSE_LIST_DATA_INTEGRITY_CHECK_BYTES 1
#endif
/* The object-lock check runs a hook inside every successful queue send, within the queue's critical section. */
#if defined(SS_OBJECT_HOOK) && !defined(__ASSEMBLER__)
extern void ss_object_hook(void *queue);
#define traceQUEUE_SEND(pxQueue) ss_object_hook((void *)(pxQueue))
#endif
#endif
