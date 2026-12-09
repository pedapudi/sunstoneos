/* Test application of checks/qemu-os-boot.py for the start-up order of the heap (docs/designs/application-memory-layout.md,
 * step 2b). A static constructor takes 1024 bytes from sbrk before the scheduler runs, where the ledger cannot serve a
 * request. The linked heap holds it, zeroed, at the heap's start, and the main task's own first block follows it.
 * Result {tag, constructor block, 1 if it was not zero, first block of the main task, heap peak, linked heap start}. */
#include "sunstone_app.h"

void heap_test_main(const struct ss_grant *grant);
void heap_test_init(void);

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/reent.h>
#include <sys/types.h>

extern void *_sbrk(ptrdiff_t change);
extern size_t runtime_heap_peak(void);
static struct _reent test_reent;
struct _reent *_impure_ptr = &test_reent;
/* The C library is not linked into the virtual board: the references that SUNSTONE_NEWLIB adds are met here. */
void _reclaim_reent(struct _reent *context) { (void)context; }
FILE __sf[3];   /* the per-task reentrancy initialization of the kernel under SUNSTONE_NEWLIB names it */

extern char __heap_start[];
static void *constructor_block;
static unsigned constructor_dirty;
__attribute__((constructor)) static void take_early(void)
{
    constructor_block = _sbrk(1024);
    if (constructor_block == (void *)-1) return;
    for (unsigned i = 0; i < 1024; ++i) constructor_dirty |= ((volatile uint8_t *)constructor_block)[i];
    memset(constructor_block, 0xa5, 1024);
}

void heap_test_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

void heap_test_main(const struct ss_grant *grant)
{
    (void)grant;
    void *own = _sbrk(1024);
    const uint64_t result[6] = {UINT64_C(0x4354524f48454150), (uintptr_t)constructor_block, constructor_dirty,
                                (uintptr_t)own, runtime_heap_peak(), (uintptr_t)__heap_start};
    ss_finish(result, sizeof result);
}
