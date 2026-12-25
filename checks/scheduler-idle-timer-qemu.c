#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include <stdbool.h>
#include <stdint.h>

/* Drive the unified one-shot local timer invariants on CPU0 (privileged active
 * idle) and CPU1 (unprivileged passive idle):
 *  1. CPU0 deferred PPI30 under a task hold, plus future and overdue active
 *     idle waits after losing CNTP_CTL_EL0.ENABLE with the shadow unchanged.
 *  2. Mandatory-frame path with a due deadline (mask-restoring SVC interrupted
 *     by PPI30 after the task blocked): must expire and switch directly in one
 *     exception without SGI 0 or selecting idle.
 *  3. Desynchronized hardware timer state (ENABLE cleared, IMASK set, wrong
 *     CVAL while the software shadow still matches) on secondary CPU1: must be
 *     repaired before returning to EL0 passive idle WFI. With a missed alarm,
 *     catch-up must service the expired wait without an interrupt on CPU0.
 *  4. Remote deadline migrated onto CPU1 while CPU1 is selecting idle: must
 *     arm CNTP on the adopting non-switching SGI exit and wake on time.
 *  5. CPU0 active idle servicing a remote wake whose SGI arrived during its own
 *     control drain (control_draining == true): the woken higher-priority task
 *     is ready in cpu->run.ready[p] with no pending SGI or timer, and active
 *     idle must yield rather than entering WFI until the next distant deadline.
 *  6. CPU0 active idle expiring a higher-priority deadline inside its own
 *     ssKernelService() pass with a later deadline still armed: must yield
 *     immediately rather than reprogramming CNTP to the later deadline and
 *     entering WFI. */
extern void ssKernelObjectSuspend(void);
extern BaseType_t ssKernelObjectResume(void);
extern UBaseType_t __real_uxPortSetInterruptMask(void);
extern void __real_vPortClearInterruptMask(UBaseType_t mask);
extern int ss_kernel_notify_take_until(UBaseType_t index, uint64_t until);
extern bool ss_kernel_active_idle_entry(TaskFunction_t entry);
extern unsigned ss_kernel_test_deadlines(unsigned cpu);
extern uint64_t ss_kernel_test_timer_armed(unsigned cpu);
extern bool ss_kernel_test_move(TaskHandle_t task, unsigned cpu);
extern uint32_t qemu_smp_timer_irqs[configNUMBER_OF_CORES];
extern uint32_t qemu_smp_sgi_irqs[configNUMBER_OF_CORES];

extern void npu_busy_peer(void);
extern void npu_lost_irq(void *);
extern void npu_timeout_check(TaskHandle_t, TaskHandle_t);
enum phase {
    START, FUTURE, DUE, MANDATORY_FRAME, CPU1_DESYNC, REMOTE_SELECT_IDLE,
    IDLE_CONTROL_WAKE, IDLE_SERVICE_EXPIRED, NPU_TIMEOUT
};
static volatile enum phase phase;
static bool injected, early_finished, hold_finished, slept_future;
static unsigned expired;
static TimeOut_t timeout;
static uint64_t early_key, idle_key;
static uint64_t mf_key;
static volatile uint32_t mf_armed, mf_triggered, mf_selected_idle;
static uint32_t mf_sgi_before, mf_timer_before;
static volatile uint64_t cpu1_key;
static volatile uint32_t cpu1_round, cpu1_corrupted, cpu1_woke;
static volatile uint64_t mig_key;
static volatile uint32_t mig_hook_armed, mig_selecting_idle, mig_moved, mig_woke;
static volatile uint64_t ctrl_far_key, exp_prime_key, exp_key, exp_far_key;
static volatile uint32_t ctrl_step, ctrl_woke, exp_primed, exp_injected, exp_woke;

