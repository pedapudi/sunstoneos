#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include "os_priority_order.h"
#include "bands.h"
#include <stdbool.h>
#include <stdint.h>

/* Lending (kernel/scheduler/freertos.c, ss_kernel_lend) on the linked kernel, two cores. An owner task at priority 2 and
 * a middle task at 3 share CPU0; the middle task computes without blocking while each case runs. A caller at 4 on CPU1
 * hands the owner a request of WORK_MS and waits for it.
 *  - Without a loan the middle task holds the owner off CPU0, and the request does not complete within three times its
 *    own work: the inversion the loan exists for.
 *  - With a loan the owner runs at 4 on CPU0, ahead of the middle task, and the request completes within its own work and
 *    one tick; when the loan ends the owner is back at 2.
 *  - A caller that gives up ends its loan: the owner falls back to 2 in the middle of the request, and the middle task
 *    holds it off again.
 *  - Two lenders, a task at 5 and the caller at 4: the owner runs at 5; when the task at 5 is deleted its loan ends and
 *    the owner runs at 4, and at 2 once the caller's loan ends too. */
#define WORK_MS 4u
#define TICK_SLACK 2u

static StaticTask_t owner_tcb, middle_tcb, driver_tcb, lender_tcb[2];
static StackType_t owner_stack[1024], middle_stack[1024], driver_stack[2048], lender_stack[2][1024];
static TaskHandle_t owner, middle, driver, lender[2];
static volatile uint32_t middle_on, requests, served, progress, work_ms;

static uint64_t counter(void)
{
    uint64_t count;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(count) :: "memory");
    return count;
}
static uint64_t counts_per_ms(void)
{
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return frequency / 1000u;
}
static void require(bool condition, const char *what)
{
    if (condition) return;
    platform_puts("FAIL lend: ");
    platform_puts(what);
    platform_puts("\n");
    platform_exit(1);
}
/* A loan or its end reaches the owner's core through a control publication, which an idle CPU0 takes at its next tick
 * at the latest; wait for the priority within two ticks. */
static void priority_becomes(TaskHandle_t task, UBaseType_t priority, const char *what)
{
    const uint64_t until = counter() + 2u * counts_per_ms();
    while (uxTaskPriorityGet(task) != priority) require(counter() < until, what);
}

