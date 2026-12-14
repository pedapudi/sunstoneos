#ifndef SUNSTONE_FREERTOS_CONFIG_H
#define SUNSTONE_FREERTOS_CONFIG_H

#include "sunstone_task_priorities.h"

#ifndef __ASSEMBLER__
#ifdef __cplusplus
extern "C" {
#define _Noreturn [[noreturn]]
#endif
#ifdef SUNSTONE_GPU_TIMING
void gpu_queue_timing_block_receive(void *queue);
#define traceBLOCKING_ON_QUEUE_RECEIVE(queue) gpu_queue_timing_block_receive((void *)(queue))
#endif
void platform_tick_setup(void);
void platform_tick_ack(void);
_Noreturn void platform_panic(const char *file, unsigned line);
#ifdef __cplusplus
#undef _Noreturn
}
#endif
#endif

#ifdef SUNSTONE_NEWLIB
#define configUSE_NEWLIB_REENTRANT 1
#define INCLUDE_xTaskGetSchedulerState 1
#define INCLUDE_xTaskGetCurrentTaskHandle 1
#if defined(SUNSTONE_A733_OS) && defined(SUNSTONE_STACK_CALLBACK_METADATA) && !defined(__ASSEMBLER__)
#include "sunstone_stack_callbacks.h"
#define configINIT_TLS_BLOCK(block, stack_top) do { \
    _REENT_INIT_PTR(&(block)); \
    SS_STACK_TARGET(newlib.reent.cleanup, 0); \
} while (0)
#endif
#endif

#define configUSE_PREEMPTION 1
/* CPUs 1-7 arm their own one-shot timers once the platform publishes the
 * counter time base (kernel/scheduler/freertos.c, ss_kernel_timebase). */
#if defined(SUNSTONE_LOCAL_TIMERS) && defined(__aarch64__) && !defined(configSS_LOCAL_TIMERS)
#define configSS_LOCAL_TIMERS 1
#endif
#if defined(SUNSTONE_LATENCY) && !defined(__ASSEMBLER__)
#include "sunstone_latency.h"
#define tracePOST_MOVED_TASK_TO_READY_STATE(task) ss_latency_task_ready(task)
#define traceCURRENT_TCB_SET(core, task, idle) ss_latency_current_set((core), (task), (idle))
#define INCLUDE_xTaskGetIdleTaskHandle 1
#ifndef INCLUDE_xTaskGetCurrentTaskHandle
#define INCLUDE_xTaskGetCurrentTaskHandle 1
#endif
#endif
#define configUSE_IDLE_HOOK 0
#define configUSE_TICK_HOOK 0
#define configUSE_TIME_SLICING 1
#define configCPU_CLOCK_HZ 1000000000UL
#define configTICK_RATE_HZ 1000
#define configMAX_PRIORITIES SS_TASK_PRIORITY_COUNT
#define configMINIMAL_STACK_SIZE 512
#define configMAX_TASK_NAME_LEN 16
#define configUSE_16_BIT_TICKS 0
#define configIDLE_SHOULD_YIELD 1
#define configSUPPORT_STATIC_ALLOCATION 1
#ifdef SUNSTONE_A733_OS
/* The native OS creates tasks as an ordinary FreeRTOS system does: xTaskCreate takes the TCB from the
 * ledger-backed heap (apps/os/shared-heap.c) and the stack from the guarded stack allocator, above an
 * unmapped guard page (pvPortMallocStack, apps/os/large.c). Memory bounds the task count. */
#define configSUPPORT_DYNAMIC_ALLOCATION 1
#define configSTACK_ALLOCATION_FROM_SEPARATE_HEAP 1
#define configKERNEL_PROVIDED_STATIC_MEMORY 0
#else
#define configSUPPORT_DYNAMIC_ALLOCATION 0
#define configKERNEL_PROVIDED_STATIC_MEMORY 1
#endif
#define configUSE_MUTEXES 1
#define configUSE_RECURSIVE_MUTEXES 0
#define configUSE_COUNTING_SEMAPHORES 1
#define configUSE_TIMERS 0
#define configUSE_TASK_NOTIFICATIONS 1
#define configTASK_NOTIFICATION_ARRAY_ENTRIES 3
/* One task-local pointer: the task's deadline-owner slot (SUNSTONE_DEADLINE_TLS, include/sunstone_deadline.h). Nothing
 * else in the tree or the kernel patches uses the task-local pointers. */
#define configNUM_THREAD_LOCAL_STORAGE_POINTERS 1
#define configCHECK_FOR_STACK_OVERFLOW 2
#define configUSE_TASK_FPU_SUPPORT 2
#ifdef SUNSTONE_SECURE_MONITOR
// GICv3 exposes 16 nonsecure priorities when the secure view implements 32.
#define configUNIQUE_INTERRUPT_PRIORITIES 16
#define configMAX_API_CALL_INTERRUPT_PRIORITY 11ULL
#else
#define configUNIQUE_INTERRUPT_PRIORITIES 32
#define configMAX_API_CALL_INTERRUPT_PRIORITY 19ULL
#endif
#define configSETUP_TICK_INTERRUPT() platform_tick_setup()
#define configCLEAR_TICK_INTERRUPT() platform_tick_ack()
#define configASSERT(condition) do { if (!(condition)) platform_panic(__FILE__, __LINE__); } while (0)
#define INCLUDE_vTaskDelay 1
#define INCLUDE_vTaskSuspend 1

/* Measurement: the kernel's list integrity values, checked on every list operation (needs -DSUNSTONE_LIST_CHECK=1). */
#ifdef SUNSTONE_LIST_CHECK
#define configUSE_LIST_DATA_INTEGRITY_CHECK_BYTES 1
#endif
#endif
