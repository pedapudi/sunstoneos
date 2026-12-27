/* Test application of checks/qemu-os-boot.py for dynamic task creation (configSUPPORT_DYNAMIC_ALLOCATION in the OS
 * image): xTaskCreate takes the TCB from the heap and the stack from the guarded stack allocator, and the scheduler's
 * slot table grows when it is full (kernel/scheduler/freertos.c, ssKernelGrow).
 *
 * The file /input/mode holds a mode (mode.h):
 *   mode 0: the init hook creates a task; the main task checks that it ran, creates TASKS tasks (more than the image's
 *           boot slot count), checks that each ran, deletes them all, creates TASKS more and checks those, and finishes
 *           with {tag, created, ran, created again, ran again, lowest stack of each round, init task ran}.
 *   mode 1: the main task creates a task whose recursion runs off the bottom of its stack into the guard page below
 *           it; the main task finishes with TAG_BAD if it is still running a second later.
 *   mode 2: a stop's application step without the application's cooperation (kernel/scheduler/freertos.c
 *           os_space_stop_application, which apps/os/application.c application_quiesce_step calls; the virtual board
 *           has no stop of its own, so an OS task makes the calls the stop supervisor makes). The main task waits in
 *           ss_wait_until in 1 ms turns, one application task waits in ss_wait_until with no deadline, and one takes a
 *           kernel mutex and spins until told to release it, then spins forever. The OS task's calls must suspend the
 *           waiting tasks, leave the mutex holder running while it holds the mutex, suspend it once it released the
 *           mutex and stopped spinning, and leave the mutex free. Another task masks interrupts until only its
 *           saved frame remains pending. The OS task then resumes the main task alone, which
 *           reports how many passes ran, which tasks suspended and whether both lock holders made progress.
 *   mode 3: the service core's turn while the application's cores are busy: the main task (core 2) and tasks on cores 3
 *           to 5 spin while an OS task on core 0 sleeps one tick TURNS times. The main task finishes with {tag, sleeps,
 *           the longest from call to return in microseconds}. */
#include "sunstone_app.h"
#include "mode.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "os_space.h"
#include "sunstone_task_capacity.h"
#include <stdatomic.h>
#include <stdint.h>

void tasks_test_main(void);
void tasks_test_init(void);
/* Mode 0's result: eight words, more than the failure record's size that an application which states none gets. */
const uint32_t ss_result_bytes = 8 * 8;
#define TAG_OK UINT64_C(0x5441534b53204f4b)   /* "TASKS OK" */
#define TAG_BAD UINT64_C(0x5441534b53204241)  /* "TASKS BA" */
#define TASKS 300u
#define STACK_WORDS 512u

static atomic_uint ran, init_ran;
static atomic_uintptr_t lowest;
static TaskHandle_t handles[TASKS];

static void note_stack(void)
{
    uintptr_t here = (uintptr_t)__builtin_frame_address(0), seen = atomic_load(&lowest);
    while ((!seen || here < seen) && !atomic_compare_exchange_weak(&lowest, &seen, here)) {}
}

