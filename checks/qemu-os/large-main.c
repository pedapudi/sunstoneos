/* Test application of checks/qemu-os-boot.py for large regions (docs/designs/large-app-regions.md).
 * Its input region holds a mode (u64) and the XOR of the 64-bit words that the file region must hold
 * (u64). It waits for large region 0 to load, reads it and reports what happened:
 *   mode 0: finish with the result {tag, status or fold}; a region that failed to load is reported, not hidden.
 *   mode 3: the placement of application tasks on the service core (capped).
 * The region's file is 4 MiB. Before it reads the region the main task opens capture, which holds a buffer of ledger
 * memory (apps/os/capture.c), replays the 4,096-byte input region into it,
 * and writes and reads back both ends of the buffer: the 64-byte headroom before the samples and the last byte of the
 * 8,192 bytes of frames that a 4,096-frame mono 16-bit open takes. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"

void large_test_main(const struct ss_grant *grant);
void large_test_init(void);
/* The session's only input (checks/qemu-os-boot.py) is the first of the grant's regions. */
#define LARGE_TEST_REGION_INPUT 0u
#define LARGE_TEST_LARGE_WEIGHTS 0u

#include "FreeRTOS.h"
#include "task.h"

#define FILE_BYTES (4u << 20)
#define TAG_OK UINT64_C(0x4c4152474f4b)         /* "LARGOK" */
#define TAG_FAILED UINT64_C(0x4c415247464c)     /* "LARGFL" */
#define TAG_MISMATCH UINT64_C(0x4c4152474d4d)   /* "LARGMM" */
#define CAPTURE_FRAMES 4096u
#define CAPTURE_BYTES (2u * CAPTURE_FRAMES)
#define REPLAY_FRAMES 2048u                     /* the whole 4,096-byte input region */

/* Mode 3: an application task whose affinity includes the service core runs at priority 1 at most, whatever it asks
 * (include/os_space.h os_space_placed_priority): at creation, when moved there, and when tagged after creation. Two of
 * them then spin on core 0 without yielding, which at 5 would starve the OS's tasks there. */
#define TAG_CAP UINT64_C(0x4c4152474350)        /* "LARGCP" */
static StaticTask_t spinner_state[3];
static StackType_t spinner_stack[3][512];
static void spinner(void *unused)
{
    (void)unused;
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (volatile uint64_t n = 0;; ++n) {}
}
static void capped(const struct ss_grant *grant)
{
    const UBaseType_t main_core = (UBaseType_t)1 << grant->main_core;
    uint64_t seen[7] = {TAG_CAP};
    TaskHandle_t t[3];
    for (unsigned i = 0; i < 3; ++i) {
        t[i] = xTaskCreateStaticAffinitySet(spinner, "spin", 512, NULL, 5, spinner_stack[i], &spinner_state[i],
                                            i ? main_core : 1u);
        if (!t[i]) ss_fail(0xe07);
    }
    seen[1] = uxTaskPriorityGet(t[0]);          /* created on core 0: 1 */
    seen[2] = uxTaskPriorityGet(t[1]);          /* on the main task's core, blocked: 5 */
    vTaskCoreAffinitySet(t[1], 1u);
    seen[3] = uxTaskPriorityGet(t[1]);          /* moved to core 0: 1 */
    vTaskSetApplicationTaskTag(t[2], 0);        /* an OS task now */
    vTaskCoreAffinitySet(t[2], 1u);
    seen[4] = uxTaskPriorityGet(t[2]);          /* an OS task on core 0 keeps 5 */
    ss_large_attach(t[2]);
    seen[5] = uxTaskPriorityGet(t[2]);          /* tagged again: 1 */
    xTaskNotifyGive(t[0]);
    xTaskNotifyGive(t[1]);
    vTaskDelay(20);                             /* two spin on core 0 */
    seen[6] = 2;
    ss_finish(seen, sizeof(seen));
}

void large_test_init(void);
/* The session's only input (checks/qemu-os-boot.py) is the first of the grant's regions. */
#define LARGE_TEST_REGION_INPUT 0u
#define LARGE_TEST_LARGE_WEIGHTS 0u

#include "FreeRTOS.h"
#include "task.h"

#define FILE_BYTES (4u << 20)
#define TAG_OK UINT64_C(0x4c4152474f4b)         /* "LARGOK" */
#define TAG_FAILED UINT64_C(0x4c415247464c)     /* "LARGFL" */
#define TAG_MISMATCH UINT64_C(0x4c4152474d4d)   /* "LARGMM" */
#define CAPTURE_FRAMES 4096u
#define CAPTURE_BYTES (2u * CAPTURE_FRAMES)
#define REPLAY_FRAMES 2048u                     /* the whole 4,096-byte input region */

