#ifndef SUNSTONE_OS_OWNER_MEMORY_H
#define SUNSTONE_OS_OWNER_MEMORY_H
/* The memory of a device owner (the NPU runtime, the capture buffer, the USB service), taken from the unified
 * ledger when the owner starts or its service is opened (docs/designs/unified-memory.md, "Device owners"). Every size
 * comes from the open's arguments or the built image; no owner keeps a static pool. The memory is kernel-owned: no owner
 * gives it back until its device mapping and all DMA references have retired.
 *
 * Attributes:
 *   OS_MEMORY_CACHED    Normal write-back (the default).
 *   OS_MEMORY_DEVICE    Normal non-cacheable, for rings a device writes while the CPU polls. The ledger serves it from a
 *                       non-cacheable chunk, converting a wholly free chunk through its convert_chunk hook.
 * Every task, the application's among them, runs at EL1 in the kernel's table, which maps the ledger's DRAM read-write,
 * so the application reads and writes this memory where its owner hands it a pointer. */
#include "umem.h"
#include <stdint.h>
#include <string.h>

/* Memory a device class takes for the application at open (a serial ring, a capture buffer, the USB input queue), from any
 * task (apps/os/memory.c). The access is SS_MEMORY_READ, or with SS_MEMORY_WRITE. The extent is zeroed and rounded to whole pages.
 * ss_memory_release refuses it; only os_memory_held_release gives it back. Both return an
 * SS_MEMORY_ status. */
int os_memory_held_acquire(uint64_t bytes, unsigned access, void **base);
/* The same for memory a device reaches as well: devices (UMEM_DEV_*) names them, and the ledger places the extent within
 * every named device's physical address limit and alignment rule (kernel/umem/umem.c).
 * The NPU pool also starts on a runtime group boundary. */
int os_memory_device_acquire(uint64_t bytes, unsigned access, uint32_t devices, void **base);
int os_memory_held_release(void *base);

enum { OS_MEMORY_CACHED = 0, OS_MEMORY_DEVICE = 1u << 0 };
#define OS_MEMORY_ATTRIBUTES OS_MEMORY_DEVICE

/* Take zeroed memory of at least bytes, aligned to align (a power of two; 0 is a page), from ledger. Returns its address, or
 * null when the request is malformed or the ledger cannot serve it. */
static inline void *os_owner_memory_from_below(struct umem *ledger, uint64_t bytes, uint64_t align,
                                              unsigned attributes, uint64_t physical_limit)
{
    if (!ledger || !bytes || (attributes & ~(unsigned)OS_MEMORY_ATTRIBUTES) || (align & (align - 1)) || bytes > (UINT64_C(1) << 40))
        return 0;
    if (align < UMEM_PAGE) align = UMEM_PAGE;
    const struct umem_request r = {.bytes = (bytes + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1), .align = align,
                                   .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW,
                                   .policy = attributes & OS_MEMORY_DEVICE ? UMEM_NC : UMEM_WB,
                                   .phys_max = physical_limit};
    struct umem_buf b;
    if (umem_alloc(ledger, &r, &b) != UMEM_OK) return 0;
    /* Every byte: owners start from zeroed memory. */
    memset((void *)(uintptr_t)b.base, 0, (size_t)b.bytes);
    return (void *)(uintptr_t)b.base;
}
static inline void *os_owner_memory_from(struct umem *ledger, uint64_t bytes, uint64_t align, unsigned attributes)
{ return os_owner_memory_from_below(ledger, bytes, align, attributes, 0); }
/* The same from the OS's ledger (apps/os/large.c), which the first request prepares. */
void *os_owner_memory(uint64_t bytes, uint64_t align, unsigned attributes);
/* The same request with an exclusive physical limit from the device's DMA reach. */
void *os_owner_memory_below(uint64_t bytes, uint64_t align, unsigned attributes, uint64_t physical_limit);
/* Return a private owner extent after retiring every DMA reference and unmapping it. */
int os_owner_private_memory_release(void *memory);

/* Storage, SSH and console callbacks. The owner allocator clears the entire extent.
 * Wipe keys and session data before the ledger can reuse the pages. */
static inline void *os_owner_zalloc(void *ctx, size_t bytes)
{
    (void)ctx;
    return os_owner_memory(bytes, 0, OS_MEMORY_CACHED);
}
static inline void os_owner_wipe_release(void *ctx, void *memory, size_t bytes)
{
    (void)ctx;
    if (!memory) return;
    volatile uint8_t *p = memory;
    while (bytes--) *p++ = 0;
    (void)os_owner_private_memory_release(memory);
}

/* The scheduler's task storage, before application admission: the memory tasks can use, a virtual interval for the
 * largest layout, and zeroed pages mapped under part of it as the task count grows. */
uint64_t os_scheduler_owner_bound(void);
void *os_scheduler_owner_reserve(uint64_t bytes);
int os_scheduler_owner_commit(void *memory, uint64_t bytes);
#endif
