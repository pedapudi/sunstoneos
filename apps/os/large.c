/* The OS's memory ledger and the application's memory (docs/designs/application-memory-layout.md). The ledger holds
 * the usable upper memory: the ranges that the DRAM decode check passed. Its first use, before the scheduler starts,
 * prepares it (ledger_prepare): the application image area and, on a bench boot, the volume the runner placed in DRAM are
 * taken first, so that nothing else can be given them. os_large_prepare then takes, once and before the scheduler starts,
 * the memory of the owners that the application's tasks reach from their first instruction. After that the application's
 * memory comes while it runs: its heap grows from the ledger (runtime_heap_grow, apps/os/memory.c), ss_memory_acquire
 * takes blocks, and a device class takes what it shares with the application at its open (os_memory_held_acquire). */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "board.h"
#include "sunstone_crumb.h"
#include "os.h"
#include "application.h"
#include "capture.h"
#include "sunstone_app.h"
#include "os_space.h"
#include "os-task.h"
#include "app_region.h"
#include "app_large.h"
#include "large-dma.h"
#include "umem.h"
#include "a733_device_memory_layout.h"
#include "umem_cpu.h"
#include "os_memory_tables.h"
#include "owner-memory.h"
#include "aarch64_device_memory.h"
#include "a733_cpu_coherence.h"
#include "npu.h"
#include "sunstone_notify.h"
#include "sunstone_task_stack.h"
#include <stdint.h>
#include <string.h>


/* The usable upper memory is what the installed kernel tables map as the non-global ledger block: the 2 MiB blocks
 * of level-1 slot 1 from 0x48000000 (the first 128 MiB hold the image and the boot areas) and each level-1 slot from
 * 0x80000000. The table builder maps them only when the boot's DRAM decode check passed
 * (platform/a733-smp-cached/memory.c), so an image whose check fails has no usable range. */
#define KERNEL_BLOCK(pa) ((pa) | APP_PTE_VALID | APP_PTE_ATTR_WB | APP_PTE_SH_INNER | APP_PTE_AF | APP_PTE_NG | \
                          APP_PTE_PXN | APP_PTE_UXN)
static int add_range(struct app_region_range *out, unsigned *count, unsigned capacity, uint64_t base, uint64_t bytes)
{
    if (*count && out[*count - 1].base + out[*count - 1].bytes == base) out[*count - 1].bytes += bytes;
    else if (*count < capacity) out[(*count)++] = (struct app_region_range){base, bytes};
    else return 0;
    return 1;
}
static unsigned usable_ranges(const uint64_t *base_l1, const uint64_t *base_l2, struct app_region_range *out, unsigned capacity)
{
    unsigned count = 0;
    for (uint64_t pa = APP_REGION_FLOOR; pa < APP_REGION_BASE; pa += APP_REGION_BLOCK)
        if (base_l2[(pa - UINT64_C(0x40000000)) / APP_REGION_BLOCK] == KERNEL_BLOCK(pa) &&
            !add_range(out, &count, capacity, pa, APP_REGION_BLOCK)) return 0;
    for (unsigned slot = 2; slot < 13; ++slot) {
        uint64_t block = (UINT64_C(1) << 30) * slot;
        if (base_l1[slot] == KERNEL_BLOCK(block) && !add_range(out, &count, capacity, block, UINT64_C(1) << 30)) return 0;
        /* A slot of the application image area is a level-2 table from boot (os_memory_tables.h): its plain blocks and the
         * area's blocks are usable, and the area's are taken first (image_area_take). */
        if ((base_l1[slot] & 3) == 3 && slot < 4)
            for (unsigned j = 0; j < 512; ++j) {
                uint64_t pa = block + (uint64_t)j * APP_REGION_BLOCK, d = os_kernel_area_l2_mutable(slot)[j];
                if ((d == KERNEL_BLOCK(pa) || app_region_image_block(d, pa)) &&
                    !add_range(out, &count, capacity, pa, APP_REGION_BLOCK)) return 0;
            }
    }
    /* The last 2 MiB block of the map is the DRAM decode probe's: the ledger never hands it out. */
    if (count && out[count - 1].base + out[count - 1].bytes == A733_DRAM_MAP_END) {
        if (out[count - 1].bytes == A733_DRAM_TOP_BLOCK) --count;
        else out[count - 1].bytes -= A733_DRAM_TOP_BLOCK;
    }
    return count;
}
/* The ledger's owner of the application's extents: its run-time memory and the device memory it holds. */
static const uint16_t application_owner = 1;
/* One policy byte per 2 MiB chunk managed by the ledger. */
static struct umem ledger;
static struct umem_el1_map policy_map;
static struct umem_policy_table kernel_table;
static uint8_t chunk_policy[(APP_REGION_LIMIT - APP_REGION_FLOOR) / UMEM_CHUNK];
static int admitted, ledger_ready;
/* The bench boot's volume once the ledger holds it for the kernel (os_volume_memory). */
static uint64_t volume_base, volume_bytes;
#ifdef SUNSTONE_IMAGE_TASK_COUNTS
static uint64_t scheduler_memory_base, scheduler_memory_bytes;
#endif
static void ledger_lock(void *ctx);
static void ledger_unlock(void *ctx);
static int ledger_convert(void *ctx, uint64_t chunk, unsigned policy)
{
    if (chunk < APP_REGION_FLOOR || chunk >= APP_REGION_LIMIT) return -1;
    return umem_policy_convert(ctx, chunk, policy);
}
static const struct umem_hooks umem_boot_hooks = {.ctx = &policy_map, .lock = ledger_lock, .unlock = ledger_unlock,
    .convert_chunk = ledger_convert, .maintain = umem_maintain_el1};
extern const char __app_image_start[] __attribute__((weak)), __app_image_end[] __attribute__((weak));
/* Until umem_init sets the cache policies, this array marks pinned chunks: the ranges that are taken at fixed addresses
 * (the application image area and the bench volume), which the ledger's own cells must not be placed in. */
static unsigned mark_pinned(uint64_t base,uint64_t bytes)
{
    if(base<APP_REGION_FLOOR||!bytes)return 0;
    size_t block=(base-APP_REGION_FLOOR)/UMEM_CHUNK;
    size_t count=(bytes+UMEM_CHUNK-1)/UMEM_CHUNK;
    memset(chunk_policy+block,1,count);
    return 1;
}
/* The bench volume's range when the ledger's memory holds all of it: whole 2 MiB blocks inside one usable range. */
static int volume_range(const struct umem_range *ranges,unsigned count,uint64_t *base,uint64_t *bytes)
{
    const struct os_boot *boot=os_boot();
    if(!boot->volume_bytes)return 0;
    const uint64_t start=boot->volume_base,end=(start+boot->volume_bytes+UMEM_CHUNK-1)&~(uint64_t)(UMEM_CHUNK-1);
    if((start&(UMEM_CHUNK-1))||end<=start)return 0;
    for(unsigned i=0;i<count;++i)
        if(start>=ranges[i].offset&&end<=ranges[i].offset+ranges[i].bytes){*base=start;*bytes=end-start;return 1;}
    return 0;
}