static StaticTask_t early_tcb, idle_waiter_tcb, holder_tcb;
static StaticTask_t mf_worker_tcb, cpu1_waiter_tcb, cpu1_corruptor_tcb, mig_waiter_tcb;
static StaticTask_t idle_wake_tcb;
static StackType_t early_stack[1024], idle_waiter_stack[1024], holder_stack[1024];
static StackType_t mf_worker_stack[1024], cpu1_waiter_stack[1024];
static StackType_t cpu1_corruptor_stack[1024], mig_waiter_stack[1024];
static StackType_t idle_wake_stack[1024];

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

UBaseType_t __wrap_uxPortSetInterruptMask(void)
{
    const UBaseType_t previous = __real_uxPortSetInterruptMask();
    if (portGET_CORE_ID() == 0 && phase == IDLE_CONTROL_WAKE &&
        __atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) == 0 &&
        xTaskGetCurrentTaskHandle() == xTaskGetIdleTaskHandleForCore(0)) {
        /* Active idle just entered ssKernelService() and masked API IRQs.
         * Have CPU1 publish a control request for CPU0 now so ssKernelService()
         * enters ssKernelControlDrainSlow() on this pass. */
        __atomic_store_n(&ctrl_step, 1, __ATOMIC_RELEASE);
        const uint64_t limit = ctrl_far_key;
        while (__atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) < 2 && counter() < limit)
            __asm__ volatile("yield");
    } else if (portGET_CORE_ID() == 0 && phase == IDLE_SERVICE_EXPIRED &&
               __atomic_load_n(&exp_primed, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&exp_injected, __ATOMIC_ACQUIRE) &&
               xTaskGetCurrentTaskHandle() == xTaskGetIdleTaskHandleForCore(0)) {
        /* Active idle just entered ssKernelService() before ss_deadline_expire().
         * Hold past exp_key with CNTP stopped so ss_deadline_expire() pops the
         * higher-priority deadline in task context with no PPI30 pending on exit,
         * matching the level-deasserted / GIC propagation window. */
        __atomic_store_n(&exp_injected, 1, __ATOMIC_RELEASE);
        __asm__ volatile("msr cntp_ctl_el0, xzr\n isb" ::: "memory");
        while (counter() < exp_key) __asm__ volatile("yield");
    }
    return previous;
}

void __wrap_vPortClearInterruptMask(UBaseType_t mask)
{
    /* Active idle restores its API mask after the general service and
     * cleanup, before entering the protected wait. The last scheduled
     * task has blocked. Neither it nor another owner can change our key. */
    if (portGET_CORE_ID() == 0 && (phase == FUTURE || phase == DUE) &&
        hold_finished && early_finished && !injected &&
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
    } else if (portGET_CORE_ID() == 0 && phase == MANDATORY_FRAME &&
               __atomic_load_n(&mf_armed, __ATOMIC_RELAXED) &&
               xTaskGetCurrentTaskHandle() == (TaskHandle_t)&idle_waiter_tcb &&
               ss_kernel_test_deadlines(0) == 2) {
        /* The blocking task just marked itself SS_K_BLOCKED (mandatory frame
         * save) and is about to unmask API IRQs before portYIELD(). Hold until
         * mf_worker's deadline is due so PPI 30 fires on this unmask SVC. */
        while (counter() < mf_key) __asm__ volatile("yield");
        mf_sgi_before = __atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_RELAXED);
        mf_timer_before = __atomic_load_n(&qemu_smp_timer_irqs[0], __ATOMIC_RELAXED);
        __atomic_store_n(&mf_selected_idle, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mf_armed, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mf_triggered, 1, __ATOMIC_RELEASE);
    } else if (portGET_CORE_ID() == 0 && phase == IDLE_CONTROL_WAKE &&
               __atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) == 2 &&
               xTaskGetCurrentTaskHandle() == xTaskGetIdleTaskHandleForCore(0)) {
        /* ssKernelControlDrainSlow() just set control_draining = true and is
         * opening PMR. Unmask first so the move SGI0 is taken and discarded,
         * then have CPU1 wake the higher-priority CPU0 task and wait until its
         * band SGI is also taken and discarded while control_draining is true. */
        __real_vPortClearInterruptMask(mask);
        const uint32_t sgi_before = __atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_RELAXED);
        __atomic_store_n(&ctrl_step, 3, __ATOMIC_RELEASE);
        const uint64_t limit = ctrl_far_key;
        while (__atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_RELAXED) == sgi_before &&
               counter() < limit)
            __asm__ volatile("yield");
        require(__atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_RELAXED) > sgi_before,
                "wake SGI did not arrive during idle control drain");
        __atomic_store_n(&ctrl_step, 4, __ATOMIC_RELEASE);
        return;
    }
    __real_vPortClearInterruptMask(mask);
}