static void owner_task(void *unused)
{
    (void)unused;
    for (;;) {
        while (__atomic_load_n(&served, __ATOMIC_ACQUIRE) == __atomic_load_n(&requests, __ATOMIC_ACQUIRE))
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const uint64_t end = counter() + work_ms * counts_per_ms();
        while (counter() < end) __atomic_fetch_add(&progress, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&served, 1, __ATOMIC_RELEASE);
        xTaskNotifyGive(driver);
    }
}
static void middle_task(void *unused)
{
    (void)unused;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        while (__atomic_load_n(&middle_on, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    }
}
static void lender_task(void *unused)
{
    (void)unused;
    ss_kernel_lend(owner);
    for (;;) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}
static void middle_start(void)
{
    __atomic_store_n(&middle_on, 1, __ATOMIC_RELEASE);
    xTaskNotifyGive(middle);
}
/* Wait for the owner, with every task on CPU0 out of the way. */
static void middle_stop(void)
{
    __atomic_store_n(&middle_on, 0, __ATOMIC_RELEASE);
    while (__atomic_load_n(&served, __ATOMIC_ACQUIRE) != __atomic_load_n(&requests, __ATOMIC_ACQUIRE))
        (void)ulTaskNotifyTake(pdTRUE, 1);
}
/* Hand the owner a request and wait for it up to `ticks`; the time it took in milliseconds, or UINT32_MAX. */
static uint32_t call(TickType_t ticks)
{
    const uint32_t want = __atomic_add_fetch(&requests, 1, __ATOMIC_RELEASE);
    const uint64_t begin = counter();
    const TickType_t start = xTaskGetTickCount();
    xTaskNotifyGive(owner);
    while (__atomic_load_n(&served, __ATOMIC_ACQUIRE) < want) {
        const TickType_t waited = xTaskGetTickCount() - start;
        if (waited >= ticks) return UINT32_MAX;
        (void)ulTaskNotifyTake(pdTRUE, ticks - waited);
    }
    return (uint32_t)((counter() - begin) / counts_per_ms());
}

extern uint32_t qemu_smp_sgis[configNUMBER_OF_CORES][SS_BANDS + 1];
static uint32_t owner_irqs(unsigned sgi)
{
    return __atomic_load_n(&qemu_smp_sgis[0][sgi], __ATOMIC_RELAXED);
}

static void driver_task(void *unused)
{
    (void)unused;
    work_ms = WORK_MS;
    vTaskDelay(2);
    /* No event for the blocked owner. Its priority changes need only SGI 0. */
    const uint32_t control = owner_irqs(0), low = owner_irqs(1), middle_band = owner_irqs(2);
    ss_kernel_lend(owner);
    priority_becomes(owner, 4, "raise the blocked owner");
    ss_kernel_lend_end();
    priority_becomes(owner, 2, "restore the blocked owner");
    vTaskDelay(1);
    require(owner_irqs(0) != control && owner_irqs(1) == low && owner_irqs(2) == middle_band,
            "priority repair sent a redundant band interrupt");

    /* No loan: the middle task holds the owner off. */
    middle_start();
    require(call(pdMS_TO_TICKS(3 * WORK_MS)) == UINT32_MAX, "the owner served the request ahead of the middle task without a loan");
    middle_stop();

    /* A loan for the call: the owner runs at the caller's priority and the request takes its own work. */
    middle_start();
    ss_kernel_lend(owner);
    priority_becomes(owner, 4, "the loan did not raise the owner to the caller's priority");
    const uint32_t took = call(pdMS_TO_TICKS(10 * WORK_MS));
    require(took != UINT32_MAX && took <= WORK_MS + TICK_SLACK, "the lent owner took longer than its own work");
    ss_kernel_lend_end();
    priority_becomes(owner, 2, "the loan's end did not return the owner to its base");
    middle_stop();

    /* The caller gives up: its loan ends, and the owner, in the middle of the request, is held off again. */
    work_ms = 10 * WORK_MS;
    middle_start();
    ss_kernel_lend(owner);
    priority_becomes(owner, 4, "the second loan did not raise the owner");
    require(call(pdMS_TO_TICKS(WORK_MS)) == UINT32_MAX, "the long request completed within the short wait");
    ss_kernel_lend_end();
    priority_becomes(owner, 2, "the loan of a caller that gave up did not end");
    vTaskDelay(1);  /* CPU0 switches to the middle task at the pass that lowered the owner */
    const uint32_t before = __atomic_load_n(&progress, __ATOMIC_RELAXED);
    vTaskDelay(pdMS_TO_TICKS(2 * WORK_MS));
    require(__atomic_load_n(&progress, __ATOMIC_RELAXED) == before, "the owner still ran ahead of the middle task");
    middle_stop();
    work_ms = WORK_MS;

    /* Two lenders, counted by level: 5 and 4, then 4, then the base. */
    lender[0] = xTaskCreateStaticAffinitySet(lender_task, "lender5", 1024, NULL, 5, lender_stack[0], &lender_tcb[0], 2);
    require(lender[0] != NULL, "create the first lender");
    priority_becomes(owner, 5, "the owner does not run at its highest lender's priority");
    ss_kernel_lend(owner);
    vTaskDelay(1);
    require(uxTaskPriorityGet(owner) == 5, "a lower loan lowered the owner");
    /* A deleted lender ends its loan. */
    vTaskDelete(lender[0]);
    priority_becomes(owner, 4, "the deleted lender's loan did not end");
    ss_kernel_lend_end();
    priority_becomes(owner, 2, "the last loan's end did not return the owner to its base");
    require(uxTaskPriorityGet(NULL) == 4 && uxTaskPriorityGet(middle) == 3, "a loan changed another task's priority");

    platform_puts("PASS lend: a caller's loan raises its owner above a middle task until the call ends, it gives up or it is deleted\n");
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
    owner = xTaskCreateStaticAffinitySet(owner_task, "owner", 1024, NULL, 2, owner_stack, &owner_tcb, 1);
    middle = xTaskCreateStaticAffinitySet(middle_task, "middle", 1024, NULL, 3, middle_stack, &middle_tcb, 1);
    driver = xTaskCreateStaticAffinitySet(driver_task, "driver", 2048, NULL, 4, driver_stack, &driver_tcb, 2);
    require(owner && middle && driver, "create the tasks");
    vTaskStartScheduler();
    require(false, "scheduler returned");
}