static size_t boot_cells(const struct umem_range *ranges,unsigned count,uint64_t volume,uint64_t volume_size,
    struct umem_request *backing)
{
    const uint64_t image_start = (uintptr_t)__app_image_start, image_end = (uintptr_t)__app_image_end;
    if (image_end < image_start || image_end > APP_REGION_LIMIT) return 0;
    unsigned pinned=mark_pinned(image_start,image_end-image_start)+mark_pinned(volume,volume_size);
    /* Each bank needs a cell. Carving a reservation can need two more
     * cells, including for the allocator's cells.
     * umem_alloc needs eight spares before carving. */
    size_t cells=count+2*((size_t)pinned+1)+8;
    if(cells<UMEM_MIN_CELLS)cells=UMEM_MIN_CELLS;
    size_t cell_bytes=(cells*umem_cell_bytes()+UMEM_PAGE-1)&~(UMEM_PAGE-1);
    while(count){
        const struct umem_range *r=&ranges[--count];
        uint64_t top=r->offset+r->bytes,end=top;
        while(top>r->offset){
            top-=UMEM_CHUNK;
            if(chunk_policy[(top-APP_REGION_FLOOR)/UMEM_CHUNK]){end=top;continue;}
            if(end-top>=cell_bytes){
                *backing=(struct umem_request){.base=end-cell_bytes,.bytes=cell_bytes,.align=UMEM_PAGE,
                    .owner=UMEM_OWNER_KERNEL,.flags=UMEM_AT|UMEM_RAW};
                return cells;
            }
        }
    }
    return 0;
}

/* The kernel takes the whole area from the ledger, so no allocation can take it. Its descriptors are the ones the table
 * builder made (platform/a733-smp-cached/memory.c, area_tables). The memory is raw: the loader filled it, and the boot code zeroed the bss. */
static int image_area_take(void)
{
    const uint64_t start = (uintptr_t)__app_image_start, end = (uintptr_t)__app_image_end;
    if (start == end) return 1;
    struct umem_buf b;
    struct umem_request r = {.bytes = end - start, .align = APP_REGION_BLOCK, .base = start, .owner = UMEM_OWNER_KERNEL,
                             .flags = UMEM_RAW | UMEM_AT};
    return end > start && !(start & (APP_REGION_BLOCK - 1)) && !(end & (APP_REGION_BLOCK - 1)) && !umem_alloc(&ledger, &r, &b);
}
/* Called first at boot, before host construction or the application's preparation, in every image (the first guarded
 * task stack or owner memory request reaches it). All later callers keep the same ledger. */
static int ledger_prepare(void)
{
    if (ledger_ready) return ledger_ready > 0;
    static uint64_t l1[512], l2[512];
    memset(l1, 0, sizeof l1);
    struct app_region_range usable[APP_REGION_SLOTS];
    os_kernel_l1_head(l1);
    os_kernel_l2_slot1(l2);
    unsigned count = usable_ranges(l1, l2, usable, APP_REGION_SLOTS);
    struct umem_range ranges[APP_REGION_SLOTS];
    for (unsigned i = 0; i < count; ++i) ranges[i] = (struct umem_range){usable[i].base, usable[i].bytes};
    /* A bench volume outside the ledger's memory is not reserved, and the storage service then has no volume
     * (os_volume_memory): the ledger cannot keep other owners out of memory it does not hold. */
    uint64_t volume = 0, volume_size = 0;
    (void)volume_range(ranges, count, &volume, &volume_size);
    struct umem_request metadata;
    struct umem_buf cells;
    size_t cell_count = boot_cells(ranges, count, volume, volume_size, &metadata);
    kernel_table = (struct umem_policy_table){.l2 = os_kernel_l2_mutable()};
    ledger_ready = -1;
    if (!cell_count || umem_policy_init(&policy_map, &umem_cpu_el1, os_kernel_l1_mutable(), &kernel_table, 0) ||
        umem_init(&ledger, &umem_boot_hooks, (void *)(uintptr_t)metadata.base, cell_count, chunk_policy,
                  APP_REGION_FLOOR, sizeof chunk_policy, ranges, count) ||
        umem_alloc(&ledger, &metadata, &cells)) return 0;
    if (!image_area_take()) return 0;
    /* The bench volume, before any device or table allocation: the kernel's, and given to no other owner.
     * The runner filled it and EL3 cleaned it to DRAM, so it is taken raw; the kernel's tables already map it
     * read-write at EL1 as they map all of the ledger's memory. */
    if (volume_size) {
        struct umem_buf held;
        struct umem_request take = {.bytes = volume_size, .align = APP_REGION_BLOCK, .base = volume,
                                    .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW | UMEM_AT};
        if (umem_alloc(&ledger, &take, &held)) return 0;
        volume_base = volume; volume_bytes = os_boot()->volume_bytes;
    }
    /* One page per upper gigabyte, taken from the ledger: each upper slot becomes 2 MiB blocks, so a chunk's cache
     * policy or CPU permission changes one level-2 entry. */
    struct umem_buf pages;
    struct umem_request request = {.bytes = UMEM_POLICY_UPPER_SLOTS * UMEM_PAGE, .align = UMEM_PAGE,
        .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW};
    uint64_t free_base, free_bytes;
    if (umem_largest(&ledger, &request, &free_base, &free_bytes) || free_bytes < request.bytes) return 0;
    /* Take metadata from the free extent's end, leaving its aligned beginning
     * available for the application's memory and low-address DMA owners. */
    request.base = free_base + free_bytes - request.bytes;
    request.flags |= UMEM_AT;
    if (umem_alloc(&ledger, &request, &pages)) return 0;
    policy_map.split_pages = (uint64_t (*)[512])(uintptr_t)pages.base;
    for (unsigned slot = 2; slot < 2 + UMEM_POLICY_UPPER_SLOTS; ++slot)
        if ((l1[slot] & 3) == 3 ? slot >= 4 || umem_policy_adopt(&policy_map, slot, os_kernel_area_l2_mutable(slot)) :
            l1[slot] && umem_policy_split(&policy_map, slot)) return 0;
#ifdef SUNSTONE_SYSINFO
    ledger.observe_totals = os_obs_ledger;
    os_obs_ledger(&ledger);
#endif
    ledger_ready = 1;
    return 1;
}
void *os_volume_memory(uint64_t *bytes)
{
    if (!ledger_prepare() || !volume_bytes) return 0;
    if (bytes) *bytes = volume_bytes;
    return (void *)(uintptr_t)volume_base;
}
int os_thermal_memory(void);
int os_dma_memory(void);
static int large_failed(unsigned step);
/* Tables use the cacheable mapping. Complete their stores before publishing
 * them to the walker. Noncacheable walks also need the lines written to memory. */
