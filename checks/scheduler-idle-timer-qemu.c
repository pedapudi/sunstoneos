#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include <stdbool.h>
#include <stdint.h>

/* Drive the CPU0 PPI30 while a task-side kernel hold defers owner work.
 * After releasing the hold, the tasks block and CPU0 selects idle with a
 * later deadline pending. Lose the timer's ENABLE bit after the ordinary
 * idle service pass, keeping the software compare unchanged. This fault
 * model tests the final idle invariant independently of how hardware and
 * the software shadow can diverge. It covers a future and an overdue key. */
extern void ssKernelObjectSuspend(void);
extern BaseType_t ssKernelObjectResume(void);
extern void __real_vPortClearInterruptMask(UBaseType_t mask);
extern int ss_kernel_notify_take_until(UBaseType_t index, uint64_t until);
extern bool ss_kernel_active_idle_entry(TaskFunction_t entry);
extern unsigned ss_kernel_test_deadlines(unsigned cpu);
extern uint64_t ss_kernel_test_timer_armed(unsigned cpu);
extern uint32_t qemu_smp_timer_irqs[configNUMBER_OF_CORES];

enum phase { START, FUTURE, DUE };
static enum phase phase;
static bool injected, early_finished, hold_finished, slept_future;
static unsigned expired;
static uint64_t early_key, idle_key;
static StaticTask_t early_tcb, idle_waiter_tcb, holder_tcb;
static StackType_t early_stack[1024], idle_waiter_stack[1024], holder_stack[1024];

static uint64_t counter(void)
{
    uint64_t count;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(count) :: "memory");
    return count;
}

static uint64_t ticks_per_ms(void)
{
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return frequency / 1000;
}

static uint64_t timer_control(void)
{
    uint64_t control;
    __asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(control) :: "memory");
    return control;
}

static uint64_t timer_compare(void)
{
    uint64_t compare;
    __asm__ volatile("mrs %0, cntp_cval_el0" : "=r"(compare) :: "memory");
    return compare;
}

static void require(bool condition, const char *what)
{
    if (condition) return;
    platform_puts("FAIL idle timer: ");
    platform_puts(what);
    platform_puts("\n");
    platform_exit(1);
}

void __wrap_vPortClearInterruptMask(UBaseType_t mask)
{
    /* Active idle restores its API mask after the general service and
     * cleanup, before entering the protected wait. The last scheduled
     * task has blocked. Neither it nor another owner can change our key. */
    if (portGET_CORE_ID() == 0 && phase != START && hold_finished &&
        early_finished && !injected &&
        xTaskGetCurrentTaskHandle() == xTaskGetIdleTaskHandleForCore(0)) {
        require(ss_kernel_test_deadlines(0) == 1, "idle lost its heap entry");
        require(ss_kernel_test_timer_armed(0) == idle_key &&
                timer_compare() == idle_key && (timer_control() & 3) == 1,
                "ordinary selection did not arm the remaining wait");
        __asm__ volatile("msr cntp_ctl_el0, xzr\n isb" ::: "memory");
        injected = true;
        if (phase == DUE) {
            while (counter() < idle_key) __asm__ volatile("yield");
        }
    }
    __real_vPortClearInterruptMask(mask);
}

void ss_kernel_test_expired(unsigned cpu, void *task, uint64_t key)
{
    require(cpu == 0, "expiry moved to another CPU");
    require((expired == 0 && task == &early_tcb && key == early_key) ||
            (expired != 0 && task == &idle_waiter_tcb && key == idle_key),
            "wrong task or deadline expired");
    ++expired;
}

void vApplicationPassiveIdleHook(void)
{
    if (portGET_CORE_ID() != 0) return;
    if (phase != START && injected) {
        require(phase != DUE, "WFI reached with an overdue wait");
        require((timer_control() & 3) == 1 && timer_compare() == idle_key,
                "WFI reached with the published deadline unarmed");
        slept_future = true;
    }
    __asm__ volatile("dsb sy\n wfi" ::: "memory");
}

static void wait_early(void *unused)
{
    (void)unused;
    early_key = counter() + ticks_per_ms();
    require(ss_kernel_notify_take_until(0, early_key) == 2, "early wait did not expire");
    early_finished = true;
    vTaskSuspend(NULL);
    require(false, "early waiter resumed");
}

static void wait_at_idle(void *unused)
{
    (void)unused;
    phase = FUTURE;
    idle_key = counter() + 5 * ticks_per_ms();
    require(ss_kernel_notify_take_until(0, idle_key) == 2, "future wait did not expire");
    require(injected && slept_future, "future idle checkpoint was not exercised");
    phase = DUE;
    injected = false;
    idle_key = counter() + ticks_per_ms();
    require(ss_kernel_notify_take_until(0, idle_key) == 2, "overdue wait did not expire");
    require(injected && expired == 3, "overdue idle checkpoint was not exercised");
    platform_puts("PASS idle timer: deferred PPI30, armed future compare and serviced overdue wait\n");
    platform_exit(0);
}

static void hold_preemption(void *unused)
{
    (void)unused;
    require(ss_kernel_test_deadlines(0) == 2 && timer_compare() == early_key,
            "fixture did not publish both deadlines");
    ssKernelObjectSuspend();
    const uint64_t limit = early_key + ticks_per_ms();
    while (!__atomic_load_n(&qemu_smp_timer_irqs[0], __ATOMIC_RELAXED))
        require(counter() < limit, "PPI30 did not arrive during the hold");
    require(!early_finished && ss_kernel_test_deadlines(0) == 2 &&
            !(timer_control() & 1), "timer exit did not defer expiry");
    (void)ssKernelObjectResume();
    hold_finished = true;
    vTaskSuspend(NULL);
    require(false, "lock holder resumed");
}

BaseType_t npu_service_task_privileged(TaskFunction_t entry, void *argument)
{
    (void)argument;
    return entry == hold_preemption || ss_kernel_active_idle_entry(entry);
}

void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task;
    platform_panic(name, 0);
}

void kernel_main(void)
{
    platform_init();
    require(xTaskCreateStaticAffinitySet(wait_at_idle, "future", 1024, NULL, 4,
                idle_waiter_stack, &idle_waiter_tcb, 1) != NULL, "create future waiter");
    require(xTaskCreateStaticAffinitySet(wait_early, "early", 1024, NULL, 3,
                early_stack, &early_tcb, 1) != NULL, "create early waiter");
    require(xTaskCreateStaticAffinitySet(hold_preemption, "holder", 1024, NULL, 2,
                holder_stack, &holder_tcb, 1) != NULL, "create holder");
    vTaskStartScheduler();
    require(false, "scheduler returned");
}
