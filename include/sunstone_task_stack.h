#ifndef SUNSTONE_TASK_STACK_H
#define SUNSTONE_TASK_STACK_H

#include <stdint.h>

/* Reserve a permanent OS task stack above an invalid page. Call from EL1
 * before making the task runnable. The depth is in AArch64 stack words. */
void *os_guarded_task_stack(uint32_t words);

/* The native post-link check resolves this pointer in the image. Zero in
 * the measured word preserves the declaration while its graph is incomplete. */
struct os_task_stack_bound {
    void (*entry)(void *);
    uint32_t declared_words;
    uint32_t measured_words;
};

#ifdef SUNSTONE_A733_OS
#define OS_TASK_STACK_SECTION __attribute__((section("sunstone_os_task_stacks")))
#else
#define OS_TASK_STACK_SECTION
#endif
#define OS_TASK_STACK_BOUND(entry, words) {entry, words, 0}

static inline uint32_t os_task_stack_bound_words(const struct os_task_stack_bound *bound)
{
    const uint32_t measured = *(const volatile uint32_t *)&bound->measured_words;
    return measured ? measured : bound->declared_words;
}

#define OS_TASK_STACK_WORDS(entry, words) ({ \
    static const struct os_task_stack_bound bound OS_TASK_STACK_SECTION = OS_TASK_STACK_BOUND(entry, words); \
    os_task_stack_bound_words(&bound); \
})

#endif