static void child(void *unused)
{
    (void)unused;
    note_stack();
    atomic_fetch_add(&ran, 1);
    for (;;) (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

static void init_child(void *unused)
{
    (void)unused;
    atomic_store(&init_ran, 1);
    vTaskDelete(NULL);
}

void tasks_test_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
    if (xTaskCreate(init_child, "init-child", STACK_WORDS, NULL, 1, NULL) != pdPASS) ss_fail(0xe31);
}

static void finish(const uint64_t *result, unsigned count)
{
    ss_finish(result, count * sizeof(*result));
}

static unsigned wait_for(atomic_uint *counter, unsigned target)
{
    for (unsigned tick = 0; tick < 2000 && atomic_load(counter) < target; ++tick) vTaskDelay(1);
    return atomic_load(counter);
}

static unsigned create_round(void)
{
    unsigned created = 0;
    atomic_store(&ran, 0);
    atomic_store(&lowest, 0);
    for (unsigned i = 0; i < TASKS; ++i)
        if (xTaskCreate(child, "child", STACK_WORDS, NULL, 1, &handles[i]) == pdPASS) ++created;
        else handles[i] = NULL;
    return created;
}

/* Each frame holds a page that the compiler cannot drop; the depth is far past any stack this test gives. */
static unsigned overflow(unsigned depth)
{
    volatile uint8_t page[4096];
    page[0] = (uint8_t)depth;
    page[sizeof(page) - 1] = (uint8_t)depth;
    return depth < 1000000u ? overflow(depth + 1) + page[0] : page[sizeof(page) - 1];
}

static void overflowing(void *unused)
{
    (void)unused;
    atomic_store(&ran, overflow(0));
    for (;;) vTaskDelay(1000);
}

TaskHandle_t os_task_create_static(const void *space, TaskFunction_t entry, const char *name, uint32_t stack_words,
    void *arg, UBaseType_t priority, StackType_t *stack, StaticTask_t *tcb);
static StaticSemaphore_t lock_storage;
static SemaphoreHandle_t lock;
static atomic_uint holding, counting, owning, release_lock, release_irq, verdict_ready;
static atomic_uint_fast64_t spun, counted_spun;
static TaskHandle_t main_handle, waiter_handle, holder_handle, counted_handle, own_handle;
static StaticTask_t checker_state;
SS_LINKED_TASKS(stop_checker, checker_state);
static StackType_t checker_stack[1024];
static uint64_t verdict[8];

static void waiter(void *unused)
{
    (void)unused;
    for (;;) ss_wait_until(UINT64_MAX);
}

static void holder(void *unused)
{
    (void)unused;
    if (xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE) ss_fail(0xe34);
    atomic_store(&holding, 1);
    while (!atomic_load(&release_lock)) atomic_fetch_add(&spun, 1);
    (void)xSemaphoreGive(lock);
    for (;;) atomic_fetch_add(&spun, 1);
}

/* Holds an OS lock that is not a kernel mutex, as the GPU queue's transport lock, counted with os_space_lock_count. */
static void counted(void *unused)
{
    (void)unused;
    os_space_lock_count(1);
    atomic_store(&counting, 1);
    vTaskSuspend(NULL);   /* The supervisor must resume a task caught holding a counted lock. */
    while (!atomic_load(&release_lock)) atomic_fetch_add(&counted_spun, 1);
    os_space_lock_count(-1);
    for (;;) atomic_fetch_add(&counted_spun, 1);
}

/* A private application mutex permits suspension. Delay the owner interrupt
 * until the checker has observed the outstanding suspension. */
static void own(void *unused)
{
    (void)unused;
    static StaticSemaphore_t storage;
    const SemaphoreHandle_t mine = xSemaphoreCreateMutexStatic(&storage);
    if (!mine || xSemaphoreTake(mine, 0) != pdTRUE || xSemaphoreGive(mine) != pdTRUE || xSemaphoreTake(mine, 0) != pdTRUE)
        ss_fail(0xe37);
    UBaseType_t mask = portSET_INTERRUPT_MASK();
    atomic_store(&owning, 1);
    while (!atomic_load(&release_irq)) {}
    portCLEAR_INTERRUPT_MASK(mask);
    for (;;) ss_wait_until(UINT64_MAX);
}

static void checker(void *unused)
{
    (void)unused;
    while (!atomic_load(&holding) || !atomic_load(&counting) || !atomic_load(&owning)) vTaskDelay(1);
    const unsigned first = os_space_stop_application();
    unsigned calls = 1;
    while (!atomic_load(&counted_spun) && calls < 1000) {
        vTaskDelay(1);
        (void)os_space_stop_application();
        ++calls;
    }
    const uint64_t before = atomic_load(&spun), counted_before = atomic_load(&counted_spun);
    vTaskDelay(2);
    const unsigned held_ran = eTaskGetState(holder_handle) != eSuspended && atomic_load(&spun) != before &&
        eTaskGetState(counted_handle) != eSuspended && atomic_load(&counted_spun) != counted_before;
    atomic_store(&release_lock, 1);
    while (os_space_stop_application() > 1 && calls < 1000) { ++calls; vTaskDelay(1); }
    /* FreeRTOS already reports the desired state. The stop must still wait for the actual frame. */
    const unsigned pending = eTaskGetState(own_handle) == eSuspended && os_space_stop_application() == 1;
    atomic_store(&release_irq, 1);
    while (os_space_stop_application() && calls < 1000) { ++calls; vTaskDelay(1); }
    const uint64_t stopped_at = atomic_load(&spun);
    vTaskDelay(5);
    const unsigned states = (eTaskGetState(main_handle) == eSuspended) | (eTaskGetState(waiter_handle) == eSuspended) << 1 |
        (eTaskGetState(holder_handle) == eSuspended) << 2 | (eTaskGetState(counted_handle) == eSuspended) << 3 |
        (eTaskGetState(own_handle) == eSuspended) << 4;
    const unsigned free = xSemaphoreTake(lock, 0) == pdTRUE;
    const unsigned still = atomic_load(&spun) == stopped_at;
    const int ok = calls < 1000 && first && held_ran && pending && states == 31 && free && still;
    const uint64_t result[8] = {ok ? TAG_OK : TAG_BAD, calls, first, held_ran, states, free, still, pending};
    for (unsigned i = 0; i < 8; ++i) verdict[i] = result[i];
    atomic_store(&verdict_ready, 1);
    vTaskResume(main_handle);
    for (;;) vTaskSuspend(NULL);
}

static void stop_without_cooperation(void)
{
    main_handle = xTaskGetCurrentTaskHandle();
    os_space_lock_count(1);      /* as apps/os/os-mutex.h: an OS mutex whose first caller is the application */
    lock = xSemaphoreCreateMutexStatic(&lock_storage);
    os_space_lock_count(-1);
    if (!lock || xTaskCreateAffinitySet(waiter, "waiter", STACK_WORDS, NULL, 1, 1u << 3, &waiter_handle) != pdPASS ||
        xTaskCreateAffinitySet(holder, "holder", STACK_WORDS, NULL, 1, 1u << 4, &holder_handle) != pdPASS ||
        xTaskCreateAffinitySet(counted, "counted", STACK_WORDS, NULL, 1, 1u << 5, &counted_handle) != pdPASS ||
        xTaskCreateAffinitySet(own, "own", STACK_WORDS, NULL, 1, 1u << 1, &own_handle) != pdPASS ||
        !os_task_create_static(NULL, checker, "stop-checker", 1024, NULL, 3, checker_stack, &checker_state))
        ss_fail(0xe33);
    while (!atomic_load(&verdict_ready)) ss_wait_until(ss_counter_ticks() / 24 + 1000);
    finish(verdict, 8);
}

#define TURNS 200u
static atomic_uint spinners, turns;
static atomic_uint_fast64_t longest_us;

static void spinner(void *unused)
{
    (void)unused;
    atomic_fetch_add(&spinners, 1);
    for (;;) atomic_fetch_add(&spun, 1);
}

static void sleeper(void *unused)
{
    (void)unused;
    while (atomic_load(&spinners) < 4) vTaskDelay(1);
    for (unsigned i = 0; i < TURNS; ++i) {
        const uint64_t begin = ss_counter_ticks();
        vTaskDelay(1);
        const uint64_t us = (ss_counter_ticks() - begin) / 24;
        if (us > atomic_load(&longest_us)) atomic_store(&longest_us, us);
        atomic_fetch_add(&turns, 1);
    }
    for (;;) vTaskSuspend(NULL);
}

static void service_core_turns(void)
{
    for (unsigned core = 3; core < 6; ++core)
        if (xTaskCreateAffinitySet(spinner, "spinner", STACK_WORDS, NULL, 1, 1u << core, NULL) != pdPASS) ss_fail(0xe35);
    if (!os_task_create_static(NULL, sleeper, "sleeper", 1024, NULL, 3, checker_stack, &checker_state)) ss_fail(0xe36);
    atomic_fetch_add(&spinners, 1);
    while (atomic_load(&turns) < TURNS) atomic_fetch_add(&spun, 1);
    const uint64_t result[3] = {TAG_OK, atomic_load(&turns), atomic_load(&longest_us)};
    finish(result, 3);
}

void tasks_test_main(void)
{
    const uint64_t mode = qemu_test_mode();
    if (mode == 3) service_core_turns();
    if (mode == 2) stop_without_cooperation();
    if (mode == 1) {
        if (xTaskCreate(overflowing, "overflow", 2048, NULL, 1, NULL) != pdPASS) ss_fail(0xe32);
        vTaskDelay(1000);
        const uint64_t result[2] = {TAG_BAD, atomic_load(&ran)};
        finish(result, 2);
    }
    const unsigned first_init = wait_for(&init_ran, 1);
    const unsigned created = create_round();
    const unsigned first = wait_for(&ran, created);
    const uintptr_t first_lowest = atomic_load(&lowest);
    for (unsigned i = 0; i < TASKS; ++i)
        if (handles[i]) vTaskDelete(handles[i]);
    const unsigned again = create_round();
    const unsigned second = wait_for(&ran, again);
    const uint64_t result[8] = {created == TASKS && first == TASKS && again == TASKS && second == TASKS && first_init ?
                                TAG_OK : TAG_BAD, created, first, again, second, first_lowest, atomic_load(&lowest),
                                first_init};
    finish(result, 8);
}
