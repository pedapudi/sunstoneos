#ifndef SUNSTONE_OS_DEVICE_MEMORY_H
#define SUNSTONE_OS_DEVICE_MEMORY_H
#include "device_memory_pool.h"

/* Reserve identity-mapped, kernel-only backing for a legacy lease owner.
 * The caller supplies its page span, maximum simultaneous leases and the
 * exclusive end of its master's address space. Allocate only at owner
 * construction. The backing remains reserved until the session ends. */
int os_device_pool_init(struct device_memory_pool *, size_t bytes, size_t leases,
                        enum device_memory_type, uint64_t physical_limit);
#endif
