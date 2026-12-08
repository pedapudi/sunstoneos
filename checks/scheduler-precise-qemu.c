#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include "sunstone_deadline.h"
#include <stdbool.h>
#include <stdint.h>

/* Precise deadlines on the partitioned scheduler with local timers (docs/designs/scheduler-partitioned.md, "One-shot
 * local timers replace periodic scheduler ticks"). A task on CPUs 1-7 that waits with sunstone_deadline_wait_until
 * (runtime/deadline.c) puts its deadline in its own CPU's heap, keyed by the counter value
 * (kernel/scheduler/freertos.c, ss_kernel_notify_take_until), and that CPU's timer ends the wait. One actor task per
 * case runs it on its CPU; the controller on CPU7 commands each actor and checks the result:
 *   own-cpu       CPU2's wait expires on CPU2 at its key, and CPU0 takes no interrupt for it: no SGI and no CNTV.
 *                 From the expiry until sunstone_deadline_wait_until returns, the task takes no API mask and enters
 *                 no critical section, so the end of the wait takes no lock that another CPU holds.
 *   event-cancel  a notification ends CPU3's wait early; the owner cancels the deadline, so CPU3's heap is empty, its
 *                 timer is stopped, and no expiry or timer interrupt follows at the old deadline.
 *   past          a deadline already passed readies CPU4's task at once.
 *   power         after CPU1's wait expires and its task waits with no deadline, CPU1's heap is empty, its timer is
 *                 stopped, and it takes no timer interrupt for 20 ms.
 *   migrate       a task that may run on CPU5 or CPU6 waits on CPU5 and is moved to CPU6 while it waits, as an idle
 *                 pull moves one: the deadline moves to CPU6's heap and expires there.
 *   repin         a task pinned to CPU6 is re-pinned to CPU2 while it waits; its deadline expires on CPU2.
 *   repin-cpu0    a task waiting on CPU4 is re-pinned to CPU0, whose periodic tick serves its heap: it expires there,
 *                 at the first tick at or after its key.
 *   cpu0-repin    a task waiting on CPU0 uses CPU0's published slot and CNTV; re-pinned to CPU3 while it waits, it is
 *                 still woken by CPU0's deadline interrupt, on CPU3.
 *   expiry-finish CPU2's keyed wait times out and the expiry finishes it: the kernel returns 2 (expired) with no count,
 *                 and the task takes no API mask between that expiry and its return. Every mask the kernel takes
 *                 goes through uxPortSetInterruptMask, and every critical section the runtime enters through
 *                 vTaskEnterCritical; this image wraps both (cmake/smp.cmake) to count those the counted task takes
 *                 on its CPU.
 *   expiry-won    CPU2's expiry waits, before it takes the notification gate, until CPU7 has notified the task, as a
 *                 remote notification can land between the owner's drain of its hints and its expiry. The notification
 *                 has won the wait, so the wait returns 1 (notified) with the count taken, and nothing is left for the
 *                 next take.
 *   expiry-race   CPU7 notifies CPU3's keyed wait at 41 points around its key. Each wait has exactly one outcome:
 *                 notified with the count taken, or expired with the count left for the next take. Both outcomes occur.
 * Each wait must end, at or after its deadline; a deadline that no CPU serves leaves its actor waiting, and the
 * controller fails after 2000 of its ticks. The lateness of each wait is printed, not judged: on QEMU's single TCG
 * thread a CPU's interrupt waits for that CPU's turn. Prints "PASS precise deadlines:" when every case holds. */
extern int ss_kernel_notify_take_until(UBaseType_t index, uint64_t until, uint32_t *value);
extern UBaseType_t __real_uxPortSetInterruptMask(void);
extern void __real_vTaskEnterCritical(void);
extern void *volatile pxCurrentTCBs[];
extern unsigned ss_kernel_test_deadlines(unsigned cpu);
extern uint64_t ss_kernel_test_timer_armed(unsigned cpu);
extern bool ss_kernel_test_move(TaskHandle_t task, unsigned cpu);
extern uint32_t qemu_smp_timer_irqs[configNUMBER_OF_CORES], qemu_smp_deadline_irqs, qemu_smp_sgi_irqs[configNUMBER_OF_CORES];

