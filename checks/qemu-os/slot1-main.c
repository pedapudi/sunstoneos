/* Test application of checks/qemu-os-boot.py for memory that ss_memory_acquire takes above the EL0 window
 * (docs/designs/application-memory-layout.md). The 64 MiB it takes are larger than the 48 MiB window, so the ledger
 * places them in the slot 1 area, and the OS maps them for this application alone. Built with SLOT1_BYTES of 1 GiB the
 * extent lies in level-1 slot 2, above the unmapped hole. The input region holds a mode:
 *   mode 0: write a pattern to every 4 KiB of the memory, read it back, and finish with {tag, address, bytes, fold}.
 *   mode 1: read the first byte after the memory: a permission fault at EL0.
 *   mode 2: overflow the main stack into its unmapped guard page.
 *   mode 3: the init hook (which the OS calls before the scheduler, where no task creates anything) creates a task. The
 *           main task asks it to store to the main task's own stack, which only the application's space maps, and to the
 *           memory; the child must run in the application's space, with no call. The result is {tag, stack word, region
 *           word, the child's task tag, the tag of an OS task that the same hook starts through
 *           os_task_create_static(NULL, ...), which must be none}. The child is made by the kit's
 *           ss_task_create_static_affinity_set. Built with SLOT1_DIRECT_CREATE the hook calls xTaskCreateStaticAffinitySet
 *           directly and the OS must fail the session with detail 0x7a1 at the creation. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"

void slot1_test_main(const struct ss_grant *grant);
void slot1_test_init(void);
/* The session's only input (checks/qemu-os-boot.py) is the first of the grant's regions. */
#define SLOT1_TEST_REGION_INPUT 0u

#include "FreeRTOS.h"
#include "task.h"
#include "os_space.h"
#include "os-task.h"

#ifndef SLOT1_BYTES
#define SLOT1_BYTES (UINT64_C(64) << 20)
#endif
#define TAG UINT64_C(0x534c4f5431)        /* "SLOT1" */

static uint64_t __attribute__((noinline)) burn(uint64_t depth)
{
    volatile uint8_t frame[512];
    frame[0] = (uint8_t)depth;
    return depth ? burn(depth - 1) + frame[0] : frame[0];
}

#define TAG_INIT UINT64_C(0x534c4f5433)   /* "SLOT3" */
static StaticTask_t child_state;
SS_LINKED_TASKS(child, child_state);
static StackType_t child_stack[512];
static volatile uint64_t *volatile stack_target, *volatile region_target;
static volatile uint64_t child_done, child_tag;
static StaticTask_t service_state;
SS_LINKED_TASKS(service, service_state);
static StackType_t service_stack[512];
static TaskHandle_t service_handle;

static void service(void *unused)
{
    (void)unused;
    for (;;) vTaskDelay(1000);
}

static void child(void *unused)
{
    (void)unused;
    while (!stack_target) vTaskDelay(1);
    *stack_target = UINT64_C(0x1111222233334444);       /* the main task's ledger stack: only the application's space maps it */
    *region_target = UINT64_C(0x5555666677778888);
    child_tag = (uintptr_t)xTaskGetApplicationTaskTag(NULL);
    child_done = 1;
    for (;;) vTaskDelay(1000);
}

/* Runs once before the scheduler, from os_application_prepare. */
void slot1_test_init(void)
{
    const struct ss_grant *g = ss_grant();
    uint64_t mode = *(const uint64_t *)g->regions[SLOT1_TEST_REGION_INPUT].base;
    uint32_t bytes = mode == 4 ? (2u << 20) + 8192u : mode == 5 ? UINT32_MAX - 7u : 8192u;
    ss_main_task(2, bytes, SS_CORE(2));
    #ifdef SLOT1_DIRECT_CREATE
    /* A direct FreeRTOS creation in the init hook has no space to take: the OS refuses it with detail 0x7a1. */
    (void)xTaskCreateStaticAffinitySet(child, "init-child", 512, NULL, 3, child_stack, &child_state, 0xffu);
#else
    (void)ss_task_create_static_affinity_set(child, "init-child", 512, NULL, 3, child_stack, &child_state, 0xffu);
#endif
    /* An SDK call that starts an OS service task creates it this way; it must stay in the kernel's table. */
    service_handle = os_task_create_static(NULL, service, "os-service", 512, NULL, 2, service_stack, &service_state);
}

void slot1_test_main(const struct ss_grant *grant)
{
    const uint64_t mode = ((const uint64_t *)grant->regions[SLOT1_TEST_REGION_INPUT].base)[0];
    const uint64_t bytes = SLOT1_BYTES;
    void *taken;
    if (ss_memory_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &taken) != SS_MEMORY_OK) ss_fail(0xe05);
    volatile uint64_t *big = taken;
    if (mode == 1) {
        (void)*((volatile uint8_t *)big + bytes);
        ss_fail(0xe03);
    }
    if (mode == 2) {
        (void)burn(1000);                                   /* about 500 KiB of frames on an 8 KiB stack */
        ss_fail(0xe04);
    }
    if (mode == 3) {
        volatile uint64_t slot = 0;
        region_target = big;
        stack_target = &slot;
        while (!child_done) vTaskDelay(1);
        const uint64_t result[5] = {TAG_INIT, slot, big[0], child_tag, (uintptr_t)xTaskGetApplicationTaskTag(service_handle)};
        ss_finish(result, sizeof result);
    }
    uint64_t fold = 0;
    for (uint64_t i = 0; i < bytes / 8; i += 512) big[i] = UINT64_C(0x9e3779b97f4a7c15) * (i + 1);
    big[bytes / 8 - 1] = ~(uint64_t)0;
    for (uint64_t i = 0; i < bytes / 8; i += 512) fold ^= big[i];
    fold ^= big[bytes / 8 - 1];
    const uint64_t result[4] = {TAG, (uintptr_t)big, bytes, fold};
    ss_finish(result, sizeof result);
}
