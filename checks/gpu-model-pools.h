#ifndef SUNSTONE_GPU_MODEL_POOLS_H
#define SUNSTONE_GPU_MODEL_POOLS_H
/* The device memory of the two display-sized GPU models. The OS takes the same
 * two pools from its ledger (apps/os/device-memory.c, apps/os/usb-memory.c):
 * ranges of DRAM above the image with their own lease records and no class
 * alignment. A model has no ledger, so the ranges are fixed here; the model's
 * level-2 table maps the first write-back and the second non-cacheable. */
#include "a733_memory_reservations.h"
#include "a733_memory_uncached.h"
#define MODEL_WB_POOL UINT64_C(0x48000000)
#define MODEL_NC_POOL UINT64_C(0x78000000)
#define MODEL_NC_END UINT64_C(0x79000000)
/* More leases than one GPU service with its compute and graphics owners holds. */
enum { MODEL_POOL_LEASES = 16 };
struct device_memory_pool *a733_memory_reservations_init(void)
{
    static struct device_memory_pool pool;
    static struct device_memory_allocation records[MODEL_POOL_LEASES];
    return pool.initialized || device_memory_pool_init_typed(&pool, MODEL_WB_POOL, MODEL_WB_POOL,
        MODEL_NC_POOL - MODEL_WB_POOL, DEVICE_MEMORY_CLASS_NONE, DEVICE_MEMORY_WRITE_BACK,
        records, MODEL_POOL_LEASES) ? &pool : NULL;
}
struct device_memory_pool *a733_memory_uncached_init(void)
{
    static struct device_memory_pool pool;
    static struct device_memory_allocation records[MODEL_POOL_LEASES];
    return pool.initialized || device_memory_pool_init_typed(&pool, MODEL_NC_POOL, MODEL_NC_POOL,
        MODEL_NC_END - MODEL_NC_POOL, DEVICE_MEMORY_CLASS_NONE, DEVICE_MEMORY_NON_CACHEABLE,
        records, MODEL_POOL_LEASES) ? &pool : NULL;
}
#endif