static void publish_tables(const void *base, size_t bytes)
{
#if (A733_CPU_COHERENCE_TCR & 0xf00) != 0
    (void)base; (void)bytes;
    __asm__ volatile("dsb ish" ::: "memory");
#else
    for (uintptr_t a = (uintptr_t)base & ~(uintptr_t)63; a < (uintptr_t)base + bytes; a += 64)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

/* Give the shared heap one alias per possible ledger page in the final TTBR0
 * slots. This is a virtual reservation. Heap pages and tables come from the
 * ledger only when mapped. The stacks use the slots below, each with an unmapped guard page under it. */
#define STACK_VA_END (UINT64_C(1) << (64 - (A733_CPU_COHERENCE_TCR & 63)))
#define SHARED_HEAP_ROOTS ((APP_REGION_LIMIT - APP_REGION_FLOOR + APP_REGION_GIB - 1) / APP_REGION_GIB)
#define SHARED_HEAP_BASE (STACK_VA_END - SHARED_HEAP_ROOTS * APP_REGION_GIB)
_Static_assert(SHARED_HEAP_BASE > APP_REGION_LIMIT, "TTBR0 must hold the shared heap and stack aliases");
static uint64_t system_stack_top = SHARED_HEAP_BASE;
static uint64_t application_stack_end = APP_REGION_LIMIT;

#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
static int stack_guard_verified(uintptr_t first, uintptr_t last)
{
    struct aarch64_translation translation;
    return aarch64_device_translate(first, 1, &translation) &&
           aarch64_device_translate(last, 1, &translation) &&
           !aarch64_device_translate(first - 1, 1, &translation);
}
#endif

static uint64_t *stack_table(uint64_t descriptor)
{ return (uint64_t *)(uintptr_t)(descriptor & APP_PTE_ADDR_MASK); }

static int shared_heap_pages(uint64_t bytes, struct umem_buf *pages)
{
    struct umem_request request = {.bytes = bytes, .align = UMEM_PAGE,
        .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW};
    uint64_t free_base, free_bytes;
    int status = umem_largest(&ledger, &request, &free_base, &free_bytes);
    if (status) return status;
    if (free_bytes < bytes) return UMEM_NO_SPACE;
    request.base = free_base + free_bytes - bytes;
    request.flags |= UMEM_AT;
    status = umem_alloc(&ledger, &request, pages);
    if (!status) (void)umem_touch(&ledger, pages);
    return status;
}

/* Keep the aligned prefix of the largest free extent available to LARGE. */
static int stack_pages(uint64_t bytes, struct umem_buf *pages)
{
    struct umem_request request = {.bytes = bytes, .align = UMEM_PAGE,
        .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW};
    uint64_t base, available;
    if (umem_largest(&ledger, &request, &base, &available) || available < bytes)
        return UMEM_NO_SPACE;
    request.base = base + available - bytes;
    request.flags |= UMEM_AT;
    return umem_alloc(&ledger, &request, pages);
}

static int alias_table(uint64_t *entry, int private_stack)
{
    if (*entry) return UMEM_OK;
    struct umem_buf pages;
    int status = private_stack ? stack_pages(UMEM_PAGE, &pages) : shared_heap_pages(UMEM_PAGE, &pages);
    if (status) return status;
    uint64_t *table = (void *)(uintptr_t)pages.base;
    memset(table, 0, UMEM_PAGE);
    publish_tables(table, UMEM_PAGE);
    *entry = pages.base | APP_PTE_TABLE;
    publish_tables(entry, sizeof(*entry));
    return UMEM_OK;
}

static int alias_table_empty(const uint64_t *table)
{
    for (unsigned i = 0; i < UMEM_PAGE / sizeof(*table); ++i)
        if (table[i]) return 0;
    return 1;
}

/* Take the empty table out of its entry; its page is free once the invalidation that follows has finished. */
static uint64_t alias_take_table(uint64_t *entry)
{
    const uint64_t pa = *entry & APP_PTE_ADDR_MASK;
    *entry = 0;
    publish_tables(entry, sizeof(*entry));
    return pa;
}

static void alias_put_table(uint64_t pa)
{
    struct umem_buf pages;
    if (pa && !umem_lookup(&ledger, pa, &pages)) (void)umem_free(&ledger, &pages);
}

/* Release keeps the backing pages and stack interval reserved. Removing the
 * first leaf also prevents another lookup by base. Allocation rollback can
 * still hold a link into the stack free list and must keep the lock. */
static void alias_unmap(uint64_t base, uint64_t end, int can_unlock)
{
    uint64_t *root = os_kernel_l1_mutable();
    for (uint64_t va = base; va < end;) {
        const unsigned l1 = va / APP_REGION_GIB, l2 = va / APP_REGION_BLOCK % 512;
        const uint64_t boundary = (va & ~(APP_REGION_BLOCK - 1)) + APP_REGION_BLOCK;
        const uint64_t stop = end < boundary ? end : boundary;
        uint64_t *directory = stack_table(root[l1]);
        uint64_t leaf_table = 0, directory_table = 0;
        if (directory && directory[l2]) {
            uint64_t *leaves = stack_table(directory[l2]);
            const unsigned start = va / UMEM_PAGE % 512;
            const size_t count = (stop - va) / UMEM_PAGE;
            memset(leaves + start, 0, count * sizeof(*leaves));
            publish_tables(leaves + start, count * sizeof(*leaves));
            if (alias_table_empty(leaves)) leaf_table = alias_take_table(directory + l2);
        }
        if (directory && alias_table_empty(directory)) directory_table = alias_take_table(root + l1);
        /* The invalidation by address also drops the table entries that its walk used, so the tables go too. */
        for (uint64_t address = va; address < stop; address += UMEM_PAGE)
            __asm__ volatile("tlbi vaae1is, %0" :: "r"(address / UMEM_PAGE) : "memory");
        __asm__ volatile("dsb ish\n isb" ::: "memory");
        alias_put_table(leaf_table);
        alias_put_table(directory_table);
        va = stop;
        if (can_unlock && va < end) {
            /* Finish each broadcast on its issuing CPU. After a possible
             * switch, walk from the permanent root under the lock again. */
            taskEXIT_CRITICAL();
            taskENTER_CRITICAL();
        }
    }
}

static int alias_map(uint64_t start, const struct umem_buf *pages, int private_stack)
{
    const uint64_t end = start + pages->bytes;
    uint64_t *root = os_kernel_l1_mutable();
    int status = UMEM_OK;
    uint64_t va = start, pa = pages->base;
    while (va < end) {
        const unsigned l1 = va / APP_REGION_GIB, l2 = va / APP_REGION_BLOCK % 512;
        if ((status = alias_table(root + l1, private_stack))) break;
        uint64_t *directory = stack_table(root[l1]);
        if ((status = alias_table(directory + l2, private_stack))) break;
        uint64_t *leaves = stack_table(directory[l2]);
        const unsigned first = va / UMEM_PAGE % 512;
        uint64_t limit = (va & ~(APP_REGION_BLOCK - 1)) + APP_REGION_BLOCK;
        if (limit > end) limit = end;
        const size_t count = (limit - va) / UMEM_PAGE;
        for (; va < limit; va += UMEM_PAGE, pa += UMEM_PAGE)
            leaves[va / UMEM_PAGE % 512] = KERNEL_BLOCK(pa) | APP_PTE_TABLE | APP_PTE_AP_EL0_RW;
        publish_tables(leaves + first, count * sizeof(*leaves));
    }
    if (status) alias_unmap(start, va + UMEM_PAGE, 0);
    else __asm__ volatile("isb" ::: "memory");
    return status;
}

int os_large_shared_acquire(uint64_t bytes, uint64_t *base)
{
    if (!bytes || (bytes % UMEM_PAGE) || bytes > APP_REGION_LIMIT - APP_REGION_FLOOR) return UMEM_INVALID;
    struct umem_buf pages;
    taskENTER_CRITICAL();
    /* Scheduler admission initialized the ledger before making the first task. */
    int status = ledger_ready > 0 ? shared_heap_pages(bytes, &pages) : UMEM_NO_SPACE;
    taskEXIT_CRITICAL();
    if (status) return status;
    memset((void *)(uintptr_t)pages.base, 0, bytes);

    const uint64_t start = SHARED_HEAP_BASE + pages.base - APP_REGION_FLOOR;
    taskENTER_CRITICAL();
    status = alias_map(start, &pages, 0);
    if (status) (void)umem_free(&ledger, &pages);
    else *base = start;
    taskEXIT_CRITICAL();
    return status;
}

int os_large_shared_release(uint64_t base)
{
    if (base < SHARED_HEAP_BASE || base >= STACK_VA_END || (base % UMEM_PAGE)) return UMEM_INVALID;
    const uint64_t pa = APP_REGION_FLOOR + base - SHARED_HEAP_BASE;
    uint64_t *root = os_kernel_l1_mutable();
    taskENTER_CRITICAL();
    uint64_t *directory = stack_table(root[base / APP_REGION_GIB]);
    uint64_t *leaves = directory ? stack_table(directory[base / APP_REGION_BLOCK % 512]) : NULL;
    struct umem_buf pages;
    int status = UMEM_NOT_OWNED;
    if (leaves && (leaves[base / UMEM_PAGE % 512] & APP_PTE_ADDR_MASK) == pa &&
        !umem_lookup(&ledger, pa, &pages)) {
        alias_unmap(base, base + pages.bytes, 1);
        status = umem_free(&ledger, &pages);
    }
    taskEXIT_CRITICAL();
    return status;
}

/* A freed stack's virtual interval (its guard page and its pages), kept for the next stack that fits. A stack takes
 * the top of the first interval large enough, so the rest stays one interval with its own base. */
struct stack_interval { struct stack_interval *next; uint64_t base, bytes; };
static struct stack_interval *stack_intervals;

/* Under the kernel's critical section. An interval this stack used up comes back in *spent for the caller to free
 * after the section, since the heap may take pages. The caller also clears the stack after the section: no one else
 * has its address yet, and clearing a large one takes longer than an interrupt may wait. */
static void *system_stack_allocate(uint32_t words, struct umem_buf *storage, struct stack_interval **spent)
{
    const uint64_t bytes = ((uint64_t)words * sizeof(StackType_t) + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1);
    const uint64_t lower = (application_stack_end + APP_REGION_GIB - 1) & ~(APP_REGION_GIB - 1);
    struct stack_interval **link = &stack_intervals;
    while (*link && (*link)->bytes < bytes + UMEM_PAGE) link = &(*link)->next;
    const uint64_t top = *link ? (*link)->base + (*link)->bytes : system_stack_top;
    if (!bytes || (!*link && bytes + UMEM_PAGE > top - lower) || stack_pages(bytes, storage))
        return NULL;

    const uint64_t base = top - bytes;
    if (alias_map(base, storage, 1)) {
        (void)umem_free(&ledger, storage);
        return NULL;
    }
#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
    if (!stack_guard_verified(base, top - 1)) {
        alias_unmap(base, top, 0);
        (void)umem_free(&ledger, storage);
        return NULL;
    }
#endif
    if (!*link) {
        system_stack_top = base - UMEM_PAGE;
    } else if (!((*link)->bytes -= bytes + UMEM_PAGE)) {
        *spent = *link;
        *link = (*link)->next;
    }
    return (void *)(uintptr_t)base;
}

/* Under the kernel's critical section: unmap a stack, return its pages and keep its interval. The most recent stack
 * gives its interval back to the bump pointer; any other goes on the list in `spare`, which is then used up. */
static void system_stack_release(uint64_t base, const struct umem_buf *storage, struct stack_interval **spare)
{
    const uint64_t end = base + storage->bytes;
    /* Without a spare, keep another allocation from moving the bump
     * pointer away from an interval we could otherwise return to it. */
    alias_unmap(base, end, *spare != NULL);
    (void)umem_free(&ledger, storage);
    if (system_stack_top == base - UMEM_PAGE) {
        system_stack_top = end;
    } else if (*spare) {
        **spare = (struct stack_interval){stack_intervals, base - UMEM_PAGE, storage->bytes + UMEM_PAGE};
        stack_intervals = *spare;
        *spare = NULL;
    }
}

void *os_guarded_task_stack(uint32_t words)
{
    struct umem_buf storage;
    struct stack_interval *spent = NULL;
    taskENTER_CRITICAL();
    void *stack = ledger_prepare() ? system_stack_allocate(words, &storage, &spent) : NULL;
    taskEXIT_CRITICAL();
    if (stack) memset(stack, 0, storage.bytes);
    vPortFree(spent);
    return stack;
}

/* xTaskCreate's stack (configSTACK_ALLOCATION_FROM_SEPARATE_HEAP): guarded like every OS stack, so an overflow
 * faults on the unmapped page below it. The stack's size is the caller's; nothing here bounds it. */
void *pvPortMallocStack(size_t bytes)
{
    if (!bytes || bytes > UINT32_MAX * sizeof(StackType_t)) return NULL;
    return os_guarded_task_stack((uint32_t)((bytes + sizeof(StackType_t) - 1) / sizeof(StackType_t)));
}

void vPortFreeStack(void *stack)
{
    if (!stack) return;
    struct stack_interval *spare = pvPortMalloc(sizeof(*spare));
    const uint64_t base = (uintptr_t)stack;
    uint64_t *root = os_kernel_l1_mutable();
    taskENTER_CRITICAL();
    uint64_t *directory = stack_table(root[base / APP_REGION_GIB]);
    uint64_t *leaves = directory ? stack_table(directory[base / APP_REGION_BLOCK % 512]) : NULL;
    struct umem_buf storage;
    const uint64_t leaf = leaves ? leaves[base / UMEM_PAGE % 512] : 0;
    configASSERT(leaf && !umem_lookup(&ledger, leaf & APP_PTE_ADDR_MASK, &storage));
    system_stack_release(base, &storage, &spare);
    taskEXIT_CRITICAL();
    vPortFree(spare);
}

TaskHandle_t os_guarded_task_create_runtime(TaskFunction_t entry, const char *name, uint32_t words,
    void *arg, UBaseType_t priority, StaticTask_t *tcb, UBaseType_t affinity, StackType_t **stack)
{
    struct umem_buf storage;
    struct stack_interval *spent = NULL;
    taskENTER_CRITICAL();
    StackType_t *base = ledger_ready > 0 ? system_stack_allocate(words, &storage, &spent) : NULL;
    taskEXIT_CRITICAL();
    if (!base) {
        vPortFree(spent);
        return NULL;
    }
    memset(base, 0, storage.bytes);
    *stack = base;
    TaskHandle_t task = os_task_create_static_affinity_set(NULL, entry, name, words, arg, priority, base, tcb, affinity);
    if (!task) {
        /* The scheduler has retired an unadmitted TCB before returning. A later stack may already share the page
         * tables, so the release frees only empty tables; an interval used up above is the spare for this one. */
        if (!spent) spent = pvPortMalloc(sizeof(*spent));
        taskENTER_CRITICAL();
        system_stack_release((uintptr_t)base, &storage, &spent);
        taskEXIT_CRITICAL();
        *stack = NULL;
    }
    vPortFree(spent);
    return task;
}

static void idle_task_memory(unsigned core, StaticTask_t **tcb, StackType_t **stack, configSTACK_DEPTH_TYPE *words)
{
    static StaticTask_t idle_tcb[configNUMBER_OF_CORES];
    *words = 2048u;
    *stack = os_guarded_task_stack(*words);
    *tcb = &idle_tcb[core];
}

void vApplicationGetIdleTaskMemory(StaticTask_t **tcb, StackType_t **stack, configSTACK_DEPTH_TYPE *words)
{ idle_task_memory(0, tcb, stack, words); }

#if configNUMBER_OF_CORES > 1
void vApplicationGetPassiveIdleTaskMemory(StaticTask_t **tcb, StackType_t **stack, configSTACK_DEPTH_TYPE *words,
    BaseType_t index)
{ idle_task_memory((unsigned)index + 1, tcb, stack, words); }
#endif

#if configUSE_TIMERS
void vApplicationGetTimerTaskMemory(StaticTask_t **tcb, StackType_t **stack, configSTACK_DEPTH_TYPE *words)
{
    static StaticTask_t timer_tcb;
    *words = configTIMER_TASK_STACK_DEPTH;
    *stack = os_guarded_task_stack(*words);
    *tcb = &timer_tcb;
}
#endif

/* Stack addresses start above the installed DRAM identity map, each above an unmapped guard page. */
int os_large_application_stacks(const uint32_t *requested, void **stacks, unsigned count)
{
    _Static_assert(!(A733_CPU_COHERENCE_TCR & (UINT64_C(1) << 41)), "stack aliases require hierarchical permissions");
    const uint64_t start = APP_REGION_LIMIT, va_end = system_stack_top & ~(APP_REGION_GIB - 1);
    uint64_t physical_bytes = 0, virtual_bytes = 0;
    if (!admitted || !count) return 0;
    for (unsigned i = 0; i < count; ++i) {
        uint64_t mapped = ((uint64_t)requested[i] + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1);
        if (!mapped || mapped + UMEM_PAGE > va_end - start - virtual_bytes) return 0;
        physical_bytes += mapped;
        virtual_bytes += mapped + UMEM_PAGE;
    }
    const unsigned root_slot = (unsigned)(start / APP_REGION_GIB);
    const unsigned l2_count = (unsigned)((virtual_bytes + APP_REGION_GIB - 1) / APP_REGION_GIB);
    const unsigned l3_count = (unsigned)((virtual_bytes + APP_REGION_BLOCK - 1) / APP_REGION_BLOCK);
    uint64_t *kernel_root = os_kernel_l1_mutable();
    for (unsigned i = 0; i < l2_count; ++i)
        if (kernel_root[root_slot + i]) return 0;

    size_t table_bytes = (l2_count + l3_count) * UMEM_PAGE;
    uint64_t (*l2)[512] = os_owner_memory(table_bytes + physical_bytes, UMEM_PAGE, OS_MEMORY_CACHED);
    if (!l2) return large_failed(12);
    uint64_t (*l3)[512] = l2 + l2_count;
    uint64_t physical = (uintptr_t)l2 + table_bytes;
    for (unsigned i = 0; i < l3_count; ++i)
        l2[i / 512][i % 512] = (uintptr_t)l3[i] | APP_PTE_TABLE;

    uint64_t offset = 0;
    for (unsigned i = 0; i < count; ++i) {
        offset += UMEM_PAGE;  /* A guard has no leaf descriptor or physical backing. */
        stacks[i] = (void *)(uintptr_t)(start + offset);
        uint64_t mapped = ((uint64_t)requested[i] + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1);
        for (uint64_t end = offset + mapped; offset < end; offset += UMEM_PAGE, physical += UMEM_PAGE)
            l3[offset / APP_REGION_BLOCK][(offset / UMEM_PAGE) % 512] =
                KERNEL_BLOCK(physical) | APP_PTE_TABLE | APP_PTE_AP_EL0_RW;
    }
    publish_tables(l2, table_bytes);
    for (unsigned i = 0; i < l2_count; ++i) kernel_root[root_slot + i] = (uintptr_t)l2[i] | APP_PTE_TABLE;
    publish_tables(kernel_root + root_slot, l2_count * sizeof(*kernel_root));
    __asm__ volatile("isb" ::: "memory");
    application_stack_end = start + virtual_bytes;
#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
    for (unsigned i = 0; i < count; ++i) {
        uintptr_t first = (uintptr_t)stacks[i];
        if (!stack_guard_verified(first, first + requested[i] - 1)) return large_failed(13);
    }
#endif
    return 1;
}


/* A refusal leaves the reason in the failure record (the value is 0x2000 + the number of the refusing step). */
int os_large_prepare(void);
static int large_failed(unsigned step)
{
    board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD), 0x2000u + step, (const void *)os_large_prepare);
    return 0;
}
/* Takes, before the scheduler starts, the memory of the owners that the application's tasks read or write from their
 * first instruction (owner-memory.h), in order: the GPU client and peer records, the thermal readings, DMA0's copy pages,
 * the result record and the host reply pages. Everything a device class shares with the application later comes at its
 * open (os_memory_held_acquire), and the application's heap and blocks while it runs. */
