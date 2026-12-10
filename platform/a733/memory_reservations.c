#include "a733_memory_reservations.h"
#include "aarch64_device_memory.h"
#include "a733_mapping_check.h"
#include "a733_memory_critical.h"
#include "a733_device_memory_layout.h"

extern unsigned char __device_pool_start[], __device_pool_end[], __heap_end[];
static struct device_memory_pool boot_pool;
#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
static struct device_memory_allocation boot_pool_records[(A733_DEVICE_WB_END - A733_DEVICE_WB_START) / DEVICE_MEMORY_PAGE];
#elif defined(SUNSTONE_CAMERA_EXTERNAL_POOL)
static struct device_memory_allocation boot_pool_records[(A733_CAMERA_POOL_END - A733_CAMERA_POOL_START) / DEVICE_MEMORY_PAGE];
#elif defined(SUNSTONE_NPU_LARGE_GRAPH)
static struct device_memory_allocation boot_pool_records[(A733_NPU_GRAPH_POOL_END - A733_NPU_GRAPH_POOL_START) / DEVICE_MEMORY_PAGE];
#else
extern struct device_memory_allocation __device_pool_records_start[];
extern unsigned char __device_pool_records_end[];
#endif

static int init_pool(uintptr_t start, uintptr_t end, enum device_memory_class memory_class)
{
    const size_t count = device_memory_record_count(end - start);
#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY) || defined(SUNSTONE_CAMERA_EXTERNAL_POOL) || defined(SUNSTONE_NPU_LARGE_GRAPH)
    if (count != sizeof(boot_pool_records) / sizeof(boot_pool_records[0])) return 0;
    struct device_memory_allocation *records = boot_pool_records;
#else
    __asm__(".global __a733_device_record_size\n"
            ".set __a733_device_record_size, %c0" : : "i"(sizeof(struct device_memory_allocation)));
    struct device_memory_allocation *records = __device_pool_records_start;
    uintptr_t records_start = (uintptr_t)records, records_end = (uintptr_t)__device_pool_records_end;
    if (records_end < records_start || records_end - records_start != count * sizeof(*records))
        return 0;
#endif
    return device_memory_pool_init_typed(&boot_pool, start, start, end - start, memory_class,
                                      DEVICE_MEMORY_WRITE_BACK, records, count);
}

#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
int a733_memory_reservations_prepare(void)
{
    uintptr_t start = (uintptr_t)__device_pool_start, end = (uintptr_t)__device_pool_end;
    /* Write-back identity blocks, inner shareable. The range is whole 2 MiB
     * level-2 block descriptors, which the QEMU golden comparison of the EL1
     * tables fixes, so one write translation per block checks every page. */
    static const struct a733_mapping_rule wb = {A733_MAPPING_WRITE, 1,
        {{A733_MAIR_NORMAL_WB, A733_SH_INNER}}, 0, 1};
    return start == A733_DEVICE_WB_START && end == A733_DEVICE_WB_END &&
        a733_mapping_check_stride(aarch64_device_translate, start, start, end - start,
                                  A733_DEVICE_MEMORY_BLOCK, &wb) &&
        init_pool(start, end, DEVICE_MEMORY_CLASS_DMA32);
}

struct device_memory_pool *a733_memory_reservations_init(void)
{
    return a733_device_memory_ready() ? &boot_pool : NULL;
}
#else
static int local_result; /* See a733_memory_prepare_once(). */
/* The initialized pool, or NULL before preparation, after a refusal and when
 * the image links none. */
static struct device_memory_pool *published;

static int check_local(void)
{
    uintptr_t start = (uintptr_t)__device_pool_start, end = (uintptr_t)__device_pool_end;
    if (start == end) return 1; /* The image links no pool. */
#if defined(SUNSTONE_CAMERA_EXTERNAL_POOL)
    if(start!=A733_CAMERA_POOL_START || end!=A733_CAMERA_POOL_END ||
       !a733_camera_memory_admitted() || !aarch64_device_cache_stride())return 0;
#else
#if defined(SUNSTONE_NPU_LARGE_GRAPH)
    if (!a733_device_memory_local_pool_valid(start, end)) return 0;
#endif
    if (start < UINT32_C(0x41000000) || start < (uintptr_t)__heap_end ||
        end > UINT32_C(0x41f00000) || end < start ||
        ((start | end) & 4095) ||
        !aarch64_device_cache_stride()) return 0;
#endif
    /* Write-back identity mapping, inner shareable; one write translation per
     * 2 MiB block or per page (a733_memory_local_check()). */
    static const struct a733_mapping_rule wb = {A733_MAPPING_WRITE, 1,
        {{A733_MAIR_NORMAL_WB, A733_SH_INNER}}, 0, 1};
    return a733_memory_local_check(start, end, &wb);
}

static int init_local(void)
{
    uintptr_t start = (uintptr_t)__device_pool_start, end = (uintptr_t)__device_pool_end;
    if (start == end) return 1;
    if (!init_pool(start, end, DEVICE_MEMORY_CLASS_NONE)) return 0;
    __atomic_store_n(&published, &boot_pool, __ATOMIC_RELEASE);
    return 1;
}

int a733_memory_reservations_prepare(void)
{
    return a733_memory_prepare_once(&local_result, check_local, init_local);
}

struct device_memory_pool *a733_memory_reservations_init(void)
{
    /* The boot prepared the pool before the scheduler started. */
    return __atomic_load_n(&published, __ATOMIC_ACQUIRE);
}
#endif