#define ACTORS 7
enum command { WAIT = 1, PAST, TAKE };
struct actor {
    TaskHandle_t task;
    volatile unsigned command, done;
    volatile uint64_t until, woke_us, past_key, past_ticks;
    volatile int result;
    volatile unsigned cpu;
    /* The kernel's expiries of this task's waits: the CPU and key of the last, and their count. */
    volatile unsigned expired, expired_cpu;
    volatile uint64_t expired_key;
    /* TAKE: the kernel's keyed wait to `until` as a counter key, its outcome, the count it took, the count left after
     * it, and the API masks the task took between the expiry and the return (UINT32_MAX when no expiry counted). */
    volatile int outcome;
    volatile unsigned taking, raced, notify_in_expiry;
    volatile uint32_t value, left, resume_masks;
};
static struct actor actors[ACTORS];
static StaticTask_t actor_state[ACTORS], control_state;
static StackType_t actor_stack[ACTORS][1024], control_stack[2048];

/* The task whose API masks are counted on each CPU, from its wait's expiry until it returns, and the count. */
static void *volatile counted[configNUMBER_OF_CORES];
static volatile uint32_t counted_masks[configNUMBER_OF_CORES];
UBaseType_t __wrap_uxPortSetInterruptMask(void)
{
    const unsigned cpu = portGET_CORE_ID();
    if (counted[cpu] && pxCurrentTCBs[cpu * portCURRENT_TCB_STRIDE] == counted[cpu]) ++counted_masks[cpu];
    return __real_uxPortSetInterruptMask();
}
void __wrap_vTaskEnterCritical(void)
{
    const unsigned cpu = portGET_CORE_ID();
    if (counted[cpu] && pxCurrentTCBs[cpu * portCURRENT_TCB_STRIDE] == counted[cpu]) ++counted_masks[cpu];
    __real_vTaskEnterCritical();
}
/* The masks and critical sections the counted task took since its last expiry, UINT32_MAX when no expiry counted. */
static uint32_t resume_masks(struct actor *a, unsigned expired)
{
    const unsigned cpu = portGET_CORE_ID();
    const uint32_t masks = a->expired != expired && counted[cpu] == a->task ? counted_masks[cpu] : UINT32_MAX;
    counted[cpu] = NULL;
    return masks;
}
static uint64_t counter(void) { uint64_t n; __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(n) :: "memory"); return n; }
static void fail(const char *what, uint64_t value)
{
    platform_puts("FAIL precise "); platform_puts(what); platform_puts(" "); platform_hex(value); platform_puts("\n");
    platform_exit(1);
}
#define REQUIRE(condition, what, value) do { if (!(condition)) fail(what, (uint64_t)(value)); } while (0)

void ss_kernel_test_expired(unsigned cpu, void *task, uint64_t key)
{
    for (unsigned i = 0; i < ACTORS; ++i)
        if (actors[i].task == task) {
            if (actors[i].command == TAKE || actors[i].command == WAIT) { counted_masks[cpu] = 0; counted[cpu] = task; }
            /* expiry-won: hold the expiry, before its gate, until CPU7 has notified (or about 20 ms have passed). */
            if (actors[i].notify_in_expiry == 1) {
                __atomic_store_n(&actors[i].notify_in_expiry, 2, __ATOMIC_RELEASE);
                for (const uint64_t limit = counter() + 1250000;
                     __atomic_load_n(&actors[i].notify_in_expiry, __ATOMIC_ACQUIRE) != 3 && counter() < limit;) {}
            }
            actors[i].expired_cpu = cpu;
            actors[i].expired_key = key;
            __atomic_fetch_add(&actors[i].expired, 1, __ATOMIC_RELEASE);
        }
}