int os_large_prepare(void)
{
    if (admitted) return large_failed(1);
    if (!ledger_prepare()) return large_failed(3);
#ifndef SUNSTONE_OMIT_GPU
    os_gpu_client_memory();
#endif
    if (!os_thermal_memory()) return large_failed(10);
    /* DMA0's pool is built before the scheduler and backs the RAM-copy channel with pages the application writes
     * (apps/os/dma.c), so they are taken here. */
    if (!os_dma_memory()) return large_failed(14);
    /* Results and responses the application writes for the host (apps/os/application.c). */
    if (!os_result_memory() || !os_host_memory()) return large_failed(11);
    admitted = 1;
    return 1;
}

/* ---- The task-switch hook's state, the SDK calls and the waiters ---- */
#include "FreeRTOS.h"
#include "task.h"
#include "os_space.h"
#include "sunstone_app.h"
#include <stdatomic.h>

/* The ledger's lock: the kernel's critical section, which also works before the scheduler starts. Run-time allocations (the NPU
 * service's tables, a published device range) take it; the preparation before the scheduler takes it too, uncontended. The ledger releases it while a
 * chunk's cache policy changes (umem convert_range), so no caller may hold another critical section around a request that can
 * convert: the release would change nothing and the conversion would run with interrupts masked. */