void ss_kernel_test_selecting_idle(unsigned cpu)
{
    if (cpu == 0 && phase == MANDATORY_FRAME &&
        __atomic_load_n(&mf_triggered, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&mf_selected_idle, 1, __ATOMIC_RELAXED);
    } else if (cpu == 1 && __atomic_load_n(&mig_hook_armed, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&mig_hook_armed, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&mig_selecting_idle, 1, __ATOMIC_RELEASE);
        const uint64_t limit = mig_key + 5 * ticks_per_ms();
        while (!__atomic_load_n(&mig_moved, __ATOMIC_ACQUIRE) && counter() < limit)
            __asm__ volatile("yield");
    }
}

void ss_kernel_test_expired(unsigned cpu, void *task, uint64_t key)
{
    if (phase == START || phase == FUTURE || phase == DUE) {
        require(cpu == 0, "expiry moved to another CPU");
        require((expired == 0 && task == &early_tcb && key == early_key) ||
                (expired != 0 && task == &idle_waiter_tcb && key == idle_key),
                "wrong task or deadline expired");
    } else if (phase == MANDATORY_FRAME) {
        require(cpu == 0 && task == &mf_worker_tcb && key == mf_key,
                "wrong mandatory-frame task or deadline expired");
    } else if (phase == CPU1_DESYNC) {
        require(cpu == 1 && task == &cpu1_waiter_tcb && key == cpu1_key,
                "wrong CPU1 desync task or deadline expired");
    } else if (phase == REMOTE_SELECT_IDLE) {
        require(cpu == 1 && task == &mig_waiter_tcb && key == mig_key,
                "wrong migrated task or deadline expired");
    } else if (phase == IDLE_CONTROL_WAKE) {
        require(false, "far deadline expired before idle-serviced remote wake ran");
    } else if (phase == IDLE_SERVICE_EXPIRED) {
        if (!__atomic_load_n(&exp_primed, __ATOMIC_ACQUIRE)) {
            require(cpu == 0 && task == &idle_waiter_tcb && key == exp_prime_key,
                    "wrong idle-service prime task or deadline");
        } else {
            require(cpu == 0 && task == &idle_wake_tcb && key == exp_key,
                    "wrong idle-service expired task or deadline");
        }
    }
    __atomic_fetch_add(&expired, 1, __ATOMIC_RELAXED);
}

