#ifndef SUNSTONE_OS_SPACE_H
#define SUNSTONE_OS_SPACE_H
/* The application's tasks in the OS image's one address space (docs/memory-protection.md).
 *
 * Every task runs at EL1 in the kernel's translation table. A task's tag (pxTaskTag) marks it as the application's: the
 * kernel places a tagged task below the service tasks on a service core and gives an untagged task created without an
 * affinity the service cores (below). A task takes its creator's tag, so every task the application creates, directly or
 * through other tasks, is the application's; a task created from the application's init hook, before any task runs,
 * takes the application's tag (os_space_application_tag). OS services create their tasks from boot code or from their
 * own untagged tasks. */
#include <stdint.h>
#include "a733_rt_partition.h"
/* The live kernel level-1 entries for slots 0 to 15. OS platforms read through
 * their protected EL1 table alias; the monitor's identity view remains invalid.
 * Every slot from 16 up is zero. */
#define OS_KERNEL_L1_HEAD 16
void os_kernel_l1_head(uint64_t out[OS_KERNEL_L1_HEAD]);
/* The 512 live level-2 entries of level-1 slot 1 (0x40000000 to 0x80000000), copied the same way, so that the ledger can
 * find the blocks it owns there (apps/os/large.c usable_ranges). */
#define OS_KERNEL_L2_ENTRIES 512
void os_kernel_l2_slot1(uint64_t out[OS_KERNEL_L2_ENTRIES]);
/* The main task's stack when the OS took it from the application memory ledger with an unmapped guard block below it
 * (apps/os/large.c), or null when the image keeps its static stack. */
void *os_large_main_stack(void);
/* OS creation carries the chosen tag on the creator's stack through allocation and blocking. A pointer to a null tag
 * explicitly selects an OS task. A null pointer means a direct FreeRTOS call takes its creator's tag, or the application's
 * while the application's init hook runs. The scheduler assigns the tag before publishing the TCB. */
extern volatile uint8_t os_space_app_init_active;
extern const uint64_t os_space_application_tag;
/* A stop suspends every application task without its cooperation (kernel/scheduler/freertos.c): the number its owner
 * CPU has not yet stopped, 0 once none runs or waits. */
unsigned os_space_stop_application(void);
/* An OS lock that is not a kernel mutex and that application tasks take inside an OS call: the calling task counts +1
 * before it tries the lock and -1 after it has released it and woken its waiters, or failed to take it. The stop above
 * leaves a task with a count to run, so it never suspends the holder of a lock an OS task waits for. */
void os_space_lock_count(int change);
/* A mutex that an application task created is the application's own: no OS task waits for it, and its holder may wait for
 * a task the stop has already suspended. These kernel hooks mark it when it is created (kernel/scheduler queue.c
 * ucApplication) and take it out of its holder's count. OS code that creates a mutex from an application task counts an
 * OS lock meanwhile (apps/os/os-mutex.h), and the mutex is then the OS's. */
unsigned char os_space_application_creates(void);
#define traceQUEUE_CREATE(queue) ((queue)->ucApplication = 0)
#define traceCREATE_MUTEX(queue) ((queue)->ucApplication = os_space_application_creates())
#define traceQUEUE_RECEIVE(queue) do { if ((queue)->ucApplication) os_space_lock_count(-1); } while (0)
#define traceQUEUE_SEND(queue) \
    do { if ((queue)->ucApplication && (queue)->u.xSemaphore.xMutexHolder) os_space_lock_count(1); } while (0)
#define os_space_assign(creator, created, requested) \
    do { const void *const *selected_space = (requested); \
         if (selected_space) \
             (created)->pxTaskTag = (__typeof__((created)->pxTaskTag))*selected_space; \
         else if ((creator)) { \
             if (!(created)->pxTaskTag) (created)->pxTaskTag = (creator)->pxTaskTag; \
         } else if (os_space_app_init_active) \
             (created)->pxTaskTag = (__typeof__((created)->pxTaskTag))&os_space_application_tag; } while (0)
#define os_space_inherit(creator, created) os_space_assign((creator), (created), 0)
/* Every OS owner runs at priority 2 or above (apps/os/os-services.h). The kernel caps the base priority of every
 * tagged (application) task at OS_SPACE_APPLICATION_PRIORITY (1) on every core, at creation and at every priority or
 * affinity change, so an application task cannot outrank or starve an OS owner on core 0, the elastic A55 pool or any
 * other core. A donated priority (an OS task waiting on a mutex the application holds) is kept. */
#define OS_SPACE_APPLICATION_PRIORITY 1u
#define OS_SPACE_SERVICE_CORE_PRIORITY OS_SPACE_APPLICATION_PRIORITY
static inline unsigned os_space_placed_priority(const void *space, unsigned priority, uint64_t affinity,
                                                uint64_t service_mask)
{
    (void)affinity;
    (void)service_mask;
    return space && priority > OS_SPACE_APPLICATION_PRIORITY ? OS_SPACE_APPLICATION_PRIORITY : priority;
}
/* Application placement admission: non-empty core mask within 0..7, never straddling declared reserved real-time
 * cores (ss_rt_cores) and bulk cores. Without a valid ss_rt_cores declaration, rt_mask is 0 (no core is reserved). */
static inline int os_space_affinity_allowed(uint32_t affinity, uint32_t rt_mask)
{
    if (!affinity || (affinity & ~0xffu)) return 0;
    if ((affinity & rt_mask) && (affinity & ~rt_mask)) return 0;
    return 1;
}
static inline unsigned os_space_affinity(const void *space)
{ return space ? a733_rt_effective_app_mask() : a733_rt_effective_service_mask(); }
/* The tag as os_space_assign gives it: the creator's, or the application's while its init hook runs. */
#define os_space_default_affinity(creator) \
    os_space_affinity((creator) ? (const void *)(creator)->pxTaskTag : \
        os_space_app_init_active ? (const void *)&os_space_application_tag : 0)
#endif