static void actor(void *argument)
{
    struct actor *a = &actors[(uintptr_t)argument];
    REQUIRE(sunstone_deadline_register(), "register", (uintptr_t)argument);
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (a->command == WAIT) {
            const unsigned expired = a->expired;
            a->result = sunstone_deadline_wait_until(a->until);
            a->resume_masks = resume_masks(a, expired);
            a->woke_us = sunstone_deadline_now_us();
        } else if (a->command == PAST) {
            uint32_t value = 1;
            const uint64_t key = counter() - 1, start = counter();
            REQUIRE(ss_kernel_notify_take_until(0, key, &value) == 2 && value == 0, "past-take", value);
            a->past_ticks = counter() - start;
            a->past_key = key;
            /* The runtime's own check returns at once for a deadline that has passed. */
            a->result = sunstone_deadline_wait_until(sunstone_deadline_now_us());
        } else if (a->command == TAKE) {
            uint32_t value = UINT32_MAX;
            const unsigned expired = a->expired;
            /* The command's own notification is taken: a notification from here on is the race's. */
            __atomic_store_n(&a->taking, 1, __ATOMIC_RELEASE);
            a->outcome = ss_kernel_notify_take_until(0, a->until, &value);
            a->resume_masks = resume_masks(a, expired);
            a->value = value;
            /* In the race, the count left is read once the controller has notified. */
            while (a->raced == 1) vTaskDelay(1);
            a->left = ulTaskNotifyTake(pdTRUE, 0);
        }
        a->cpu = portGET_CORE_ID();
        a->command = 0;
        __atomic_store_n(&a->done, 1, __ATOMIC_RELEASE);
    }
}
/* Wait in ticks of the controller's own core (CPU7) until the actor reports. */
static void wait_done(struct actor *a, const char *what)
{
    for (unsigned turn = 0; !__atomic_load_n(&a->done, __ATOMIC_ACQUIRE); ++turn) {
        REQUIRE(turn < 2000, what, turn);
        vTaskDelay(1);
    }
    a->done = 0;
}
static void start(struct actor *a, enum command command, uint64_t until)
{
    a->until = until;
    a->command = command;
    a->done = 0;
    xTaskNotifyGive(a->task);
}
static void sleep_until_us(uint64_t until)
{
    while (sunstone_deadline_now_us() < until) vTaskDelay(1);
}
/* A wait that expired: its result, never early, its CPU, and the kernel expiry on that CPU at the wait's key. */
static uint64_t expired_on(struct actor *a, unsigned cpu, unsigned expiries, const char *what)
{
    REQUIRE(a->result == SUNSTONE_DEADLINE_EXPIRED, what, a->result);
    REQUIRE(a->woke_us >= a->until, what, a->until - a->woke_us);
    REQUIRE(a->cpu == cpu, what, a->cpu);
    REQUIRE(a->expired == expiries, what, a->expired);
    REQUIRE(a->expired_cpu == cpu, what, a->expired_cpu);
    REQUIRE(a->expired_key == sunstone_deadline_counter(a->until), what, a->expired_key);
    return a->woke_us - a->until;
}
static void quiet_timer(unsigned cpu, const char *what)
{
    REQUIRE(ss_kernel_test_deadlines(cpu) == 0, what, ss_kernel_test_deadlines(cpu));
    REQUIRE(ss_kernel_test_timer_armed(cpu) == UINT64_MAX, what, ss_kernel_test_timer_armed(cpu));
}
static void number(const char *name, uint64_t value) { platform_puts(name); platform_hex(value); }