static void ledger_lock(void *ctx) { (void)ctx; taskENTER_CRITICAL(); }
static void ledger_unlock(void *ctx) { (void)ctx; taskEXIT_CRITICAL(); }
uint16_t os_large_application_owner(void) { return admitted ? application_owner : 0; }
struct umem *os_large_umem(void) { return ledger_ready > 0 ? &ledger : 0; }
/* What the ledger's owners hold, and its own entry storage, under the ledger's lock (apps/os/pools.c). */
void os_ledger_usage(uint64_t *held, uint64_t *meta)
{
    *held = *meta = 0;
    if (ledger_ready <= 0) return;
    ledger_lock(NULL);
    *held = ledger.usable_bytes - ledger.free_bytes;
    *meta = ledger.meta_bytes;
    ledger_unlock(NULL);
}
/* A device owner's memory (apps/os/owner-memory.h). */
void *os_owner_memory(uint64_t bytes, uint64_t align, unsigned attributes)
{ return os_owner_memory_below(bytes, align, attributes, 0); }
void *os_owner_memory_below(uint64_t bytes, uint64_t align, unsigned attributes, uint64_t physical_limit)
{
    if (!ledger_prepare()) return 0;
    return os_owner_memory_from_below(&ledger, bytes, align, attributes, physical_limit);
}
int os_owner_private_memory_release(void *memory)
{
    struct umem_buf b;
    struct umem_extent e;
    if (!memory || ledger_ready <= 0 || umem_lookup(&ledger, (uintptr_t)memory, &b) != UMEM_OK ||
        umem_describe(&ledger, &b, &e, NULL) != UMEM_OK || e.owner != UMEM_OWNER_KERNEL || e.access)
        return 0;
    return umem_free(&ledger, &b) == UMEM_OK;
}
#ifdef SUNSTONE_IMAGE_TASK_COUNTS
/* The scheduler's task storage (kernel/scheduler/freertos.c, ss_kernel_admit_owner_tasks) is one virtual interval below
 * the system stacks, laid out for the most tasks memory can hold and mapped as the task count grows, so a growth moves
 * no record that another CPU reads. */
