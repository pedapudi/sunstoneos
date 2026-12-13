#ifndef SUNSTONE_OS_SPACE_H
#define SUNSTONE_OS_SPACE_H
/* Per-application address spaces at the task switch (docs/designs/large-app-regions.md).
 *
 * traceTASK_SWITCHED_IN() runs inside the context switch with interrupts masked, so this is the least that can
 * be done there: compare the core's TTBR0 with the incoming task's and write it when they differ. The task
 * carries its space's TTBR0 value in its application tag; an untagged task runs in the kernel's table. Every
 * upper-memory entry carries an ASID (nG), so no TLB maintenance is needed. No barrier follows the write:
 * the kernel's own mappings are identical in every space, and the exception return that resumes the task is a
 * context synchronization event, after which the new table applies to the task's EL0 accesses.
 *
 * Until a space is installed os_space_active is zero and the hook is one load and one branch. */
#include <stdint.h>
#include "a733_rt_partition.h"
extern uint64_t os_space_kernel_ttbr;      /* the table every core installed at boot (ASID 0) */
extern uint8_t os_space_active;
/* The live kernel level-1 entries for slots 0 to 15. OS platforms read through
 * their protected EL1 table alias; the monitor's identity view remains invalid.
 * Every slot from 16 up is zero. */
#define OS_KERNEL_L1_HEAD 16
void os_kernel_l1_head(uint64_t out[OS_KERNEL_L1_HEAD]);
/* The 512 live level-2 entries of level-1 slot 1 (0x40000000 to 0x80000000), copied the same way, so that a space can own
 * blocks above the 128 MiB that EL0 reaches in every space (app_space_build_tables). */
#define OS_KERNEL_L2_ENTRIES 512
void os_kernel_l2_slot1(uint64_t out[OS_KERNEL_L2_ENTRIES]);
/* The main task's stack when the OS took it from the application memory ledger with an unmapped guard block below it
 * (apps/os/large.c), or null when the image keeps its static stack. */
void *os_large_main_stack(void);
static inline void os_space_switch_in(const void *tag)
{
    if (!os_space_active) return;
    uint64_t want = tag ? *(const uint64_t *)tag : os_space_kernel_ttbr, have;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(have));
    if (have != want) __asm__ volatile("msr ttbr0_el1, %0" :: "r"(want) : "memory");
}

/* For an interrupt that must write to an allocation mapped read-only in an
 * application space. Mask nested IRQs while the translation base differs
 * from the interrupted task's. An ISB makes each change effective within
 * the handler. Restore both before notifying the scheduler. */
struct os_space_irq_state { uint64_t ttbr, daif; };

static inline struct os_space_irq_state os_space_enter_kernel(void)
{
    if (!os_space_active) return (struct os_space_irq_state){0};
    uint64_t saved;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(saved));
    const uint64_t kernel = os_space_kernel_ttbr;
    if (saved == kernel) return (struct os_space_irq_state){0};
    uint64_t daif;
    __asm__ volatile("mrs %0, daif\n msr daifset, #2\n msr ttbr0_el1, %1\n isb"
                     : "=&r"(daif) : "r"(kernel) : "memory");
    return (struct os_space_irq_state){saved, daif};
}

static inline void os_space_leave_kernel(struct os_space_irq_state saved)
{
    if (saved.ttbr)
        __asm__ volatile("msr ttbr0_el1, %0\n isb\n msr daif, %1"
                         :: "r"(saved.ttbr), "r"(saved.daif) : "memory");
}

/* OS creation carries the chosen address space on the creator's stack through
 * allocation and blocking. A pointer to a null tag explicitly selects the
 * kernel table. A null pointer means a direct FreeRTOS call inherits its
 * creator's tag. The scheduler assigns the tag before publishing the TCB. */
#define OS_SPACE_REFUSED 0x7a1u
extern volatile uint8_t os_space_app_init_active;
void os_space_refuse_create(void);
#define os_space_assign(creator, created, requested) \
    do { const void *const *selected_space = (requested); \
         if (selected_space) \
             (created)->pxTaskTag = (__typeof__((created)->pxTaskTag))*selected_space; \
         else if ((creator)) { \
             if (!(created)->pxTaskTag) (created)->pxTaskTag = (creator)->pxTaskTag; \
         } else if (os_space_app_init_active) \
             os_space_refuse_create(); } while (0)
#define os_space_inherit(creator, created) os_space_assign((creator), (created), 0)
/* An application task may run on a service core only below every service task there: the stop chain (the USB0 owner and
 * the supervisor at 4, the PMIC owner at 3, apps/os/main.patch), the thermal owner (4) and the SD owner and the USB0
 * console (2) are then never starved by application work. The kernel lowers the base priority of a tagged task whose
 * affinity includes a service core to OS_SPACE_SERVICE_CORE_PRIORITY at creation and at every priority or affinity
 * change. The whole mask counts, not the core the task runs on now: the scheduler may move a task to any core of its
 * mask. A donated priority (a service task waiting on a mutex the application holds) is kept: the service task waits on
 * the application either way, and the donation shortens that wait. Priority 1 while the SD owner is at 2. */
#define OS_SPACE_SERVICE_CORE_PRIORITY 1u
static inline unsigned os_space_placed_priority(const void *space, unsigned priority, uint64_t affinity,
                                                uint64_t service_mask)
{
    return space && (affinity & service_mask) && priority > OS_SPACE_SERVICE_CORE_PRIORITY ?
        OS_SPACE_SERVICE_CORE_PRIORITY : priority;
}
static inline unsigned os_space_affinity(const void *space)
{ return space ? a733_rt_effective_app_mask() : a733_rt_effective_service_mask(); }
#define os_space_default_affinity(creator) \
    os_space_affinity((creator) ? (const void *)(creator)->pxTaskTag : 0)
#endif