static void control(void *unused)
{
    (void)unused;
    uint64_t late[8] = {0};
    /* own-cpu */
    struct actor *a = &actors[2];
    uint32_t sgis = __atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_ACQUIRE), cntv = qemu_smp_deadline_irqs;
    start(a, WAIT, sunstone_deadline_now_us() + 3000);
    wait_done(a, "own-cpu-done");
    late[0] = expired_on(a, 2, 1, "own-cpu");
    REQUIRE(a->resume_masks == 0, "own-cpu-resume", a->resume_masks);
    REQUIRE(__atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_ACQUIRE) == sgis, "own-cpu-cpu0-sgi", qemu_smp_sgi_irqs[0] - sgis);
    REQUIRE(qemu_smp_deadline_irqs == cntv, "own-cpu-cntv", qemu_smp_deadline_irqs - cntv);

    /* event-cancel */
    a = &actors[3];
    start(a, WAIT, sunstone_deadline_now_us() + 50000);
    vTaskDelay(5);
    REQUIRE(ss_kernel_test_deadlines(3) == 1, "event-cancel-armed", ss_kernel_test_deadlines(3));
    xTaskNotifyGive(a->task);
    wait_done(a, "event-cancel-done");
    REQUIRE(a->result == SUNSTONE_DEADLINE_NOTIFIED && a->woke_us < a->until && a->cpu == 3, "event-cancel", a->result);
    vTaskDelay(2);
    quiet_timer(3, "event-cancel-heap");
    uint32_t ticks = __atomic_load_n(&qemu_smp_timer_irqs[3], __ATOMIC_ACQUIRE);
    sleep_until_us(a->until + 5000);
    REQUIRE(a->expired == 0, "event-cancel-expired", a->expired);
    REQUIRE(__atomic_load_n(&qemu_smp_timer_irqs[3], __ATOMIC_ACQUIRE) == ticks, "event-cancel-timer",
            qemu_smp_timer_irqs[3] - ticks);

    /* past */
    a = &actors[4];
    start(a, PAST, 0);
    wait_done(a, "past-done");
    REQUIRE(a->result == SUNSTONE_DEADLINE_EXPIRED && a->cpu == 4, "past", a->result);
    REQUIRE(a->expired == 1 && a->expired_cpu == 4 && a->expired_key == a->past_key, "past-expiry", a->expired_key);

    /* power */
    a = &actors[1];
    ticks = __atomic_load_n(&qemu_smp_timer_irqs[1], __ATOMIC_ACQUIRE);
    start(a, WAIT, sunstone_deadline_now_us() + 2000);
    wait_done(a, "power-done");
    late[1] = expired_on(a, 1, 1, "power");
    REQUIRE(__atomic_load_n(&qemu_smp_timer_irqs[1], __ATOMIC_ACQUIRE) != ticks, "power-fired", 0);
    vTaskDelay(2);
    quiet_timer(1, "power-heap");
    ticks = __atomic_load_n(&qemu_smp_timer_irqs[1], __ATOMIC_ACQUIRE);
    vTaskDelay(20);
    REQUIRE(__atomic_load_n(&qemu_smp_timer_irqs[1], __ATOMIC_ACQUIRE) == ticks, "power-quiet", qemu_smp_timer_irqs[1] - ticks);
    quiet_timer(1, "power-heap-after");

    /* migrate: CPU5 to CPU6 */
    a = &actors[5];
    vTaskCoreAffinitySet(a->task, (1U << 5) | (1U << 6));
    vTaskDelay(2);
    start(a, WAIT, sunstone_deadline_now_us() + 20000);
    vTaskDelay(3);
    REQUIRE(ss_kernel_test_deadlines(5) == 1, "migrate-armed", ss_kernel_test_deadlines(5));
    REQUIRE(ss_kernel_test_move(a->task, 6), "migrate-move", 0);
    vTaskDelay(3);
    REQUIRE(ss_kernel_test_deadlines(5) == 0 && ss_kernel_test_deadlines(6) == 1, "migrate-heaps", ss_kernel_test_deadlines(6));
    quiet_timer(5, "migrate-old-cpu");
    wait_done(a, "migrate-done");
    late[2] = expired_on(a, 6, 1, "migrate");

    /* repin: CPU6 to CPU2 */
    a = &actors[6];
    start(a, WAIT, sunstone_deadline_now_us() + 20000);
    vTaskDelay(3);
    REQUIRE(ss_kernel_test_deadlines(6) == 1, "repin-armed", ss_kernel_test_deadlines(6));
    vTaskCoreAffinitySet(a->task, 1U << 2);
    vTaskDelay(3);
    REQUIRE(ss_kernel_test_deadlines(6) == 0 && ss_kernel_test_deadlines(2) == 1, "repin-heaps", ss_kernel_test_deadlines(2));
    wait_done(a, "repin-done");
    late[3] = expired_on(a, 2, 1, "repin");

    /* repin-cpu0: CPU4 to CPU0 */
    a = &actors[4];
    start(a, WAIT, sunstone_deadline_now_us() + 20000);
    vTaskDelay(3);
    REQUIRE(ss_kernel_test_deadlines(4) == 1, "repin-cpu0-armed", ss_kernel_test_deadlines(4));
    vTaskCoreAffinitySet(a->task, 1U << 0);
    wait_done(a, "repin-cpu0-done");
    late[4] = expired_on(a, 0, 2, "repin-cpu0");

    /* cpu0-repin: CPU0 to CPU3 */
    a = &actors[0];
    cntv = qemu_smp_deadline_irqs;
    start(a, WAIT, sunstone_deadline_now_us() + 20000);
    vTaskDelay(3);
    REQUIRE(ss_kernel_test_deadlines(0) == 0, "cpu0-repin-slot", ss_kernel_test_deadlines(0));
    vTaskCoreAffinitySet(a->task, 1U << 3);
    wait_done(a, "cpu0-repin-done");
    REQUIRE(a->result == SUNSTONE_DEADLINE_EXPIRED && a->woke_us >= a->until && a->cpu == 3 && a->expired == 0,
            "cpu0-repin", a->result);
    REQUIRE(qemu_smp_deadline_irqs != cntv, "cpu0-repin-cntv", 0);
    late[5] = a->woke_us - a->until;

    /* expiry-finish: a wait of about 1 ms on CPU2 */
    a = &actors[2];
    start(a, TAKE, counter() + 62500);
    wait_done(a, "expiry-finish-done");
    REQUIRE(a->outcome == 2 && a->value == 0 && a->left == 0 && a->cpu == 2, "expiry-finish-outcome", a->outcome);
    REQUIRE(a->expired_cpu == 2 && a->expired_key == a->until, "expiry-finish-expiry", a->expired_key);
    REQUIRE(a->resume_masks == 0, "expiry-finish", a->resume_masks);

    /* expiry-won */
    a->notify_in_expiry = 1;
    start(a, TAKE, counter() + 62500);
    for (const uint64_t limit = counter() + 6250000; __atomic_load_n(&a->notify_in_expiry, __ATOMIC_ACQUIRE) != 2;)
        REQUIRE(counter() < limit, "expiry-won-held", a->notify_in_expiry);
    xTaskNotifyGive(a->task);
    __atomic_store_n(&a->notify_in_expiry, 3, __ATOMIC_RELEASE);
    wait_done(a, "expiry-won-done");
    a->notify_in_expiry = 0;
    REQUIRE(a->expired_cpu == 2, "expiry-won-expiry", a->expired_cpu);
    REQUIRE(a->outcome == 1 && a->value == 1 && a->left == 0, "expiry-won",
            (uint64_t)a->outcome << 48 | (uint64_t)a->value << 32 | a->left);

    /* expiry-race: CPU7 notifies CPU3's wait from 2.5 ms before its key to 2.5 ms after it, every 125 us */
    a = &actors[3];
    unsigned outcomes[3] = {0};
    for (int step = -20; step <= 20; ++step) {
        const uint64_t key = counter() + 312500;
        a->taking = 0;
        a->raced = 1;
        start(a, TAKE, key);
        const uint64_t at = key + (uint64_t)((int64_t)step * 7812);
        while (!__atomic_load_n(&a->taking, __ATOMIC_ACQUIRE)) {}
        while (counter() < at) {}
        xTaskNotifyGive(a->task);
        __atomic_store_n(&a->raced, 2, __ATOMIC_RELEASE);
        wait_done(a, "expiry-race-done");
        REQUIRE(a->outcome == 1 || a->outcome == 2, "expiry-race-outcome", a->outcome);
        /* One notification, one outcome: taken by a notified wait, left by an expired one. */
        REQUIRE(a->outcome == 1 ? a->value == 1 && a->left == 0 : a->value == 0 && a->left == 1, "expiry-race",
                (uint64_t)a->value << 32 | a->left);
        ++outcomes[a->outcome];
    }
    REQUIRE(outcomes[1] && outcomes[2], "expiry-race-both", (uint64_t)outcomes[1] << 32 | outcomes[2]);

    platform_puts("precise lateness us:");
    number(" own-cpu=", late[0]); number(" power=", late[1]); number(" migrate=", late[2]);
    number(" repin=", late[3]); number(" repin-cpu0=", late[4]); number(" cpu0-repin=", late[5]);
    number("\nexpiry-race notified=", outcomes[1]); number(" expired=", outcomes[2]);
    platform_puts("\nPASS precise deadlines: own-CPU expiry with no CPU0 interrupt and no lock on its end, event cancel on the owner, past "
                  "deadline, empty heap stops the timer, migration, re-pin, re-pin to CPU0, CPU0 wait re-pinned, "
                  "expiry-finished timeout with no mask, a notification that wins at expiry, one outcome per raced wait\n");
    platform_exit(0);
}
void vApplicationStackOverflowHook(TaskHandle_t task, char *name)
{
    (void)task; platform_panic(name, 0);
}
void kernel_main(void)
{
    platform_init();
    for (unsigned id = 0; id < ACTORS; ++id) {
        actors[id].task = xTaskCreateStaticAffinitySet(actor, "actor", 1024, (void *)(uintptr_t)id, 3,
                                                       actor_stack[id], &actor_state[id], 1U << id);
        configASSERT(actors[id].task);
    }
    configASSERT(xTaskCreateStaticAffinitySet(control, "control", 2048, NULL, 5, control_stack, &control_state, 1U << 7));
    vTaskStartScheduler();
    platform_panic("scheduler returned", 0);
}