uint64_t os_scheduler_owner_bound(void)
{
    return ledger_prepare() ? umem_free_bytes(&ledger) : 0;
}

void *os_scheduler_owner_reserve(uint64_t bytes)
{
    const uint64_t lower = (application_stack_end + APP_REGION_GIB - 1) & ~(APP_REGION_GIB - 1);
    bytes = (bytes + APP_REGION_BLOCK - 1) & ~(APP_REGION_BLOCK - 1);
    if (scheduler_memory_bytes || admitted || !bytes || !ledger_prepare()) return NULL;
    taskENTER_CRITICAL();
    const uint64_t top = system_stack_top & ~(APP_REGION_BLOCK - 1);
    uint64_t base = 0;
    if (bytes + UMEM_PAGE <= top - lower) {
        base = top - bytes;
        system_stack_top = base - UMEM_PAGE;
        scheduler_memory_base = base;
        scheduler_memory_bytes = bytes;
    }
    taskEXIT_CRITICAL();
    return (void *)(uintptr_t)base;
}

static int alias_mapped(uint64_t va)
{
    uint64_t *directory = stack_table(os_kernel_l1_mutable()[va / APP_REGION_GIB]);
    uint64_t *leaves = directory ? stack_table(directory[va / APP_REGION_BLOCK % 512]) : NULL;
    return leaves && leaves[va / UMEM_PAGE % 512];
}

/* Map zeroed pages under [memory, memory + bytes) of the reserved interval; pages already mapped stay. One caller at a
 * time (the boot, then ssKernelGrow), so the interval does not change while the pages are cleared outside the lock. */
int os_scheduler_owner_commit(void *memory, uint64_t bytes)
{
    uint64_t va = (uintptr_t)memory & ~(UMEM_PAGE - 1);
    const uint64_t end = ((uintptr_t)memory + bytes + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1);
    if (va < scheduler_memory_base || end > scheduler_memory_base + scheduler_memory_bytes) return UMEM_INVALID;
    int status = UMEM_OK;
    while (!status && va < end) {
        if (alias_mapped(va)) { va += UMEM_PAGE; continue; }
        uint64_t run = va + UMEM_PAGE;
        while (run < end && !alias_mapped(run)) run += UMEM_PAGE;
        struct umem_buf pages;
        taskENTER_CRITICAL();
        status = stack_pages(run - va, &pages);
        taskEXIT_CRITICAL();
        if (status) break;
        memset((void *)(uintptr_t)pages.base, 0, (size_t)pages.bytes);
        taskENTER_CRITICAL();
        status = alias_map(va, &pages, 1);
        if (status) (void)umem_free(&ledger, &pages);
        taskEXIT_CRITICAL();
        va = run;
    }
    return status;
}
#endif
/* The network task's large storage (drivers/net/aic8800_netdev.c): its buffers and socket rings, taken when the radio owner
 * starts the network or a socket first needs them, so an image that never starts the network takes none. */
void *sunstone_net_memory(size_t bytes) { return os_owner_memory(bytes, 0, OS_MEMORY_CACHED); }
void sunstone_net_memory_release(void *memory)
{
    struct umem_buf b;
    if (memory && ledger_ready > 0 && umem_lookup(&ledger, (uintptr_t)memory, &b) == UMEM_OK) (void)umem_free(&ledger, &b);
}

/* ---- Run-time memory of the application (apps/os/memory.c serves ss_memory_acquire and ss_memory_release) ---- */
/* The kernel's table as the ledger's CPU space: the application runs at EL1 there, and the kernel's identity map already
 * gives it every ledger block read-write and never executable. A read-only mapping makes the blocks read-only for the CPU;
 * acquire asks for one only for memory the GPU writes through a write-back mapping, so that no CPU store can leave a dirty
 * line that a later eviction writes over the GPU's output. The ledger's record of the mapping is what marks the extent as
 * run-time memory. */