void vApplicationPassiveIdleHook(void)
{
    if (portGET_CORE_ID() == 0 && (phase == FUTURE || phase == DUE) && injected) {
        require(phase != DUE, "WFI reached with an overdue wait");
        require((timer_control() & 3) == 1 && timer_compare() == idle_key,
                "WFI reached with the published deadline unarmed");
        slept_future = true;
    } else if (portGET_CORE_ID() == 0 && phase == IDLE_CONTROL_WAKE &&
               __atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) == 4 &&
               !__atomic_load_n(&ctrl_woke, __ATOMIC_ACQUIRE)) {
        require(false, "WFI reached with a runnable task after idle control drain");
    } else if (portGET_CORE_ID() == 0 && phase == IDLE_SERVICE_EXPIRED &&
               __atomic_load_n(&exp_injected, __ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&exp_woke, __ATOMIC_ACQUIRE)) {
        require(false, "WFI reached with a runnable task after idle deadline expiry");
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

static void mf_worker(void *unused)
{
    (void)unused;
    require(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1, "mf worker trigger");
    require(portGET_CORE_ID() == 0, "mf worker not on CPU0");
    mf_key = counter() + 2 * ticks_per_ms();
    require(ss_kernel_notify_take_until(0, mf_key) == 2, "mandatory-frame wait did not expire");
    require(__atomic_load_n(&mf_triggered, __ATOMIC_ACQUIRE) == 1,
            "mandatory-frame window did not trigger");
    require(__atomic_load_n(&qemu_smp_timer_irqs[0], __ATOMIC_RELAXED) == mf_timer_before + 1,
            "mandatory-frame PPI30 did not fire");
    require(__atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_RELAXED) == mf_sgi_before &&
            __atomic_load_n(&mf_selected_idle, __ATOMIC_RELAXED) == 0,
            "mandatory-frame due deadline took extra exception");
    xTaskNotifyGive((TaskHandle_t)&idle_waiter_tcb);
    vTaskSuspend(NULL);
    require(false, "mf worker resumed");
}

static void cpu1_waiter(void *unused)
{
    (void)unused;
    for (;;) {
        require(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1, "cpu1 waiter trigger");
        require(portGET_CORE_ID() == 1, "cpu1 waiter not on CPU1");
        if (phase == NPU_TIMEOUT) npu_busy_peer();
        xTaskNotifyGive((TaskHandle_t)&cpu1_corruptor_tcb);
        require(ss_kernel_notify_take_until(0, cpu1_key) == 2, "cpu1 wait did not expire");
        __atomic_store_n(&cpu1_woke, 1, __ATOMIC_RELEASE);
    }
}

static void cpu1_corruptor(void *unused)
{
    (void)unused;
    for (;;) {
        require(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1, "cpu1 corruptor trigger");
        require(portGET_CORE_ID() == 1, "cpu1 corruptor not on CPU1");
        if (phase == CPU1_DESYNC) {
            __asm__ volatile("msr daifset, #2" ::: "memory");
            const uint64_t key = cpu1_key;
            require(counter() < key, "CPU1 corruptor ran after deadline");
            require(ss_kernel_test_deadlines(1) == 1 &&
                    ss_kernel_test_timer_armed(1) == key &&
                    timer_compare() == key && (timer_control() & 3) == 1,
                    "CPU1 selection did not arm the remaining wait");
            const uint32_t round = cpu1_round;
            const TickType_t start = xTaskGetTickCount();
            if (round == 0 || round == 3) {
                /* Clear ENABLE while the software shadow still holds key. */
                __asm__ volatile("msr cntp_ctl_el0, xzr\n isb" ::: "memory");
            } else if (round == 1) {
                /* Set IMASK while ENABLE and CVAL still match the shadow. */
                __asm__ volatile("msr cntp_ctl_el0, %0\n isb" :: "r"(UINT64_C(3)) : "memory");
            } else {
                /* Write a far-future compare while ENABLE and shadow match. */
                const uint64_t stale = key + 1000 * ticks_per_ms();
                __asm__ volatile("msr cntp_cval_el0, %0\n isb" :: "r"(stale) : "memory");
            }
            /* In the final round miss the alarm while interrupts are masked. */
            if (round == 3) while (counter() < key) __asm__ volatile("yield");
            __asm__ volatile("msr daifclr, #2" ::: "memory");
            if (round == 3) {
                const uint64_t before = counter();
                const TickType_t now = xTaskGetTickCount();
                require(xTaskCatchUpTicks(now - start) == pdTRUE &&
                        __atomic_load_n(&cpu1_woke, __ATOMIC_ACQUIRE), "catch-up missed overdue wait");
                const TickType_t elapsed = xTaskGetTickCount() - now;
                /* A partial period at entry can add one tick. */
                require(now - start > 1 && elapsed <= (counter() - before) / ticks_per_ms() + 1,
                        "catch-up counted masked time twice");
            }
            __atomic_store_n(&cpu1_corrupted, 1, __ATOMIC_RELEASE);
        } else if (phase == IDLE_CONTROL_WAKE) {
            const uint64_t limit = ctrl_far_key;
            while (__atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) < 1 && counter() < limit)
                __asm__ volatile("yield");
            require(__atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) == 1,
                    "CPU0 idle did not enter service for control wake");
            require(ss_kernel_test_move((TaskHandle_t)&early_tcb, 1),
                    "publish control move for CPU0");
            __atomic_store_n(&ctrl_step, 2, __ATOMIC_RELEASE);
            while (__atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) < 3 && counter() < limit)
                __asm__ volatile("yield");
            require(__atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) == 3,
                    "CPU0 idle did not open control drain");
            xTaskNotifyGive((TaskHandle_t)&idle_wake_tcb);
        }
        /* Blocking immediately enters ssKernelSwitch(1) selecting EL0 idle. */
    }
}

