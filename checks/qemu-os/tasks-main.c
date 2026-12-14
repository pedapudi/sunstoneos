/* Test application of checks/qemu-os-boot.py for dynamic task creation (configSUPPORT_DYNAMIC_ALLOCATION in the OS
 * image): xTaskCreate takes the TCB from the heap and the stack from the guarded stack allocator, and the scheduler's
 * slot table grows when it is full (kernel/scheduler/freertos.c, ssKernelGrow).
 *
 * The file /input/mode holds a mode (mode.h):
 *   mode 0: the init hook creates a task; the main task checks that it ran, creates TASKS tasks (more than the image's
 *           boot slot count), checks that each ran, deletes them all, creates TASKS more and checks those, and finishes
 *           with {tag, created, ran, created again, ran again, lowest stack of each round, init task ran}.
 *   mode 1: the main task creates a task whose recursion runs off the bottom of its stack into the guard page below
 *           it; the main task finishes with TAG_BAD if it is still running a second later. */
#include "sunstone_app.h"
#include "mode.h"
#include "FreeRTOS.h"
#include "task.h"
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

void tasks_test_main(void)
{
    const uint64_t mode = qemu_test_mode();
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