_Static_assert(UMEM_PROT_READ == APP_REGION_READ && UMEM_PROT_WRITE == APP_REGION_WRITE && SS_ACCESS_READ == SS_MEMORY_READ &&
               SS_ACCESS_WRITE == SS_MEMORY_WRITE && SS_ACCESS_GPU_READ == SS_MEMORY_GPU_READ &&
               SS_ACCESS_GPU_WRITE == SS_MEMORY_GPU_WRITE && SS_ACCESS_UNCACHED == SS_MEMORY_UNCACHED, "access bits");
static int kernel_protect(uint64_t address, uint64_t bytes, int writable)
{
    return umem_policy_protect(&policy_map, address, bytes, writable) ? UMEM_HW : UMEM_OK;
}
static int space_flush(void *s, uint64_t address, uint64_t bytes) { (void)s; (void)address; (void)bytes; return UMEM_OK; }
static int space_map(void *s, const struct umem_buf *b, uint64_t offset, uint64_t bytes, unsigned prot, uint64_t *address)
{
    (void)s;
    *address = b->base + offset;
    return prot & UMEM_PROT_WRITE ? UMEM_OK : kernel_protect(*address, bytes, 0);
}
/* Only write-back memory that the GPU writes was made read-only, and it is whole 2 MiB blocks (acquire); every other
 * extent keeps the kernel's read-write mapping, so releasing it changes no entry. */
static int space_unmap(void *s, uint64_t address, uint64_t bytes)
{
    (void)s;
    return (address | bytes) & (APP_REGION_BLOCK - 1) ? UMEM_OK : kernel_protect(address, bytes, 1);
}
static const struct umem_space_ops space_ops = {UMEM_SPACE_CPU, space_map, space_unmap, space_flush, 0};
/* The ledger's CPU space has no state of its own: the kernel's tables are the policy map's. */
static char kernel_space;
/* An acquire takes pages, prepares them outside the ledger's lock, and then maps the extent. Memory that a GPU address space
 * may map takes whole 2 MiB blocks instead: a GPU queue's leases are mapped in blocks (platform/a733/gpu_queue.c), and write-back
 * memory the GPU writes is mapped read-only for the CPU, a permission that the kernel's table gives per block. */
/* Newlib keeps every growth extent, including earlier spans after a noncontiguous sbrk.
 * Use the ledger's two private bits to distinguish it from a device hold and a releasable buffer. */
#define HEAP_GROWTH 0x40u
#define HELD 0x80u
#define PRIVATE_ACCESS (HEAP_GROWTH | HELD)
_Static_assert(!(PRIVATE_ACCESS & (SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE |
                                  SS_ACCESS_UNCACHED | SS_MEMORY_CPU_ONLY)), "private bits overlap public access");
static int acquire(uint64_t bytes, unsigned access, unsigned held, uint32_t devices, uint64_t heap_end, uint64_t *base,
                   struct os_memory_prepare_times *times)
{
    const unsigned cpu = access & (APP_REGION_READ | APP_REGION_WRITE), uncached = access & SS_ACCESS_UNCACHED;
    const unsigned gpu = access & (SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE);
    const unsigned cpu_only = access & SS_MEMORY_CPU_ONLY;
    /* The CPU reads all memory. Write-back GPU output is not CPU-writable, because an evicted CPU line would overwrite
     * it; non-cacheable memory has no lines, so it may be written by both (include/sunstone_app.h). */
    if (ledger_ready <= 0 || !bytes || bytes > APP_REGION_LIMIT - APP_REGION_FLOOR || !base || !(cpu & APP_REGION_READ) ||
        (access & ~(unsigned)(cpu | gpu | uncached | cpu_only)) ||
        ((gpu & SS_ACCESS_GPU_WRITE) && (cpu & APP_REGION_WRITE) && !uncached) ||
        (held && gpu) || (cpu_only && (held || gpu))) return UMEM_INVALID;
    struct umem_buf b;
    const uint64_t unit = gpu ? APP_REGION_BLOCK : UMEM_PAGE;
    /* npu_runtime_prepare maps whole groups. For a pool below 16 MiB the
     * ledger's device alignment alone can place it halfway into a group. */
    const uint64_t align = (devices & UMEM_DEV_NPU) ? NPU_RUNTIME_GROUP_BYTES : unit;
    struct umem_request r = {.bytes = (bytes + unit - 1) & ~(unit - 1), .align = align,
                             .owner = application_owner,
                             .access = (uint8_t)((access & ~cpu_only) | (heap_end ? HEAP_GROWTH : held ? HELD : 0)),
                             .base = heap_end, .phys_min = heap_end, .flags = cpu_only ? UMEM_CPU_ONLY : 0,
                             .policy = uncached ? UMEM_NC : UMEM_WB,
                             /* Held memory takes the ledger attributes of the devices that reach it (UMEM_DEV_*), and
                              * GPU memory the GPU's: its device limit (umem_device_limit_set) and the 256 KiB page
                              * alignment of BRN 71317. */
                             .device_mask = devices | (gpu ? UMEM_DEV_GPU : 0)};
    if (heap_end && !(heap_end & (unit - 1))) r.flags |= UMEM_AT;
    int s = umem_alloc(&ledger, &r, &b);
    if (s && (r.flags & UMEM_AT)) {
        r.flags &= ~UMEM_AT;
        s = umem_alloc(&ledger, &r, &b);
    }
    if (s) return s;
    if (times) {
        /* Each new acquire zeroes its entire extent before issuing any clean. */
        const uint64_t blocks = (b.bytes + APP_REGION_BLOCK - 1) / APP_REGION_BLOCK, start = ss_counter_ticks();
        uint64_t after_zero = 0, step = 0;
        do {
            s = umem_prepare_step(&ledger, &b, APP_REGION_BLOCK);
            if (++step == blocks) after_zero = ss_counter_ticks();
        } while (s == 0);
        if (s == 1) *times = (struct os_memory_prepare_times){
            .zero_ticks = after_zero - start,
            .clean_ticks = step > blocks ? ss_counter_ticks() - after_zero : 0,
        };
    } else {
        /* The zeroing is the caller's own work: for the main task it is progress (a no-op for any other task). */
        while ((s = umem_prepare_step(&ledger, &b, APP_REGION_BLOCK)) == 0) board_service_progress(OS_TASK_APPLICATION);
    }
    uint64_t address;
    /* Write-back memory the GPU writes is the one extent the CPU maps read-only (the space above); every other extent keeps
     * the kernel's read-write mapping, through which the OS's device owners also fill the memory they hold. */
    const unsigned mapped = (gpu & SS_ACCESS_GPU_WRITE) && !uncached ? UMEM_PROT_READ : UMEM_PROT_READ | UMEM_PROT_WRITE;
    if (s < 0 || (s = umem_map(&ledger, &b, &space_ops, &kernel_space, 0, b.bytes, mapped, &address)) != UMEM_OK) {
        (void)umem_free(&ledger, &b);
        return s < 0 ? s : UMEM_HW;
    }
    *base = address;
    return UMEM_OK;
}
int os_large_acquire(uint64_t bytes, unsigned access, uint64_t heap_end, uint64_t *base,
                     struct os_memory_prepare_times *times)
{ return acquire(bytes, access, 0, 0, heap_end, base, times); }
int os_large_acquire_held(uint64_t bytes, unsigned access, uint32_t devices, uint64_t *base)
{ return acquire(bytes, access, 1, devices, 0, base, NULL); }
/* Only acquire's extents have the application's owner, so the stacks and the owners' memory are refused. umem_free removes
 * the CPU mapping and frees the memory in one step, or changes nothing when a device space maps it, such as a GPU queue's
 * lease. Memory a device class holds is given back only by that class (held 1), and the class's memory only so. */
