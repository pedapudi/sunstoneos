/* Memory while the application runs: ss_memory_acquire and ss_memory_release (include/sunstone_app.h,
 * docs/designs/application-memory-layout.md).
 *
 * The application runs at EL1 in the kernel's table, so each call does its work on the calling task (apps/os/large.c):
 * the ledger's metadata, the zeroing through the kernel's mapping and, for memory the GPU writes, the read-only CPU
 * mapping. The zeroing is the caller's own work, on its own core; large.c reports it as the main task's progress. Once a
 * stop has begun, new memory is refused, as every other start of work is. */
#include "FreeRTOS.h"
#include "task.h"
#include "os.h"
#include "application.h"
#include "cpu-return.h"
#include "sunstone_app.h"
#include "umem.h"

static int status_of(int umem)
{
    switch (umem) {
    case UMEM_OK: return SS_MEMORY_OK;
    case UMEM_INVALID: return SS_MEMORY_INVALID;
    case UMEM_NO_SPACE: case UMEM_NO_META: return SS_MEMORY_NO_SPACE;
    case UMEM_NOT_OWNED: case UMEM_STALE: return SS_MEMORY_NOT_OWNED;
    case UMEM_BUSY: return SS_MEMORY_BUSY;
    default: return SS_MEMORY_FAILED;
    }
}
static int stopping(void) { return os_stop_requested(); }
void *os_memory_shared_acquire(size_t bytes)
{
    uint64_t base;
    return !stopping() && os_large_shared_acquire(bytes, &base) == UMEM_OK ? (void *)(uintptr_t)base : NULL;
}
void os_memory_shared_release(void *base) { (void)os_large_shared_release((uintptr_t)base); }
int sunstone_memory_acquire_measured(uint64_t bytes, unsigned access, void **base, struct os_memory_prepare_times *times)
{
    if (!base) return SS_MEMORY_INVALID;
    if (stopping()) return SS_MEMORY_FAILED;
    uint64_t address;
    const int status = status_of(os_large_acquire(bytes, access, 0, &address, times));
    if (status == SS_MEMORY_OK) *base = (void *)(uintptr_t)address;
    return status;
}
int ss_memory_acquire(uint64_t bytes, unsigned access, void **base)
{ return sunstone_memory_acquire_measured(bytes, access, base, NULL); }
int ss_memory_release(void *base)
{ return stopping() ? SS_MEMORY_FAILED : status_of(os_large_release((uintptr_t)base, 0)); }
/* A device class's memory for the application (apps/os/application.h): a capture buffer, a serial ring, a USB input queue.
 * The class holds it from its open to its close, so ss_memory_release refuses it. */
int os_memory_held_acquire(uint64_t bytes, unsigned access, void **base)
{ return os_memory_device_acquire(bytes, access, 0, base); }
int os_memory_device_acquire(uint64_t bytes, unsigned access, uint32_t devices, void **base)
{
    if (!base) return SS_MEMORY_INVALID;
    if (stopping()) return SS_MEMORY_FAILED;
    uint64_t address;
    const int status = status_of(os_large_acquire_held(bytes, access, devices, &address));
    if (status == SS_MEMORY_OK) *base = (void *)(uintptr_t)address;
    return status;
}
int os_memory_held_release(void *base)
{ return stopping() ? SS_MEMORY_FAILED : status_of(os_large_release((uintptr_t)base, 1)); }
/* Grow the C library's heap with read-write memory, at its end if free or above it. The allocator lock serializes
 * calls from sbrk. */
int runtime_heap_grow(uintptr_t end, size_t bytes, uintptr_t *base)
{
    if (!base || stopping()) return 0;
    uint64_t address;
    if (os_large_acquire(bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, end, &address, NULL) != UMEM_OK) return 0;
    *base = (uintptr_t)address;
    return 1;
}
