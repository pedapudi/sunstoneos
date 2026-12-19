#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include <stdbool.h>
#include <stdint.h>

/* Time slicing on CPU0 when it keeps the periodic tick (the latency image, whose tick releases its wake worker). Two tasks
 * at priority 1 are pinned to CPU0 as the cap of include/os_space.h makes any application tasks that may run on a service
 * core: one never blocks, the other is made ready by a notification from the tick interrupt itself, as the latency fixture's
 * wake worker is. The ready task shares the core with a task that never blocks, so it runs when the slice of that task
 * ends, at the next tick: within one tick of the release, and in every one of the rounds. */
#define ROUNDS 50u
#define SLICES_ALLOWED 2u       /* the release is at a tick, the slice ends at the next tick; one more for the switch */
extern void __real_vApplicationIRQHandler(uint64_t interrupt);

static StaticTask_t spinner_tcb, waiter_tcb, driver_tcb;
static StackType_t spinner_stack[1024], waiter_stack[1024], driver_stack[1024];
static volatile uint32_t pending, rounds;
static volatile uint64_t released, worst;

static uint64_t counter(void)
{
    uint64_t count;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(count) :: "memory");
    return count;
}

static uint64_t ticks_per_slice(void)
{
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return frequency / configTICK_RATE_HZ;
}

static void require(bool condition, const char *what)
{
    if (condition) return;
    platform_puts("FAIL slice: ");
    platform_puts(what);
    platform_puts("\n");
    platform_exit(1);
}

/* CPU0's tick releases the waiter if its last release has been served, with the masks of the latency fixture's tick hook. */
void __wrap_vApplicationIRQHandler(uint64_t interrupt)
{
    if (interrupt == 30 && portGET_CORE_ID() == 0 && !__atomic_load_n(&pending, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&rounds, __ATOMIC_ACQUIRE) < ROUNDS && xTaskGetTickCount() > 5) {
        BaseType_t woken = pdFALSE;
        __asm__ volatile("msr daifclr, #2" ::: "memory");
        released = counter();
        __atomic_store_n(&pending, 1, __ATOMIC_RELEASE);
        vTaskNotifyGiveFromISR((TaskHandle_t)&waiter_tcb, &woken);
        portYIELD_FROM_ISR(woken);
        __asm__ volatile("msr daifset, #2" ::: "memory");
    }
    __real_vApplicationIRQHandler(interrupt);
}

static void spinner(void *unused)
{
    (void)unused;
    for (;;) __asm__ volatile("yield");
}

static void waiter(void *unused)
{
    (void)unused;
    for (;;) {
        require(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1, "waiter notification");
        const uint64_t late = counter() - released;
        if (late > worst) worst = late;
        __atomic_fetch_add(&rounds, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&pending, 0, __ATOMIC_RELEASE);
    }
}

static void driver(void *unused)
{
    (void)unused;
    while (__atomic_load_n(&rounds, __ATOMIC_ACQUIRE) < ROUNDS) {
        require(xTaskGetTickCount() < 40 * ROUNDS, "the waiter did not run after a release from the tick");
        vTaskDelay(1);
    }
    require(worst <= SLICES_ALLOWED * ticks_per_slice(), "the waiter ran later than two ticks after its release");
    platform_puts("PASS slice: a task released by the tick runs within two ticks beside an equal-priority task that never blocks\n");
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
    require(xTaskCreateStaticAffinitySet(spinner, "spinner", 1024, NULL, 1, spinner_stack, &spinner_tcb, 1) != NULL, "create spinner");
    require(xTaskCreateStaticAffinitySet(waiter, "waiter", 1024, NULL, 1, waiter_stack, &waiter_tcb, 1) != NULL, "create waiter");
    require(xTaskCreateStaticAffinitySet(driver, "driver", 1024, NULL, 4, driver_stack, &driver_tcb, 2) != NULL, "create driver");
    vTaskStartScheduler();
    require(false, "scheduler returned");
}
