#include "FreeRTOS.h"
#include "task.h"
#include "platform.h"
#include "runtime.h"
#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <string.h>

/* Formatting also links syscall tables in images without a console. */
extern void platform_puts(const char *text) __attribute__((weak));

extern char __heap_start[], __heap_end[];
/* The heap's current extent: the linked heap, then memory that runtime_heap_grow() took. */
static uintptr_t heap_low, heap_high, heap_break;
static _Atomic size_t heap_peak;
/* Beyond the linked heap the heap grows from the OS's memory ledger (apps/os/memory.c defines this; other images link no
 * definition). It takes bytes, zeroed, preferably at end so that the heap stays one extent; it returns 0 when it cannot.
 * Memory at a higher address that is not contiguous is the C library allocator's "foreign sbrk" case, which it handles;
 * memory below the current end it cannot use. */
extern int runtime_heap_grow(uintptr_t end, size_t bytes, uintptr_t *base) __attribute__((weak));

size_t runtime_heap_peak(void) { return atomic_load_explicit(&heap_peak,memory_order_relaxed); }

// The allocator serializes calls to _sbrk through these recursive locks.
// This port currently schedules tasks on one CPU; it does not permit ISR allocation.
#ifndef SUNSTONE_SMP_NEWLIB
void __malloc_lock(struct _reent *context)
{
    (void)context;
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        vTaskSuspendAll();
}

void __malloc_unlock(struct _reent *context)
{
    (void)context;
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
        (void)xTaskResumeAll();
}
#endif

static void *adjust_heap(struct _reent *context, ptrdiff_t change)
{
    if (!heap_low) {
        heap_low = (uintptr_t)__heap_start;
        heap_high = (uintptr_t)__heap_end;
    }
    if (!heap_break) heap_break = heap_low;
    uintptr_t magnitude = change < 0 ? (uintptr_t)(-(change + 1)) + 1 : (uintptr_t)change;
    if (change > 0 && magnitude > heap_high - heap_break && runtime_heap_grow) {
        /* The ledger's unit is a page. The heap grows by at least a quarter of its size, so that growing to any size makes a
         * number of ledger extents and calls that grows with the logarithm of the size, not with the size. */
        const size_t page = 4096, quarter = (heap_high - heap_low) / 4;
        const size_t asked = magnitude > quarter ? magnitude : quarter;
        const size_t bytes = (asked + page - 1) & ~(page - 1);
        uintptr_t base = 0;
        if (bytes >= magnitude && runtime_heap_grow(heap_high, bytes, &base) && base >= heap_high) {
            if (base == heap_high) heap_high += bytes;
            else { heap_low = heap_break = base; heap_high = base + bytes; }
        }
    }
    uintptr_t previous = heap_break;
    if ((change >= 0 && magnitude > heap_high - heap_break) ||
        (change < 0 && magnitude > heap_break - heap_low)) {
        context->_errno = ENOMEM;
        return (void *)-1;
    }
    heap_break = change < 0 ? heap_break - magnitude : heap_break + magnitude;
    size_t used = heap_break - heap_low;
    if (used > runtime_heap_peak()) atomic_store_explicit(&heap_peak,used,memory_order_relaxed);
    return (void *)previous;
}
void *_sbrk(ptrdiff_t change) { return adjust_heap(_REENT, change); }
#ifdef SUNSTONE_SMP_NEWLIB
void *_sbrk_r(struct _reent *context, ptrdiff_t change) { return adjust_heap(context, change); }
#endif

ssize_t _write(int descriptor, const void *buffer, size_t count)
{
    if (descriptor != 1 && descriptor != 2) {
        errno = EBADF;
        return -1;
    }
    if (!count) return 0;
    if (!platform_puts) { errno = ENOSYS; return -1; }
    const char *text = buffer;
    for (size_t i = 0; i < count; ++i) {
        char character[2] = {text[i], 0};
        platform_puts(character);
    }
    return (ssize_t)count;
}

int _fstat(int descriptor, struct stat *info)
{
    if (descriptor != 1 && descriptor != 2) { errno = EBADF; return -1; }
    memset(info, 0, sizeof(*info));
    info->st_mode = S_IFCHR;
    return 0;
}
int _isatty(int descriptor)
{
    if (descriptor == 1 || descriptor == 2) return 1;
    errno = EBADF;
    return 0;
}
// No platform-specific finalizers; normal C++ destruction uses __cxa_atexit.
void _fini(void) {}

int _close(int descriptor) { (void)descriptor; errno = EBADF; return -1; }
ssize_t _read(int descriptor, void *buffer, size_t count)
{
    (void)descriptor; (void)buffer; (void)count;
    errno = ENOSYS;
    return -1;
}
off_t _lseek(int descriptor, off_t offset, int whence)
{
    (void)descriptor; (void)offset; (void)whence;
    errno = ESPIPE;
    return -1;
}
int _getpid(void) { return 1; }
int _kill(int process, int signal)
{
    (void)process; (void)signal; errno = ENOSYS; return -1;
}
_Noreturn void _exit(int status) { platform_exit((unsigned)status); }

void runtime_init(void)
{
    extern void (*__init_array_start[])(void), (*__init_array_end[])(void);
    for (void (**entry)(void) = __init_array_start; entry != __init_array_end; ++entry)
        (*entry)();
}
