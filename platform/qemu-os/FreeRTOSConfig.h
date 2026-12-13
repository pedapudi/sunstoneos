#ifndef SUNSTONE_QEMU_OS_CONFIG_H
#define SUNSTONE_QEMU_OS_CONFIG_H
/* Kernel configuration of the virtual eight-core OS board. It has the
 * A733 image's scheduler settings (platform/a733-smp-cached/FreeRTOSConfig.h):
 * eight cores, core affinity, default placement (OS services on core 0, application tasks on the first six cores) and an
 * idle task that waits in WFI. The interrupt controller is the QEMU virt GICv3. */
#include "../../include/FreeRTOSConfig.h"
#define configNUMBER_OF_CORES 8
#define configUSE_CORE_AFFINITY 1
#define configRUN_MULTIPLE_PRIORITIES 1
#define configUSE_PORT_OPTIMISED_TASK_SELECTION 0
#define configENABLE_MPU 0
#define configUSE_PASSIVE_IDLE_HOOK 1
#define configIDLE_AFFINITY 1
/* A reader only: checks/qemu-os/large-main.c reads the priority the kernel gave an application task on the service
 * core (include/os_space.h os_space_placed_priority). */
#define INCLUDE_uxTaskPriorityGet 1
/* IRQ entry saves the FP and SIMD registers: checks/qemu-os-boot.py builds
 * the QEMU OS images inside its own run, so checks/irq-general-regs.py does
 * not walk them (docs/driver-validation.md, rule 7). */
#define configSS_IRQ_SAVES_FP 1
#ifdef SUNSTONE_SMP_NEWLIB
#define configSET_TLS_BLOCK(block) ((void)0)
#define configINCLUDE_FREERTOS_TASK_C_ADDITIONS_H 1
#undef configUSE_RECURSIVE_MUTEXES
#define configUSE_RECURSIVE_MUTEXES 1
#endif
#include "../../include/a733_smp_placement.h"
/* The task-switch hook of the per-application address spaces (include/os_space.h). The tag of a task is a
 * pointer to the TTBR0 value of its space. */
#define configUSE_APPLICATION_TASK_TAG 1
#ifndef __ASSEMBLER__
#include "../../include/os_space.h"
#define traceTASK_SWITCHED_IN() os_space_switch_in((const void *)portCURRENT_TCB(portGET_CORE_ID())->pxTaskTag)
/* A task starts in the address space of the task that creates it (include/os_space.h). The application's main task
 * is tagged at admission, so every task the application creates, directly or through other tasks, runs in the
 * application's space and can use its heap and regions. OS services create their tasks from boot code or from
 * their own untagged tasks, so they stay in the kernel's table. */
#define traceTASK_CREATE(pxNewTask) os_space_inherit(portCURRENT_TCB(portGET_CORE_ID()), (pxNewTask))
/* A task created without an affinity: an OS service runs on the service core, an application's task on the A55 cluster. */
#define configTASK_DEFAULT_CORE_AFFINITY os_space_default_affinity(portCURRENT_TCB(portGET_CORE_ID()))
#endif
/* Publications use the band SGIs 1-3 (kernel/scheduler/bands.h). */
#define configSS_BAND_SGIS 1
#define configINTERRUPT_CONTROLLER_BASE_ADDRESS 0x080b0000UL
#define configINTERRUPT_CONTROLLER_CPU_INTERFACE_OFFSET 0
#define INCLUDE_vTaskDelete 1
#define INCLUDE_eTaskGetState 1
#define INCLUDE_xSemaphoreGetMutexHolder 1
#ifndef INCLUDE_xTaskGetSchedulerState
#define INCLUDE_xTaskGetSchedulerState 1
#endif
#ifndef INCLUDE_xTaskGetCurrentTaskHandle
#define INCLUDE_xTaskGetCurrentTaskHandle 1
#endif
#ifndef __ASSEMBLER__
#include "../../include/a733_cpu_power.h"
#define vApplicationPassiveIdleHook a733_cpu_idle
#endif
/* The board application's headers include the network stack's, which adds
 * its own requirements (apps/board/FreeRTOSConfig.h does the same). */
#include "../../network/include/FreeRTOSConfig.h"
#ifdef SS_SCHED_CLOCK_TEST_TIMERS
#undef configUSE_TIMERS
#define configUSE_TIMERS 1
#define configTIMER_TASK_PRIORITY 2
#define configTIMER_QUEUE_LENGTH 8
#define configTIMER_TASK_STACK_DEPTH 2048
#endif
#endif