int os_large_release(uint64_t base, unsigned held)
{
    struct umem_buf b;
    struct umem_extent e;
    if (ledger_ready <= 0 || umem_lookup(&ledger, base, &b) || umem_describe(&ledger, &b, &e, 0) || e.owner != application_owner)
        return UMEM_NOT_OWNED;
    if (e.access & HEAP_GROWTH) return UMEM_NOT_OWNED;
    if (!(e.access & HELD) != !held) return held ? UMEM_NOT_OWNED : UMEM_BUSY;
    return umem_free(&ledger, &b);
}

/* A GPU queue lease (platform/a733/gpu_queue.c): memory that os_large_acquire took with GPU access. The access is the
 * SS_ACCESS_* bits.
 *
 * The queue builds its GPU tables once, from its leases, and keeps them. A lease is therefore recorded in the ledger
 * as a mapping in that context's device space. The record makes os_large_release refuse the memory while the context
 * holds it. Each context removes its own record. */
static int hold_map(void *space, const struct umem_buf *b, uint64_t offset, uint64_t bytes, unsigned prot, uint64_t *address)
{
    (void)space; (void)bytes; (void)prot;
    *address = b->base + offset;
    return UMEM_OK;
}
static const struct umem_space_ops hold_space_ops = {UMEM_SPACE_DEVICE, hold_map, 0, 0, 0};
int os_large_gpu_lease(const void *context, uint64_t address, uint64_t *bytes, unsigned *access)
{
    if (!context || !bytes || !access) return 0;
    struct umem_buf b;
    struct umem_extent e;
    if (!admitted || umem_lookup(&ledger, address, &b) || umem_describe(&ledger, &b, &e, 0) ||
        e.owner != application_owner || !(e.access & (SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE))) return 0;
    uint64_t gpu;
    if (umem_map(&ledger, &b, &hold_space_ops, (void *)context, 0, e.bytes,
                 UMEM_PROT_READ | (e.access & SS_ACCESS_GPU_WRITE ? UMEM_PROT_WRITE : 0), &gpu)) return 0;
    *bytes = e.bytes;
    *access = e.access & ~PRIVATE_ACCESS;
    return 1;
}

int os_large_gpu_lease_drop(const void *context, uint64_t address)
{
    struct umem_buf b;
    return context && umem_lookup(&ledger, address, &b) == UMEM_OK &&
        umem_unmap(&ledger, &b, &hold_space_ops, (void *)context, address) == UMEM_OK;
}

static int hold_buffer(uint64_t address, unsigned required, struct os_large_hold *hold, const struct umem_space_ops *ops)
{
    struct umem_extent extent;
    struct umem_buf buffer;
    if (!admitted || hold->buffer.cell || !umem_extent_lookup(&ledger, address, &extent, &buffer) ||
        extent.owner != application_owner || (extent.access & required) != required) return 0;
    uint64_t mapped;
    /* The map publishes the hold only if the lookup's generation is still
     * live. The callback records the address and does not program hardware. */
    if (umem_map(&ledger, &buffer, ops, hold, 0, extent.bytes,
                 UMEM_PROT_READ | (required & SS_ACCESS_WRITE ? UMEM_PROT_WRITE : 0), &mapped)) return 0;
    *hold = (struct os_large_hold){.buffer = buffer, .access = extent.access & ~PRIVATE_ACCESS, .ops = ops};
    return 1;
}

int os_large_hold(uint64_t address, unsigned required, struct os_large_hold *hold)
{
    return hold_buffer(address, required, hold, &hold_space_ops);
}

int os_large_cpu_hold(uint64_t address, unsigned required, struct os_large_hold *hold)
{
    static const struct umem_space_ops cpu = {UMEM_SPACE_CPU_HOLD, hold_map, 0, 0, 0};
    return hold_buffer(address, required, hold, &cpu);
}

int os_large_drop(struct os_large_hold *hold)
{
    if (!hold->buffer.cell) return 1;
    if (umem_unmap(&ledger, &hold->buffer, hold->ops, hold, hold->buffer.base)) return 0;
    *hold = (struct os_large_hold){0};
    return 1;
}

volatile uint8_t os_space_app_init_active;
/* The application's tag: its address marks an application task (include/os_space.h). */
const uint64_t os_space_application_tag = 1;

const uint64_t *os_large_tag(void) { return &os_space_application_tag; }
/* Every task of the application carries the tag: it tells the runtime that index 0 of the task is the application's, and
 * a stop suspends every tagged task (include/os_space.h). */
const void *os_large_task_tag(void) { return &os_space_application_tag; }
void ss_large_attach(void *task)
{
    if (task) vTaskSetApplicationTaskTag((TaskHandle_t)task, (TaskHookFunction_t)(uintptr_t)os_large_task_tag());
}

/* The application's extent that holds address, for a device class that is handed a buffer by address (a G2D surface, a
 * video frame): its base, size and SS_ACCESS_* bits. This includes application buffers, Newlib heap
 * extensions and device-held buffers. The lookup alone gives no right to release the extent. */
int os_large_extent(uint64_t address, uint64_t *base, uint64_t *bytes, unsigned *access)
{
    struct umem_extent e;
    if (!admitted || !umem_extent_at(&ledger, address, &e) || e.owner != application_owner) return 0;
    if (base) *base = e.base;
    if (bytes) *bytes = e.bytes;
    if (access) *access = e.access & ~PRIVATE_ACCESS;
    return 1;
}

/* The "large" start entry (apps/os/os-services.h): the card's pins, which its SD binding declares (apps/os/large_sd.c),
 * and the card owner's stop registration. The application's run-time memory needs no service: each call runs on the
 * calling task (apps/os/memory.c). */
extern int os_large_sd_pins(struct a733_pin_handoff *pins) __attribute__((weak));
extern int os_sd_quiesce_register(void) __attribute__((weak));
int os_large_pins(struct a733_pin_handoff *pins) { return os_large_sd_pins ? os_large_sd_pins(pins) : 1; }
int os_large_start(void) { return !os_sd_quiesce_register || os_sd_quiesce_register(); }