/* Mode 3: an application task whose affinity includes the service core runs at priority 1 at most, whatever it asks
 * (include/os_space.h os_space_placed_priority): at creation, when moved there, and when tagged after creation. Two of
 * them then spin on core 0 without yielding, which at 5 would starve the OS's tasks there. */
#define TAG_CAP UINT64_C(0x4c4152474350)        /* "LARGCP" */
static StaticTask_t spinner_state[3];
static StackType_t spinner_stack[3][512];
static void spinner(void *unused)
{
    (void)unused;
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (volatile uint64_t n = 0;; ++n) {}
}
static void capped(const struct ss_grant *grant)
{
    const UBaseType_t main_core = (UBaseType_t)1 << grant->main_core;
    uint64_t seen[7] = {TAG_CAP};
    TaskHandle_t t[3];
    for (unsigned i = 0; i < 3; ++i) {
        t[i] = xTaskCreateStaticAffinitySet(spinner, "spin", 512, NULL, 5, spinner_stack[i], &spinner_state[i],
                                            i ? main_core : 1u);
        if (!t[i]) ss_fail(0xe07);
    }
    seen[1] = uxTaskPriorityGet(t[0]);          /* created on core 0: 1 */
    seen[2] = uxTaskPriorityGet(t[1]);          /* on the main task's core, blocked: 5 */
    vTaskCoreAffinitySet(t[1], 1u);
    seen[3] = uxTaskPriorityGet(t[1]);          /* moved to core 0: 1 */
    vTaskSetApplicationTaskTag(t[2], 0);        /* an OS task now */
    vTaskCoreAffinitySet(t[2], 1u);
    seen[4] = uxTaskPriorityGet(t[2]);          /* an OS task on core 0 keeps 5 */
    ss_large_attach(t[2]);
    seen[5] = uxTaskPriorityGet(t[2]);          /* tagged again: 1 */
    xTaskNotifyGive(t[0]);
    xTaskNotifyGive(t[1]);
    vTaskDelay(20);                             /* two spin on core 0 */
    seen[6] = 2;
    ss_finish(seen, sizeof(seen));
}

static void intruder(void *unused)
{
    (void)unused;
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);   /* until the creator has taken it out of the space */
    (void)*region;                                /* no application space: a permission fault at EL0 */
    ss_fail(0xe02);                               /* never reached */
}

void large_test_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void large_test_main(const struct ss_grant *grant)
{
    const uint64_t *input = (const uint64_t *)grant->regions[LARGE_TEST_REGION_INPUT].base;
    uint64_t mode = input[0], expected = input[1];
    static const struct ss_audio_format format = {16000, 1, 16, 1, CAPTURE_FRAMES};
    void *pcm;
    size_t pcm_bytes;
    if (ss_capture_open(&format) != 1) ss_fail(0xe03);
    if (!ss_capture_replay_open(LARGE_TEST_REGION_INPUT, 0, REPLAY_FRAMES, 0)) ss_fail(0xe05);
    if (ss_capture(1, &pcm, &pcm_bytes) != 1 || pcm_bytes != 2u * REPLAY_FRAMES ||
        ((const uint64_t *)pcm)[0] != mode || ((const uint64_t *)pcm)[1] != expected) ss_fail(0xe06);
    volatile uint8_t *capture = (uint8_t *)pcm - SS_CAPTURE_HEADROOM;
    capture[0] = 0x5a; capture[SS_CAPTURE_HEADROOM + CAPTURE_BYTES - 1] = 0xa5;
    if (capture[0] != 0x5a || capture[SS_CAPTURE_HEADROOM + CAPTURE_BYTES - 1] != 0xa5) ss_fail(0xe04);
    int ready = ss_large_wait(LARGE_TEST_LARGE_WEIGHTS, 8000000);
    struct ss_large_status status;
    ss_large_status(LARGE_TEST_LARGE_WEIGHTS, &status);
    if (ready != 1) {
        const uint64_t failed[2] = {TAG_FAILED, status.error};
        ss_finish(failed, sizeof(failed));
    }
    size_t bytes;
    volatile const uint64_t *p = ss_large_base(LARGE_TEST_LARGE_WEIGHTS, &bytes);
    if (!p || bytes != (1u << 30) || status.loaded != FILE_BYTES || status.total != FILE_BYTES) ss_fail(0xe01);
    if (mode == 3) capped(grant);
    uint64_t fold = 0;
    for (size_t i = 0; i < FILE_BYTES / 8; ++i) fold ^= p[i];
    if (fold != expected) {
        const uint64_t bad[2] = {TAG_MISMATCH, fold};
        ss_finish(bad, sizeof(bad));
    }
    const uint64_t ok[2] = {TAG_OK, fold};
    ss_finish(ok, sizeof(ok));
}
