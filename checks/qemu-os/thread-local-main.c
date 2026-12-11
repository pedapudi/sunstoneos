/* Test application of checks/qemu-os-boot.py: C11 thread_local in two EL0
 * tasks on one core. Each task has its own copy of the image's thread-local
 * block, made at task creation from the .tdata and .tbss template, and the
 * port keeps the task's TPIDR_EL0 across switches (freertos-smp-asm.patch).
 *
 * The peer runs at a higher priority and sleeps one tick per round, so the
 * tick interrupt switches from the main task to the peer and the peer's
 * vTaskDelay switches back: both switch paths run every round. Each task
 * writes its own pattern into its block and checks, after every switch, that
 * the pattern is still there and that the other task's never appears.
 *
 * The result: the failure count, the rounds the peer ran, and both thread
 * pointers. */
#include "sunstone_app.h"
#include "sunstone_task_capacity.h"
#include "FreeRTOS.h"
#include "task.h"
#include <stdint.h>
#include <string.h>

void thread_local_main(const struct ss_grant *grant);
void thread_local_init(void);

#ifdef QEMU_TLS_ZERO_ONLY
#define INITIAL UINT64_C(0)
#else
#define INITIAL UINT64_C(0x5453544c494e4954)
#endif
#define ROUNDS 200u
#define BLOCK_BYTES 192u

/* Initialised: copied from .tdata. */
static _Thread_local uint64_t value = INITIAL;
/* Zeroed and aligned beyond the 16-byte thread control block: from .tbss. */
static _Thread_local uint8_t block[BLOCK_BYTES] __attribute__((aligned(64)));

static StackType_t peer_stack[2048] __attribute__((aligned(16)));
static StaticTask_t peer_state;
SS_LINKED_TASKS(peer, peer_state);
static volatile uint32_t peer_rounds, peer_done;
static volatile uint32_t failures;
static volatile uint64_t peer_pointer;

static uint64_t thread_pointer(void)
{
    uint64_t pointer;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(pointer));
    return pointer;
}

/* The fresh block holds the template, and its variables lie in the task's own
 * block above its thread pointer. */
static void check_fresh(void)
{
    const uint64_t pointer = thread_pointer();
    const uintptr_t first = (uintptr_t)&value, last = (uintptr_t)&block[BLOCK_BYTES - 1];
    if (!pointer || (pointer & 63u) || value != INITIAL || ((uintptr_t)block & 63u)) ++failures;
    if (first < pointer + 16u || last >= pointer + 4096u) ++failures;
    for (unsigned i = 0; i < BLOCK_BYTES; ++i) if (block[i]) ++failures;
}

static void fill(uint8_t pattern)
{
    value = pattern;
    memset(block, pattern, sizeof(block));
}

static int holds(uint8_t pattern)
{
    if (value != pattern) return 0;
    for (unsigned i = 0; i < BLOCK_BYTES; ++i) if (block[i] != pattern) return 0;
    return 1;
}

static void peer(void *unused)
{
    (void)unused;
    check_fresh();
    peer_pointer = thread_pointer();
    fill(0xb2);
    for (unsigned round = 0; round < ROUNDS; ++round) {
        vTaskDelay(1);
        if (!holds(0xb2)) ++failures;
        peer_rounds = round + 1u;
    }
    peer_done = 1;
    vTaskSuspend(NULL);
}

void thread_local_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}

void thread_local_main(const struct ss_grant *grant)
{
    (void)grant;
    check_fresh();
    fill(0xa1);
    if (!xTaskCreateStaticAffinitySet(peer, "tls-peer", sizeof(peer_stack) / sizeof(peer_stack[0]), NULL, 3,
                                      peer_stack, &peer_state, SS_CORE(2)))
        ss_fail(0x7101);
    /* The peer preempts this loop at every tick it wakes on. */
    while (!peer_done) if (!holds(0xa1)) ++failures;
    if (!holds(0xa1)) ++failures;
    const uintptr_t stack = (uintptr_t)peer_stack;
    if (peer_pointer < stack || peer_pointer >= stack + sizeof(peer_stack)) ++failures;
    const uint64_t result[] = {failures, peer_rounds, thread_pointer(), peer_pointer, (uintptr_t)&value};
    ss_finish(result, sizeof(result));
}
