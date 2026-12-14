/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "FreeRTOS.h"
#include "platform.h"
#include "task.h"
#include <stdatomic.h>
#include <string.h>

/* A model without the OS's growing storage admits as many tasks as its slots hold: the count it declares rounded up
 * to a power of two. The workers, the control task and one idle task per core fill 256 slots exactly, above the old
 * 128-entry ceiling, so one more task is refused. */
enum { WORKERS = 256 - 1 - configNUMBER_OF_CORES };
static StaticTask_t workers[WORKERS], control_state, extra_state;
static StackType_t stacks[WORKERS][configMINIMAL_STACK_SIZE];
static StackType_t control_stack[2048], extra_stack[configMINIMAL_STACK_SIZE];
static TaskHandle_t handles[WORKERS];
static _Atomic unsigned started, finished;
static unsigned rejected_allocations, accepted_allocations;
extern int ss_kernel_admit_owner_tasks(unsigned count);
extern unsigned char __model_free_ram[], __model_ram_end[];

void *os_scheduler_owner_memory(uint64_t bytes, uint64_t align)
{
    const uintptr_t base = (uintptr_t)__model_free_ram;
    configASSERT(align && !(base & (align-1)));
    if (bytes > (uintptr_t)__model_ram_end - base) {
        ++rejected_allocations;
        return NULL;
    }
    configASSERT(!accepted_allocations++);
    return memset((void *)base, 0, (size_t)bytes);
}

static void worker(void *unused)
{
    (void)unused;
    atomic_fetch_add_explicit(&started, 1, memory_order_release);
    configASSERT(ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(4000)) == 1);
    atomic_fetch_add_explicit(&finished, 1, memory_order_release);
    vTaskSuspend(NULL);
    platform_panic("retired worker resumed", 0);
}

static void await_count(const _Atomic unsigned *counter, unsigned want)
{
    const TickType_t before = xTaskGetTickCount();
    while (atomic_load_explicit(counter, memory_order_acquire) < want) {
        configASSERT(xTaskGetTickCount() - before < pdMS_TO_TICKS(2000));
        vTaskDelay(1);
    }
}

static TaskHandle_t create_worker(StaticTask_t *task, StackType_t *stack)
{
    return xTaskCreateStaticAffinitySet(worker, "worker", configMINIMAL_STACK_SIZE, NULL,
                                       3, stack, task, 1u << 1);
}

static void control(void *unused)
{
    (void)unused;
    await_count(&started, WORKERS);
    vTaskCoreAffinitySet(handles[WORKERS-1], 1u << 3);
    configASSERT(vTaskCoreAffinityGet(handles[WORKERS-1]) == 1u << 3);
    taskENTER_CRITICAL();
    for (unsigned i = 0; i < WORKERS; ++i) configASSERT(xTaskNotifyGive(handles[i]) == pdPASS);
    taskEXIT_CRITICAL();
    await_count(&finished, WORKERS);
    configASSERT(!create_worker(&extra_state, extra_stack));
    vTaskDelete(handles[0]);
    TaskHandle_t replacement = create_worker(&workers[0], stacks[0]);
    configASSERT(replacement && !create_worker(&extra_state, extra_stack));
    await_count(&started, WORKERS+1);
    configASSERT(xTaskNotifyGive(replacement) == pdPASS);
    await_count(&finished, WORKERS+1);
    platform_puts("PASS task admission: 247 workers, overflow refusal, routed wake, migration and descriptor reuse\n");
    platform_exit(0);
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    platform_panic(name, 0);
}

void kernel_main(void)
{
    platform_init();
    const unsigned count = WORKERS + 1 + configNUMBER_OF_CORES;
    configASSERT(!ss_kernel_admit_owner_tasks(1u << 20) && rejected_allocations == 1);
    configASSERT(ss_kernel_admit_owner_tasks(count) && accepted_allocations == 1);
    for (unsigned i = 0; i < WORKERS; ++i) {
        handles[i] = create_worker(&workers[i], stacks[i]);
        configASSERT(handles[i]);
    }
    configASSERT(xTaskCreateStaticAffinitySet(control, "control", 2048, NULL, 5,
                                              control_stack, &control_state, 1u << 2));
    configASSERT(!create_worker(&extra_state, extra_stack));
    vTaskStartScheduler();
    platform_panic("scheduler returned", 0);
}