static void idle_wake_worker(void *unused)
{
    (void)unused;
    /* Phase 4: woken remotely while CPU0 active idle drained control work. */
    require(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1, "idle wake control trigger");
    require(portGET_CORE_ID() == 0, "idle wake worker not on CPU0");
    require(counter() < ctrl_far_key, "idle-serviced remote wake stalled until far deadline");
    __atomic_store_n(&ctrl_woke, 1, __ATOMIC_RELEASE);
    xTaskNotifyGive((TaskHandle_t)&idle_waiter_tcb);

    /* Phase 5: deadline expired inside CPU0 active idle's ssKernelService(). */
    require(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1, "idle wake expiry trigger");
    require(portGET_CORE_ID() == 0, "idle wake expiry worker not on CPU0");
    exp_key = counter() + ticks_per_ms();
    require(ss_kernel_notify_take_until(0, exp_key) == 2,
            "idle-service expired wait did not expire");
    require(counter() < exp_far_key, "idle-service expired wake stalled until far deadline");
    __atomic_store_n(&exp_woke, 1, __ATOMIC_RELEASE);
    xTaskNotifyGive((TaskHandle_t)&idle_waiter_tcb);
    vTaskSuspend(NULL);
    require(false, "idle wake worker resumed");
}

static void mig_waiter(void *unused)
{
    (void)unused;
    require(ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 1, "mig waiter trigger");
    require(portGET_CORE_ID() == 0, "mig waiter did not start on CPU0");
    mig_key = counter() + 4 * ticks_per_ms();
    require(ss_kernel_notify_take_until(0, mig_key) == 2, "migrated wait did not expire");
    require(portGET_CORE_ID() == 1, "migrated waiter did not wake on CPU1");
    __atomic_store_n(&mig_woke, 1, __ATOMIC_RELEASE);
    vTaskSuspend(NULL);
    require(false, "mig waiter resumed");
}

