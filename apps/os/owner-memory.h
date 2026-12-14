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
 *   OS_MEMORY_EL0_READ  readable by the application's tasks: the application's tables map it read-only.
 *   OS_MEMORY_EL0_WRITE readable and writable by the application's tasks.
 * Without an EL0 attribute only EL1 reaches the memory: the kernel's tables map the ledger's DRAM at EL1 alone and no
 * application's tables map a kernel extent without EL0 access. An application's tables map whole 2 MiB blocks, so an
 * EL0-visible request is rounded to 2 MiB blocks on a block boundary; it must be made before the scheduler starts, before
 * the application's tables are built (os_large_prepare; os_owner_memory refuses it later). A request without an EL0
 * attribute is served at any time, from any task. A device class that the application opens later takes its EL0-visible memory
 * with os_memory_held_acquire instead. */
#include "umem.h"
#include <stdint.h>
#include <string.h>

/* Memory a device class takes for the application at open (a serial ring, a capture buffer, the USB input queue), from any
 * task: the request waits for the memory service, which maps the extent in the application's space with the CPU access
 * given (SS_MEMORY_READ, or with SS_MEMORY_WRITE) and invalidates its TLB entries once (apps/os/memory.c). The extent is
 * whole 2 MiB blocks, zeroed. ss_memory_release refuses it; only os_memory_held_release gives it back. Both return an
 * SS_MEMORY_ status. */
int os_memory_held_acquire(uint64_t bytes, unsigned access, void **base);
/* The same for memory a device reaches as well: devices (UMEM_DEV_*) names them, and the ledger places the extent within
 * every named device's physical address limit and alignment rule (kernel/umem/umem.c). */
int os_memory_device_acquire(uint64_t bytes, unsigned access, uint32_t devices, void **base);
int os_memory_held_release(void *base);

enum { OS_MEMORY_CACHED = 0, OS_MEMORY_DEVICE = 1u << 0, OS_MEMORY_EL0_READ = 1u << 1, OS_MEMORY_EL0_WRITE = 1u << 2 };
#define OS_MEMORY_ATTRIBUTES (OS_MEMORY_DEVICE | OS_MEMORY_EL0_READ | OS_MEMORY_EL0_WRITE)
#define OS_MEMORY_EL0_BLOCK UINT64_C(0x200000)

/* Take zeroed memory of at least bytes, aligned to align (a power of two; 0 is a page), from ledger. Returns its address, or
 * null when the request is malformed or the ledger cannot serve it. */
static inline void *os_owner_memory_from_below(struct umem *ledger, uint64_t bytes, uint64_t align,
                                              unsigned attributes, uint64_t physical_limit)
{
    if (!ledger || !bytes || (attributes & ~(unsigned)OS_MEMORY_ATTRIBUTES) || (align & (align - 1)) || bytes > (UINT64_C(1) << 40))
        return 0;
    const unsigned access = attributes & OS_MEMORY_EL0_WRITE ? UMEM_PROT_READ | UMEM_PROT_WRITE :
                            attributes & OS_MEMORY_EL0_READ ? UMEM_PROT_READ : 0;
    uint64_t unit = access ? OS_MEMORY_EL0_BLOCK : UMEM_PAGE;
    if (align < unit) align = unit;
    const struct umem_request r = {.bytes = (bytes + unit - 1) & ~(unit - 1), .align = align, .owner = UMEM_OWNER_KERNEL,
                                   .flags = UMEM_RAW, .policy = attributes & OS_MEMORY_DEVICE ? UMEM_NC : UMEM_WB,
                                   .phys_max = physical_limit,
                                   .access = (uint8_t)access};
    struct umem_buf b;
    if (umem_alloc(ledger, &r, &b) != UMEM_OK) return 0;
    /* Every byte, so that no earlier contents of the extent reach an EL0 reader. */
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
/* Reserve scheduler storage before the application's tables are built and publish the
 * kernel view before any task runs. Both EL0 views reach the same lease. */
void *os_scheduler_owner_memory(uint64_t bytes, uint64_t align);
int os_scheduler_publish_memory(void);
#endif
