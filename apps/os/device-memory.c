#include "device-memory.h"
#include "device-ranges.h"
#include "owner-memory.h"
#include "a733_memory_reservations.h"
#include "a733_memory_uncached.h"
#include "a733_xhci.h"
#include "dma_address_width.h"

int os_device_pool_init(struct device_memory_pool *pool, size_t bytes, size_t leases,
                        enum device_memory_type type, uint64_t physical_limit)
{
    if (!pool || pool->initialized || !bytes || bytes % DEVICE_MEMORY_PAGE ||
        !leases || leases > device_memory_record_count(bytes) ||
        leases > SIZE_MAX / sizeof(struct device_memory_allocation) ||
        !physical_limit || (unsigned)type > DEVICE_MEMORY_NON_CACHEABLE) return 0;
    const unsigned attributes = type == DEVICE_MEMORY_NON_CACHEABLE ? OS_MEMORY_DEVICE : OS_MEMORY_CACHED;
    uintptr_t base = (uintptr_t)os_owner_memory_below(bytes, DEVICE_MEMORY_PAGE, attributes, physical_limit);
    if (!base) return 0;
    struct device_memory_allocation *records = os_owner_memory(leases * sizeof(*records), 0, OS_MEMORY_CACHED);
    if (!records || (type == DEVICE_MEMORY_WRITE_BACK && !os_device_range_publish(base, bytes)) ||
        !device_memory_pool_init_typed(pool, base, base, bytes, DEVICE_MEMORY_CLASS_NONE, type,
                                                    records, leases)) return 0;
    /* os_owner_memory zeroes the new backing through the CPU's mapping.
     * Clean those write-back lines on first acquisition as on reuse. */
    if (type == DEVICE_MEMORY_WRITE_BACK) pool->clean_end = (unsigned)device_memory_record_count(bytes);
    return 1;
}

/* The inherited CE entropy constructor uses one task-descriptor page. Its
 * address fields are five bytes and the descriptor register has eight high bits. */
struct device_memory_pool *a733_memory_reservations_init(void)
{
    static struct device_memory_pool ce;
    return ce.initialized || os_device_pool_init(&ce, DEVICE_MEMORY_PAGE, 1, DEVICE_MEMORY_WRITE_BACK,
                                                 UINT64_C(1) << 40) ? &ce : NULL;
}

#if !defined(SUNSTONE_USB_LEDGER_MEMORY) || !SUNSTONE_USB_LEDGER_MEMORY
/* The legacy USB host has one parent lease and no EL0 data alias. The generic
 * class host uses its own admission and alias publication in usb-memory.c. */
struct device_memory_pool *a733_memory_uncached_init(void)
{
    static struct device_memory_pool usb;
    return usb.initialized || os_device_pool_init(&usb, A733_XHCI_MEMORY_BYTES, 1, DEVICE_MEMORY_NON_CACHEABLE,
                                                  DMA_ADDRESS_32BIT_LIMIT) ? &usb : NULL;
}
#endif