static void wait_at_idle(void *unused)
{
    (void)unused;
    /* Phase 0: CPU0 deferred PPI30, active idle future + overdue desync. */
    phase = FUTURE;
    TickType_t remaining = 5;
    idle_key = counter() + remaining * ticks_per_ms();
    require(ss_kernel_notify_take_until(0, idle_key) == 2, "future wait did not expire");
    require(timeout.xTimeOnEntering == UINT32_MAX && xTaskGetTickCount() > UINT32_MAX &&
            xTaskCheckForTimeOut(&timeout, &remaining) == pdTRUE && remaining == 0,
            "tick timeout lost across low-word rollover");
    require(injected && slept_future, "future idle checkpoint was not exercised");
    phase = DUE;
    injected = false;
    idle_key = counter() + ticks_per_ms();
    require(ss_kernel_notify_take_until(0, idle_key) == 2, "overdue wait did not expire");
    require(injected && __atomic_load_n(&expired, __ATOMIC_RELAXED) == 3,
            "overdue idle checkpoint was not exercised");

    /* Phase 1: Mandatory-frame path with a due deadline (one exception). */
    phase = MANDATORY_FRAME;
    xTaskNotifyGive((TaskHandle_t)&mf_worker_tcb);
    require(ss_kernel_test_deadlines(0) == 1, "mf worker did not publish deadline");
    __atomic_store_n(&mf_armed, 1, __ATOMIC_RELEASE);
    require(ss_kernel_notify_take_until(0, mf_key + 10 * ticks_per_ms()) == 1,
            "mandatory-frame blocker was not notified");
    require(__atomic_load_n(&expired, __ATOMIC_RELAXED) == 4,
            "mandatory-frame deadline did not expire");

    /* Phase 2: CPU1 repairs stale compares before idle and catches up a missed alarm. */
    phase = CPU1_DESYNC;
    for (uint32_t round = 0; round < 4; ++round) {
        cpu1_round = round;
        __atomic_store_n(&cpu1_corrupted, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&cpu1_woke, 0, __ATOMIC_RELAXED);
        const uint32_t sgi = __atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_RELAXED);
        cpu1_key = counter() + 3 * ticks_per_ms();
        xTaskNotifyGive((TaskHandle_t)&cpu1_waiter_tcb);
        const uint64_t limit = cpu1_key + 12 * ticks_per_ms();
        while (!__atomic_load_n(&cpu1_woke, __ATOMIC_ACQUIRE) ||
               !__atomic_load_n(&cpu1_corrupted, __ATOMIC_ACQUIRE)) {
            require(counter() < limit, "CPU1 desynchronized timer not repaired before WFI");
            __asm__ volatile("yield");
        }
        if (round == 3)
            require(__atomic_load_n(&qemu_smp_sgi_irqs[0], __ATOMIC_RELAXED) == sgi,
                    "counter catch-up interrupted CPU0");
    }
    require(__atomic_load_n(&expired, __ATOMIC_RELAXED) == 8,
            "CPU1 desync rounds did not all expire");

    /* Phase 3: Deadline published remotely while CPU1 is selecting idle. */
    phase = REMOTE_SELECT_IDLE;
    vTaskCoreAffinitySet((TaskHandle_t)&mig_waiter_tcb, 3);
    xTaskNotifyGive((TaskHandle_t)&mig_waiter_tcb);
    require(ss_kernel_test_deadlines(0) == 1 && ss_kernel_test_deadlines(1) == 0,
            "mig waiter did not publish deadline on CPU0");
    __atomic_store_n(&mig_selecting_idle, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&mig_moved, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&mig_woke, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&mig_hook_armed, 1, __ATOMIC_RELEASE);
    xTaskNotifyGive((TaskHandle_t)&cpu1_corruptor_tcb);
    while (!__atomic_load_n(&mig_selecting_idle, __ATOMIC_ACQUIRE)) {
        require(counter() < mig_key, "CPU1 did not reach idle selection before deadline");
        __asm__ volatile("yield");
    }
    require(ss_kernel_test_move((TaskHandle_t)&mig_waiter_tcb, 1),
            "move mig waiter to CPU1");
    while (ss_kernel_test_deadlines(0) != 0) {
        require(counter() < mig_key, "CPU0 did not detach migrated deadline");
        taskYIELD();
    }
    require(counter() < mig_key, "migrated deadline expired before CPU1 finished selecting");
    __atomic_store_n(&mig_moved, 1, __ATOMIC_RELEASE);
    const uint64_t mig_limit = mig_key + 12 * ticks_per_ms();
    while (!__atomic_load_n(&mig_woke, __ATOMIC_ACQUIRE)) {
        require(counter() < mig_limit,
                "remote deadline published during idle selection did not wake");
        __asm__ volatile("yield");
    }
    require(__atomic_load_n(&expired, __ATOMIC_RELAXED) == 9,
            "migrated deadline did not expire");

    /* Phase 4: Remote wake SGI discarded during CPU0 active idle's control drain,
     * then drained in the same ssKernelService() pass before WFI. */
    vTaskCoreAffinitySet((TaskHandle_t)&early_tcb, 3);
    __atomic_store_n(&ctrl_step, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ctrl_woke, 0, __ATOMIC_RELAXED);
    ctrl_far_key = counter() + 20 * ticks_per_ms();
    phase = IDLE_CONTROL_WAKE;
    xTaskNotifyGive((TaskHandle_t)&cpu1_corruptor_tcb);
    require(ss_kernel_notify_take_until(0, ctrl_far_key) == 1,
            "idle control-wake far waiter expired before woken task ran");
    require(__atomic_load_n(&ctrl_woke, __ATOMIC_ACQUIRE) == 1 &&
            __atomic_load_n(&ctrl_step, __ATOMIC_ACQUIRE) == 4,
            "idle control-wake phase did not exercise drain window");

    /* Phase 5: Higher-priority deadline expired inside CPU0 active idle's
     * ssKernelService() with a later deadline still in the heap. First finish
     * the previous active-idle iteration through WFI so CPU0 resumes idle at
     * the top of its loop (prvCheckTasksWaitingTermination -> ssKernelService). */
    __atomic_store_n(&exp_primed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&exp_injected, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&exp_woke, 0, __ATOMIC_RELAXED);
    phase = IDLE_SERVICE_EXPIRED;
    exp_prime_key = counter() + ticks_per_ms();
    require(ss_kernel_notify_take_until(0, exp_prime_key) == 2,
            "idle expiry prime wait did not expire");
    __atomic_store_n(&exp_primed, 1, __ATOMIC_RELEASE);
    xTaskNotifyGive((TaskHandle_t)&idle_wake_tcb);
    require(ss_kernel_test_deadlines(0) == 1, "idle expiry worker did not publish deadline");
    exp_far_key = exp_key + 20 * ticks_per_ms();
    require(ss_kernel_notify_take_until(0, exp_far_key) == 1,
            "idle expiry far waiter expired before woken task ran");
    require(__atomic_load_n(&exp_woke, __ATOMIC_ACQUIRE) == 1 &&
            __atomic_load_n(&exp_injected, __ATOMIC_ACQUIRE) == 1 &&
            __atomic_load_n(&expired, __ATOMIC_RELAXED) == 11,
            "idle-service expiry phase did not exercise service window");

    phase = NPU_TIMEOUT;
    npu_timeout_check((TaskHandle_t)&cpu1_corruptor_tcb, (TaskHandle_t)&cpu1_waiter_tcb);
    platform_puts("PASS idle timer: low-word rollover, counter catch-up, deferred PPI30, mandatory-frame expiry, CPU0/CPU1 desync repair, remote idle-select wake and active-idle service wake\n");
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
    return entry == npu_lost_irq || entry == hold_preemption || entry == cpu1_corruptor ||
           ss_kernel_active_idle_entry(entry);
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
    require(xTaskCreateStaticAffinitySet(mf_worker, "mfwork", 1024, NULL, 5,
                mf_worker_stack, &mf_worker_tcb, 1) != NULL, "create mf worker");
    require(xTaskCreateStaticAffinitySet(cpu1_waiter, "c1wait", 1024, NULL, 4,
                cpu1_waiter_stack, &cpu1_waiter_tcb, 2) != NULL, "create cpu1 waiter");
    require(xTaskCreateStaticAffinitySet(cpu1_corruptor, "c1corr", 1024, NULL, 3,
                cpu1_corruptor_stack, &cpu1_corruptor_tcb, 2) != NULL, "create cpu1 corruptor");
    require(xTaskCreateStaticAffinitySet(mig_waiter, "migwait", 1024, NULL, 5,
                mig_waiter_stack, &mig_waiter_tcb, 1) != NULL, "create mig waiter");
    require(xTaskCreateStaticAffinitySet(idle_wake_worker, "idlwake", 1024, NULL, 5,
                idle_wake_stack, &idle_wake_tcb, 1) != NULL, "create idle wake worker");
    vTaskSetTimeOutState(&timeout);
    vTaskStartScheduler();
    require(false, "scheduler returned");
}
