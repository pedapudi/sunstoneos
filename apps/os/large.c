/* Admission of the application's large regions through the ledger (docs/designs/large-app-regions.md).
 * It runs once, on one core, before the scheduler starts. The records come from the session
 * (SS_EXTENT_LARGE); the usable upper memory comes from the board: the ranges that the DRAM
 * decode check passed. */
#ifdef SUNSTONE_SYSINFO
#include "os_obs_devices.h"
#endif
#include "app_large.h"
#include "sunstone_stack_callbacks.h"
#include "../board/application.h"
#include "sunstone_crumb.h"
#include "os.h"
#include "application.h"
#include "capture.h"
#include "sunstone_app.h"
#include "os_space.h"
#include "os-task.h"
#include "app_region.h"
#include "app_large.h"
#include "umem.h"
#include "a733_device_memory_layout.h"
#include "umem_cpu.h"
#include "os_memory_tables.h"
#include "owner-memory.h"
#include "aarch64_device_memory.h"
#include "a733_cpu_coherence.h"
#include "device-ranges.h"
#include "npu.h"
#include "sunstone_notify.h"
#include "sunstone_task_stack.h"
#include <stdint.h>
#include <string.h>

#include "../board/session.h"
/* The session's large-region records, in index order (SS_EXTENT_LARGE); none without the extent. */
static const struct ss_large_region *large_records;

/* The usable upper memory is what the installed kernel tables map as the EL1-only non-global block: the 2 MiB blocks
 * of level-1 slot 1 from 0x48000000 (the first 128 MiB are the window every space shares) and each level-1 slot from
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
/* The allocator hook of the C library (runtime/newlib.c); absent in an image without one. */

/* The board's report of an admitted region, for consoles that show it; the default is silent. */
__attribute__((weak)) void os_large_report(const struct large_slot *slot, const struct app_space *space)
{ (void)slot; (void)space; }

/* The application's ASID, taken once from the pool and never given back (include/app_region.h). */
static struct app_asid_pool asids;
static uint16_t owner_asid;
static struct large_slot *slots;
/* One policy byte per 2 MiB chunk managed by the ledger. */
static struct umem ledger;
static struct umem_el1_map policy_map;
static struct umem_policy_table kernel_table, application_tables[APP_REGION_SLOTS];
static uint8_t chunk_policy[(APP_REGION_LIMIT - APP_REGION_FLOOR) / UMEM_CHUNK];
/* One space: the root and a level-2 table per upper slot, the most it can need (app_region.h). */
static uint64_t arena_pages[APP_SPACE_PAGES][512] __attribute__((aligned(4096)));
static struct app_table_arena arena;
static struct app_space space;
static unsigned slot_count;
static int admitted, ledger_ready;
#ifdef SUNSTONE_IMAGE_TASK_COUNTS
static uint64_t scheduler_memory_base, scheduler_memory_bytes;
#endif
/* An EL0 translation of address in the application's own tables, for a task that is not in them (the NPU service's tasks run
 * in the kernel's table, where upper memory is EL1-only). Without an application space it is the current regime's. */
int os_large_translate_el0(uintptr_t address, int write, struct aarch64_translation *out)
{
    if (!admitted) return aarch64_device_translate_el0(address, write, out);
    uint64_t physical;
    uint64_t d = app_space_el0_descriptor(&space, address, write, &physical);
    if (!d || !out) return 0;
    const unsigned index = (unsigned)(d >> 2) & 7;
    *out = (struct aarch64_translation){physical, index == 1 ? 0xffu : index == 2 ? 0x44u : 0u, (unsigned)(d >> 8) & 3};
    return 1;
}

/* The ledger's allocation interface for large_admit_with, and the one-call forms the admission below uses. Every extent
 * is a whole number of 2 MiB blocks on a block boundary, as the space builder maps blocks. Admission runs before the
 * scheduler on one core, so the ledger takes no lock; the memory is raw because the loader fills a region and a region
 * with a source is overwritten up to the source's length. */
static void ledger_lock(void *ctx);
static void ledger_unlock(void *ctx);
static int region_take_at(uint16_t owner, uint64_t base, uint64_t bytes, unsigned access);
static int ledger_convert(void *ctx, uint64_t chunk, unsigned policy)
{
    if (chunk < APP_REGION_FLOOR || chunk >= APP_REGION_LIMIT) return -1;
    /* Whole application regions may retain a 1 GiB leaf until session end.
     * Refuse a later conversion there before maintenance if a release path
     * ever makes such a chunk free without tearing down that mapping. */
    if (admitted && (space.root[chunk / APP_REGION_GIB] & 3) == 1) return -1;
    return umem_policy_convert(ctx, chunk, policy);
}
static const struct umem_hooks umem_boot_hooks = {.ctx = &policy_map, .lock = ledger_lock, .unlock = ledger_unlock,
    .convert_chunk = ledger_convert, .maintain = umem_maintain_el1};
extern const char __app_image_start[] __attribute__((weak)), __app_image_end[] __attribute__((weak));
/* Until umem_init sets the cache policies, this array marks pinned chunks. */
static unsigned mark_session_extent(uint64_t base,uint64_t bytes)
{
    if(base<APP_REGION_FLOOR||!bytes)return 0;
    size_t block=(base-APP_REGION_FLOOR)/UMEM_CHUNK;
    size_t count=(bytes+UMEM_CHUNK-1)/UMEM_CHUNK;
    memset(chunk_policy+block,1,count);
    return 1;
}

static size_t boot_cells(const struct umem_range *ranges,unsigned count,
    const struct ss_input_fact *in,unsigned inputs,const struct ss_output_fact *out,unsigned outputs,
    size_t slot_bytes,struct umem_request *backing)
{
    const uint64_t image_start = (uintptr_t)__app_image_start, image_end = (uintptr_t)__app_image_end;
    if (image_end < image_start || image_end > APP_REGION_LIMIT) return 0;
    unsigned pinned=mark_session_extent(image_start,image_end-image_start);
    for(unsigned i=0;i<inputs;++i)pinned+=mark_session_extent(in[i].address,in[i].bytes);
    for(unsigned i=0;i<outputs;++i)pinned+=mark_session_extent(out[i].address,out[i].bytes);
    /* Each bank needs a cell. Carving a reservation can need two more
     * cells, including for the allocator's cells and the slot table.
     * umem_alloc needs eight spares before carving. */
    size_t cells=count+2*((size_t)pinned+1+!!slot_bytes)+8;
    if(cells<UMEM_MIN_CELLS)cells=UMEM_MIN_CELLS;
    size_t cell_bytes=(cells*umem_cell_bytes()+UMEM_PAGE-1)&~(UMEM_PAGE-1);
    while(count){
        const struct umem_range *r=&ranges[--count];
        uint64_t top=r->offset+r->bytes,end=top;
        while(top>r->offset){
            top-=UMEM_CHUNK;
            if(chunk_policy[(top-APP_REGION_FLOOR)/UMEM_CHUNK]){end=top;continue;}
            if(end-top>=cell_bytes+slot_bytes){
                *backing=(struct umem_request){.base=end-slot_bytes-cell_bytes,.bytes=cell_bytes,.align=UMEM_PAGE,
                    .owner=UMEM_OWNER_KERNEL,.flags=UMEM_AT|UMEM_RAW};
                return cells;
            }
        }
    }
    return 0;
}

/* The kernel takes the whole area from the ledger, so no allocation can take it. It has no access in the view: every
 * space keeps the kernel's descriptors there, which the table builder made (platform/a733-smp-cached/memory.c,
 * area_tables). The memory is raw: the loader filled it, and the boot code zeroed the bss. */
static int image_area_take(void)
{
    const uint64_t start = (uintptr_t)__app_image_start, end = (uintptr_t)__app_image_end;
    if (start == end) return 1;
    struct umem_buf b;
    struct umem_request r = {.bytes = end - start, .align = APP_REGION_BLOCK, .base = start, .owner = UMEM_OWNER_KERNEL,
                             .flags = UMEM_RAW | UMEM_AT};
    return end > start && !(start & (APP_REGION_BLOCK - 1)) && !(end & (APP_REGION_BLOCK - 1)) && !umem_alloc(&ledger, &r, &b);
}
/* Called first at boot, before host construction or application admission. All
 * later callers keep the same ledger, including the owners already granted. */
static int ledger_prepare(void)
{
    if (ledger_ready) return ledger_ready > 0;
    uint64_t l1[512] = {0}, l2[512];
    struct app_region_range usable[APP_REGION_SLOTS];
    os_kernel_l1_head(l1);
    os_kernel_l2_slot1(l2);
    unsigned count = usable_ranges(l1, l2, usable, APP_REGION_SLOTS);
    struct umem_range ranges[APP_REGION_SLOTS];
    for (unsigned i = 0; i < count; ++i) ranges[i] = (struct umem_range){usable[i].base, usable[i].bytes};
    unsigned inputs = 0, outputs = 0;
    const struct ss_input_fact *in = os_session_inputs(&inputs);
    const struct ss_output_fact *out = os_session_outputs(&outputs);
    size_t record_bytes;
    large_records=os_session_extent(SS_EXTENT_LARGE,&record_bytes);
    if(record_bytes%sizeof(*large_records))return 0;
    size_t slot_bytes=record_bytes/sizeof(*large_records)*sizeof(*slots);
    slot_bytes=(slot_bytes+APP_REGION_BLOCK-1)&~(APP_REGION_BLOCK-1);
    struct umem_request metadata;
    struct umem_buf cells;
    size_t cell_count = boot_cells(ranges, count, in, inputs, out, outputs, slot_bytes, &metadata);
    kernel_table = (struct umem_policy_table){.l2 = os_kernel_l2_mutable()};
    ledger_ready = -1;
    SS_STACK_TABLE(umem_hooks.lock, umem_boot_hooks, lock);
    SS_STACK_TABLE(umem_hooks.unlock, umem_boot_hooks, unlock);
    SS_STACK_TABLE(umem_hooks.convert_chunk, umem_boot_hooks, convert_chunk);
    SS_STACK_TABLE(umem_hooks.maintain, umem_boot_hooks, maintain);
    SS_STACK_TABLE(umem_hooks.phys_to_virt, umem_boot_hooks, phys_to_virt);
    SS_STACK_TABLE(umem_cpu_ops.store, umem_cpu_el1, store);
    SS_STACK_TABLE(umem_cpu_ops.dsb_ish, umem_cpu_el1, dsb_ish);
    SS_STACK_TABLE(umem_cpu_ops.isb, umem_cpu_el1, isb);
    SS_STACK_TABLE(umem_cpu_ops.tlbi_va_all_asids, umem_cpu_el1, tlbi_va_all_asids);
    SS_STACK_TABLE(umem_cpu_ops.dc_civac, umem_cpu_el1, dc_civac);
    SS_STACK_TABLE(umem_cpu_ops.tlbi_asid, umem_cpu_el1, tlbi_asid);
    if (!cell_count || umem_policy_init(&policy_map, &umem_cpu_el1, os_kernel_l1_mutable(), &kernel_table, 0) ||
        umem_init(&ledger, &umem_boot_hooks, (void *)(uintptr_t)metadata.base, cell_count, chunk_policy,
                  APP_REGION_FLOOR, sizeof chunk_policy, ranges, count) ||
        umem_alloc(&ledger, &metadata, &cells)) return 0;
    if (slot_bytes) {
        /* SDK calls read slot state at EL0. Give the slot table its own
         * read-only blocks and keep the allocator's cells kernel-only. */
        struct umem_request request = {.base = metadata.base + metadata.bytes, .bytes = slot_bytes,
            .align = APP_REGION_BLOCK, .owner = UMEM_OWNER_KERNEL, .flags = UMEM_AT | UMEM_RAW,
            .access = UMEM_PROT_READ};
        struct umem_buf storage;
        if (umem_alloc(&ledger, &request, &storage)) return 0;
        slots = (void *)(uintptr_t)storage.base;
        memset(slots, 0, slot_bytes);
    }
    uint64_t mmfr0, tcr;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1\n mrs %1, tcr_el1" : "=r"(mmfr0), "=r"(tcr));
    app_asid_pool_init(&asids, mmfr0, tcr);
    owner_asid = app_asid_alloc(&asids);
    if (!owner_asid || !image_area_take()) return 0;
    /* Pin the session's ranges before any device or table allocation. */
    for (unsigned i = 0; i < inputs; ++i)
        if (in[i].address >= APP_REGION_FLOOR && in[i].bytes && region_take_at(owner_asid, in[i].address, in[i].bytes, APP_REGION_READ))
            return 0;
    for (unsigned i = 0; i < outputs; ++i)
        if (out[i].address >= APP_REGION_FLOOR && out[i].bytes &&
            region_take_at(owner_asid, out[i].address, out[i].bytes, APP_REGION_READ | APP_REGION_WRITE)) return 0;
    /* One page per upper gigabyte, taken from the ledger. Splitting before any
     * application root exists keeps later free-chunk conversions local to L2. */
    struct umem_buf pages;
    struct umem_request request = {.bytes = UMEM_POLICY_UPPER_SLOTS * UMEM_PAGE, .align = UMEM_PAGE,
        .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW};
    uint64_t free_base, free_bytes;
    if (umem_largest(&ledger, &request, &free_base, &free_bytes) || free_bytes < request.bytes) return 0;
    /* Take metadata from the free extent's end, leaving its aligned beginning
     * available for large application regions and low-address DMA owners. */
    request.base = free_base + free_bytes - request.bytes;
    request.flags |= UMEM_AT;
    if (umem_alloc(&ledger, &request, &pages)) return 0;
    policy_map.split_pages = (uint64_t (*)[512])(uintptr_t)pages.base;
    for (unsigned slot = 2; slot < 2 + UMEM_POLICY_UPPER_SLOTS; ++slot)
        if ((l1[slot] & 3) == 3 ? slot >= 4 || umem_policy_adopt(&policy_map, slot, os_kernel_area_l2_mutable(slot)) :
            l1[slot] && umem_policy_split(&policy_map, slot)) return 0;
#ifdef SUNSTONE_SYSINFO
    ledger.observe_totals = SS_STACK_BIND(umem.observe_totals, os_obs_ledger);
    os_obs_ledger(&ledger);
#endif
    ledger_ready = 1;
    return 1;
}
static int region_take(void *ctx, uint16_t owner, uint64_t bytes, unsigned access, uint64_t *base, uint64_t *rounded)
{
    (void)ctx;
    struct umem_buf b;
    struct umem_request r = {.bytes = (bytes + APP_REGION_BLOCK - 1) & ~(APP_REGION_BLOCK - 1), .align = APP_REGION_BLOCK,
                             .owner = owner, .flags = UMEM_RAW, .access = (uint8_t)access};
    if (!bytes || bytes > APP_REGION_LIMIT) return APP_REGION_INVALID;
    int s = umem_alloc(&ledger, &r, &b);
    if (s) return s == UMEM_NO_SPACE ? APP_REGION_NO_SPACE : APP_REGION_INVALID;
    *base = b.base; *rounded = b.bytes;
    return APP_REGION_OK;
}
static int region_take_at(uint16_t owner, uint64_t base, uint64_t bytes, unsigned access)
{
    struct umem_buf b;
    struct umem_request r = {.bytes = (bytes + APP_REGION_BLOCK - 1) & ~(APP_REGION_BLOCK - 1), .align = APP_REGION_BLOCK,
                             .base = base, .owner = owner, .flags = UMEM_RAW | UMEM_AT, .access = (uint8_t)access};
    if (!bytes || bytes > APP_REGION_LIMIT || (base & (APP_REGION_BLOCK - 1))) return APP_REGION_INVALID;
    int s = umem_alloc(&ledger, &r, &b);
    return s == 0 ? APP_REGION_OK : s == UMEM_NO_SPACE ? APP_REGION_NO_SPACE : APP_REGION_INVALID;
}
static int region_give(void *ctx, uint16_t owner, uint64_t base)
{
    (void)ctx;
    struct umem_buf b;
    struct umem_extent e;
    if (umem_lookup(&ledger, base, &b) || umem_describe(&ledger, &b, &e, 0) || e.owner != owner) return APP_REGION_NOT_OWNED;
    return umem_free(&ledger, &b) ? APP_REGION_NOT_OWNED : APP_REGION_OK;
}
static const struct large_allocator region_allocator = {0, region_take, region_give};
/* The owner's extents, in the form the space builder reads. The ledger's own storage is not a table of regions. */
/* The space also maps the kernel's extents that a device owner took with EL0 access (os_owner_memory): they are listed
 * under the application's ASID with their access. Every other kernel extent (metadata, device state, the guard blocks)
 * has no access and stays unmapped. */
struct export_state {
    struct app_region_entry *entries;
    unsigned count;
    uint16_t owner;
};
int os_thermal_memory(void);
static int export_one(void *ctx, const struct umem_extent *e)
{
    struct export_state *x = ctx;
    if (e->owner == UMEM_OWNER_KERNEL && !e->access) return 0;
    if (x->entries)
        x->entries[x->count] = (struct app_region_entry){e->base, e->bytes, x->owner, e->access};
    ++x->count;
    return 0;
}
static void export_extents(struct export_state *x)
{
    (void)umem_for_each(&ledger, x->owner, export_one, x);
    (void)umem_for_each(&ledger, UMEM_OWNER_KERNEL, export_one, x);
}
static int export_regions(uint16_t owner, struct app_region_ledger *view)
{
    struct export_state x = {.owner = owner};
    export_extents(&x);
    if (!x.count) return 1;
    x.entries = os_owner_memory(x.count * sizeof(*x.entries), 0, OS_MEMORY_CACHED);
    if (!x.entries) return 0;
    /* The allocation has no EL0 access, so it adds no entry to the count. */
    x.count = 0;
    export_extents(&x);
    *view = (struct app_region_ledger){.entry = x.entries, .capacity = x.count};
    return 1;
}

static void install_space(uint64_t kernel_ttbr);
static int large_failed(unsigned step);
/* Tables use the cacheable arena mapping. Complete their stores before publishing
 * the space to tasks. Noncacheable walks also need the lines written to memory. */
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
 * ledger only when mapped. The stacks use distinct slots for EL0 permissions. */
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

static void alias_put_table(uint64_t *entry, uint64_t *other)
{
    const uint64_t pa = *entry & APP_PTE_ADDR_MASK;
    *entry = 0;
    publish_tables(entry, sizeof(*entry));
    if (other) {
        *other = 0;
        publish_tables(other, sizeof(*other));
    }
    /* Invalidate cached walk descriptors as well as leaf translations. */
    __asm__ volatile("tlbi vmalle1is\n dsb ish\n isb" ::: "memory");
    struct umem_buf pages;
    if (!umem_lookup(&ledger, pa, &pages)) (void)umem_free(&ledger, &pages);
}

static void alias_unmap(uint64_t base, uint64_t end)
{
    uint64_t *root = os_kernel_l1_mutable();
    for (uint64_t va = base; va < end;) {
        const unsigned l1 = va / APP_REGION_GIB, l2 = va / APP_REGION_BLOCK % 512;
        const uint64_t boundary = (va & ~(APP_REGION_BLOCK - 1)) + APP_REGION_BLOCK;
        const uint64_t stop = end < boundary ? end : boundary;
        uint64_t *directory = stack_table(root[l1]);
        if (directory && directory[l2]) {
            uint64_t *leaves = stack_table(directory[l2]);
            const unsigned start = va / UMEM_PAGE % 512;
            const size_t count = (stop - va) / UMEM_PAGE;
            memset(leaves + start, 0, count * sizeof(*leaves));
            publish_tables(leaves + start, count * sizeof(*leaves));
            if (alias_table_empty(leaves)) {
                alias_put_table(directory + l2, NULL);
            } else {
                for (uint64_t address = va; address < stop; address += UMEM_PAGE)
                    __asm__ volatile("tlbi vaae1is, %0" :: "r"(address / UMEM_PAGE) : "memory");
                __asm__ volatile("dsb ish\n isb" ::: "memory");
            }
        }
        if (directory && alias_table_empty(directory))
            alias_put_table(root + l1, admitted ? space.root + l1 : NULL);
        va = stop;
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
        if (admitted && !space.root[l1]) {
            space.root[l1] = root[l1] | (private_stack ? APP_PTE_TABLE_NO_EL0 : 0);
            publish_tables(space.root + l1, sizeof(*space.root));
        }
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
    if (status) alias_unmap(start, va + UMEM_PAGE);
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
        alias_unmap(base, base + pages.bytes);
        status = umem_free(&ledger, &pages);
    }
    taskEXIT_CRITICAL();
    return status;
}

static void *system_stack_allocate(uint32_t words, struct umem_buf *storage)
{
    const uint64_t bytes = ((uint64_t)words * sizeof(StackType_t) + UMEM_PAGE - 1) & ~(UMEM_PAGE - 1);
    const uint64_t top = system_stack_top;
    const uint64_t lower = (application_stack_end + APP_REGION_GIB - 1) & ~(APP_REGION_GIB - 1);
    if (!bytes || bytes + UMEM_PAGE > top - lower || stack_pages(bytes, storage))
        return NULL;

    const uint64_t base = top - bytes;
    memset((void *)(uintptr_t)storage->base, 0, bytes);
    if (alias_map(base, storage, 1)) {
        (void)umem_free(&ledger, storage);
        return NULL;
    }
#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
    if (!stack_guard_verified(base, top - 1)) {
        alias_unmap(base, top);
        (void)umem_free(&ledger, storage);
        return NULL;
    }
#endif
    system_stack_top = base - UMEM_PAGE;
    return (void *)(uintptr_t)base;
}

void *os_guarded_task_stack(uint32_t words)
{
    struct umem_buf storage;
    taskENTER_CRITICAL();
    void *stack = ledger_prepare() ? system_stack_allocate(words, &storage) : NULL;
    taskEXIT_CRITICAL();
    return stack;
}

TaskHandle_t os_guarded_task_create_runtime(TaskFunction_t entry, const char *name, uint32_t words,
    void *arg, UBaseType_t priority, StaticTask_t *tcb, UBaseType_t affinity, StackType_t **stack)
{
    struct umem_buf storage;
    taskENTER_CRITICAL();
    StackType_t *base = ledger_ready > 0 ? system_stack_allocate(words, &storage) : NULL;
    taskEXIT_CRITICAL();
    if (!base) return NULL;
    *stack = base;
    TaskHandle_t task = os_task_create_static_affinity_set(NULL, entry, name, words, arg, priority, base, tcb, affinity);
    if (!task) {
        /* The scheduler has retired an unadmitted TCB before returning. A
         * later stack may already share the page tables, so release only
         * empty tables and reuse the virtual interval when it is last. */
        const uint64_t address = (uintptr_t)base;
        const uint64_t end = address + storage.bytes;
        taskENTER_CRITICAL();
        alias_unmap(address, end);
        if (system_stack_top == address - UMEM_PAGE)
            system_stack_top = end;
        (void)umem_free(&ledger, &storage);
        taskEXIT_CRITICAL();
        *stack = NULL;
    }
    return task;
}

static void idle_task_memory(unsigned core, StaticTask_t **tcb, StackType_t **stack, configSTACK_DEPTH_TYPE *words)
{
    static StaticTask_t idle_tcb[configNUMBER_OF_CORES];
    *words = configMINIMAL_STACK_SIZE;
#ifdef SUNSTONE_NATIVE_PASSIVE_IDLE_STACK
    extern const volatile uint32_t os_passive_idle_stack_bytes, os_primary_idle_stack_bytes;
    uint32_t measured = core ? os_passive_idle_stack_bytes : os_primary_idle_stack_bytes;
    if (measured) *words = measured / sizeof(StackType_t);
#endif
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

/* Stack addresses start above the installed DRAM identity map. The two roots
 * share the lower tables. APTable denies EL0 access through the kernel root,
 * which still needs access to initialize the task frames. */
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
        if (kernel_root[root_slot + i] || space.root[root_slot + i]) return 0;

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
    for (unsigned i = 0; i < l2_count; ++i) {
        uint64_t descriptor = (uintptr_t)l2[i] | APP_PTE_TABLE;
        space.root[root_slot + i] = descriptor;
        kernel_root[root_slot + i] = descriptor | APP_PTE_TABLE_NO_EL0;
    }
    publish_tables(space.root + root_slot, l2_count * sizeof(*space.root));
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

unsigned os_large_count(void) { return slot_count; }
const struct large_slot *os_large_slot(unsigned index) { return index < slot_count ? &slots[index] : 0; }
const struct app_space *os_large_space(void) { return admitted ? &space : 0; }

/* A refusal leaves the reason in the failure record (the value is 0x2000 + the number of the refusing step). */
int os_large_prepare(void);
static int large_failed(unsigned step)
{
    board_fail_note(SUNSTONE_CRUMB_FAIL_SITE(BOARD), 0x2000u + step, (const void *)os_large_prepare);
    return 0;
}
int os_large_prepare(void)
{
    size_t record_bytes = 0;
    large_records = os_session_extent(SS_EXTENT_LARGE, &record_bytes);
    unsigned count = (unsigned)(record_bytes / sizeof(struct ss_large_region));
    if (admitted) return large_failed(1);
    uint64_t ttbr;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));
    /* The table's pages may be unmapped at EL1, so its entries come from the platform's copy (os_space.h). */
    static uint64_t base_l1[512], base_l2[512];
    os_kernel_l1_head(base_l1);
    os_kernel_l2_slot1(base_l2);
    /* The application's regions and published result record come from the ledger. */
    if (!ledger_prepare()) return large_failed(3);
    os_kernel_l1_head(base_l1);
    os_kernel_l2_slot1(base_l2);
    if (large_admit_with(&region_allocator, owner_asid, large_records, count, slots, count)) return large_failed(7);
    /* The NPU's reservation comes from what the regions left: the largest extent it can address, trimmed to what the runtime
     * places. It belongs to the application and is mapped in its space. A refusal is recorded and leaves the NPU unprepared
     * (os_npu_start refuses); it does not stop the application. */
    if (!os_npu_pool_prepare(&ledger, owner_asid)) return large_failed(9);
    /* The device owners whose memory the application's tasks reach take it now, before the tables are built
     * (owner-memory.h): GPU client and peer records, thermal readings, granted I2S PCM and DMA copy buffers. */
    os_gpu_client_memory();
    extern int os_dma_memory(void) __attribute__((weak));
    if (!os_thermal_memory() || !os_audio_capture_memory() ||
        (os_dma_memory && !os_dma_memory())) return large_failed(10);
    /* Results and responses the application writes for the host (apps/os/application.c). */
    if (!os_result_memory() || !os_host_memory()) return large_failed(11);
    /* Every output starts zeroed, in the window as in upper memory, which the kernel's tables map at EL1. */
    {
        unsigned outputs = 0;
        const struct ss_output_fact *out = os_session_outputs(&outputs);
        for (unsigned i = 0; i < outputs; ++i) memset((void *)(uintptr_t)out[i].address, 0, (size_t)out[i].bytes);
    }
    arena = (struct app_table_arena){arena_pages, (uintptr_t)arena_pages, APP_SPACE_PAGES, 0};
    /* Device admission may have converted chunks since the first snapshot. */
    os_kernel_l1_head(base_l1);
    os_kernel_l2_slot1(base_l2);
    const uint64_t *base_tables[APP_REGION_SLOTS] = {base_l2};
    for (unsigned slot = 2; slot < 2 + UMEM_POLICY_UPPER_SLOTS; ++slot)
        if (policy_map.split_mask & (1u << (slot - 2))) base_tables[slot - 1] = policy_map.split[slot - 2].l2;
    /* Private level-2 pages for every slot, so that run-time memory (os_large_acquire) changes only block entries. */
    struct app_region_ledger view = {0};
    int built = export_regions(owner_asid, &view) && app_space_build_tables(&space, &arena, base_l1, base_tables, &view,
        owner_asid, owner_asid, APP_SPACE_PRIVATE_TABLES) == 0;
    if (view.entry) (void)region_give(0, UMEM_OWNER_KERNEL, (uintptr_t)view.entry);
    if (!built) {
        for (unsigned i = 0; i < count; ++i) if (slots[i].bytes) region_give(0, owner_asid, slots[i].base);
        if (slots) memset(slots, 0, sizeof *slots * count);
        return large_failed(8);
    }
    uint64_t *kernel_root = os_kernel_l1_mutable();
    for (unsigned i = system_stack_top / APP_REGION_GIB; i < SHARED_HEAP_BASE / APP_REGION_GIB; ++i)
        if (kernel_root[i]) space.root[i] = kernel_root[i] | APP_PTE_TABLE_NO_EL0;
    for (unsigned i = SHARED_HEAP_BASE / APP_REGION_GIB; i < STACK_VA_END / APP_REGION_GIB; ++i)
        space.root[i] = kernel_root[i];
    publish_tables(arena_pages, sizeof arena_pages);
    unsigned tables = 0;
    for (unsigned slot = 1; slot < 2 + UMEM_POLICY_UPPER_SLOTS; ++slot)
        if ((space.root[slot] & 3) == 3 && space.root[slot] != policy_map.l1[slot]) {
            application_tables[tables] = (struct umem_policy_table){
                .l2 = (uint64_t *)(uintptr_t)(space.root[slot] & APP_PTE_ADDR_MASK),
                .base = (uint64_t)slot * APP_REGION_GIB};
            umem_policy_add_table(&policy_map, &application_tables[tables++]);
        }
    umem_policy_note_space(&policy_map);
    slot_count = count;
    admitted = 1;
    install_space((uint64_t)ttbr);
    for (unsigned i = 0; i < count; ++i) os_large_report(&slots[i], &space);
    return 1;
}

/* ---- The task-switch hook's state, the SDK calls and the waiters ---- */
#include "FreeRTOS.h"
#include "task.h"
#include "os_space.h"
#include "sunstone_app.h"
#include <stdatomic.h>

/* The ledger's lock: the kernel's critical section, which also works before the scheduler starts. Run-time allocations (the NPU
 * service's tables, a published device range) take it; admission takes it too, uncontended. The ledger releases it while a
 * chunk's cache policy changes (umem convert_range), so no caller may hold another critical section around a request that can
 * convert: the release would change nothing and the conversion would run with interrupts masked. */
static void ledger_lock(void *ctx) { (void)ctx; taskENTER_CRITICAL(); }
static void ledger_unlock(void *ctx) { (void)ctx; taskEXIT_CRITICAL(); }
uint16_t os_large_gpu_asid(void) { return admitted ? owner_asid : 0; }
struct umem *os_large_umem(void) { return ledger_ready > 0 ? &ledger : 0; }
/* A device owner's memory (apps/os/owner-memory.h). EL0-visible memory is mapped by the application's tables, which admission
 * builds once at its end: a request for it after that is refused. */
void *os_owner_memory(uint64_t bytes, uint64_t align, unsigned attributes)
{ return os_owner_memory_below(bytes, align, attributes, 0); }
void *os_owner_memory_below(uint64_t bytes, uint64_t align, unsigned attributes, uint64_t physical_limit)
{
    if ((admitted && (attributes & (OS_MEMORY_EL0_READ | OS_MEMORY_EL0_WRITE))) || !ledger_prepare()) return 0;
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
void *os_scheduler_owner_memory(uint64_t bytes, uint64_t align)
{
    if (scheduler_memory_base || admitted || !bytes || bytes > APP_REGION_LIMIT ||
        (align & (align - 1)) || !ledger_prepare()) return NULL;
    if (align < APP_REGION_BLOCK) align = APP_REGION_BLOCK;
    struct umem_request request = {
        .bytes = (bytes + APP_REGION_BLOCK - 1) & ~(APP_REGION_BLOCK - 1),
        .align = align, .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW,
        .access = UMEM_PROT_READ | UMEM_PROT_WRITE
    };
    uint64_t free_base, free_bytes;
    if (umem_largest(&ledger, &request, &free_base, &free_bytes) || free_bytes < request.bytes) return NULL;
    /* Keep the low end of the free extent available to application regions. */
    request.base = (free_base + free_bytes - request.bytes) & ~(align - 1);
    request.flags |= UMEM_AT;
    struct umem_buf backing;
    if (request.base < free_base || umem_alloc(&ledger, &request, &backing)) return NULL;
    void *memory = (void *)(uintptr_t)backing.base;
    memset(memory, 0, (size_t)backing.bytes);
    scheduler_memory_base = backing.base;
    scheduler_memory_bytes = backing.bytes;
    return memory;
}

static uint64_t *scheduler_kernel_block(uint64_t pa)
{
    unsigned slot = (unsigned)(pa / APP_REGION_GIB);
    struct umem_policy_table *table = slot == 1 ? &kernel_table : &policy_map.split[slot - 2];
    return table->l2 ? &table->l2[(pa - table->base) / APP_REGION_BLOCK] : NULL;
}

int os_scheduler_publish_memory(void)
{
    if (!scheduler_memory_base) return 0;
    uint64_t end = scheduler_memory_base + scheduler_memory_bytes;
    /* The app root, if built, used the ledger grant. Idle and other untagged
     * tasks need the same access in the kernel root before they enter EL0. */
    for (uint64_t pa = scheduler_memory_base; pa < end; pa += APP_REGION_BLOCK) {
        uint64_t *entry = scheduler_kernel_block(pa);
        if (!entry || *entry != KERNEL_BLOCK(pa)) return 0;
    }
    for (uint64_t pa = scheduler_memory_base; pa < end; pa += APP_REGION_BLOCK)
        SS_STACK_CALL(umem_cpu_ops.store, umem_cpu_el1.store)(umem_cpu_el1.ctx, scheduler_kernel_block(pa), KERNEL_BLOCK(pa) | APP_PTE_AP_EL0_RW);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, umem_cpu_el1.dsb_ish)(umem_cpu_el1.ctx);
    for (uint64_t pa = scheduler_memory_base; pa < end; pa += APP_REGION_BLOCK)
        SS_STACK_CALL(umem_cpu_ops.tlbi_va_all_asids, umem_cpu_el1.tlbi_va_all_asids)(umem_cpu_el1.ctx, pa);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, umem_cpu_el1.dsb_ish)(umem_cpu_el1.ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, umem_cpu_el1.isb)(umem_cpu_el1.ctx);
    return 1;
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
/* The application's space as a CPU space of the ledger: a mapping is EL0 access to the extent's blocks at its own address
 * (the space is identity mapped), and the ledger's record of it is what marks the extent as run-time memory. The entries
 * change between two valid descriptors, so every change ends with TLBI ASIDE1IS: one broadcast per request, the form the
 * soaks measured (docs/designs/application-memory-layout.md). */
_Static_assert(UMEM_PROT_READ == APP_REGION_READ && UMEM_PROT_WRITE == APP_REGION_WRITE && SS_ACCESS_READ == SS_MEMORY_READ &&
               SS_ACCESS_WRITE == SS_MEMORY_WRITE && SS_ACCESS_GPU_READ == SS_MEMORY_GPU_READ &&
               SS_ACCESS_GPU_WRITE == SS_MEMORY_GPU_WRITE && SS_ACCESS_UNCACHED == SS_MEMORY_UNCACHED, "access bits");
static int space_flush(void *s, uint64_t address, uint64_t bytes)
{
    (void)address; (void)bytes;
    SS_STACK_CALL(umem_cpu_ops.tlbi_asid, umem_cpu_el1.tlbi_asid)(0, ((struct app_space *)s)->asid);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, umem_cpu_el1.dsb_ish)(0);
    SS_STACK_CALL(umem_cpu_ops.isb, umem_cpu_el1.isb)(0);
    return UMEM_OK;
}
static int space_map(void *s, const struct umem_buf *b, uint64_t offset, uint64_t bytes, unsigned prot, uint64_t *address)
{
    if (app_space_set_access(s, &arena, &umem_cpu_el1, b->base + offset, bytes, prot)) return UMEM_INVALID;
    *address = b->base + offset;
    return space_flush(s, *address, bytes);
}
static int space_unmap(void *s, uint64_t address, uint64_t bytes)
{ return app_space_set_access(s, &arena, &umem_cpu_el1, address, bytes, 0) ? UMEM_HW : UMEM_OK; }
static const struct umem_space_ops space_ops = {UMEM_SPACE_CPU, space_map, space_unmap, space_flush, 0};
/* The memory service acquires whole 2 MiB blocks, prepares them outside the ledger's lock, and then maps the extent. */
/* The extent's access record marks memory a device class holds (os_memory_held_acquire): the bit is above the SS_ACCESS_*
 * bits and no space builder maps it, which read only the CPU bits. */
#define HELD 0x80u
_Static_assert(!(HELD & (SS_ACCESS_READ | SS_ACCESS_WRITE | SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE | SS_ACCESS_UNCACHED)),
               "the held mark is outside the access bits");
static int acquire(uint64_t bytes, unsigned access, unsigned held, uint64_t heap_end, uint64_t *base,
                   struct os_memory_prepare_times *times)
{
    const unsigned cpu = access & (APP_REGION_READ | APP_REGION_WRITE), uncached = access & SS_ACCESS_UNCACHED;
    const unsigned gpu = access & (SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE);
    const unsigned cpu_only = access & SS_MEMORY_CPU_ONLY;
    /* The CPU reads all memory. Write-back GPU output is not CPU-writable, because an evicted CPU line would overwrite
     * it; non-cacheable memory has no lines, so it may be written by both (include/sunstone_app.h). */
    if (!admitted || !bytes || bytes > APP_REGION_LIMIT - APP_REGION_FLOOR || !base || !(cpu & APP_REGION_READ) ||
        (access & ~(unsigned)(cpu | gpu | uncached | cpu_only)) ||
        ((gpu & SS_ACCESS_GPU_WRITE) && (cpu & APP_REGION_WRITE) && !uncached) ||
        (held && gpu) || (cpu_only && (held || gpu))) return UMEM_INVALID;
    struct umem_buf b;
    struct umem_request r = {.bytes = (bytes + APP_REGION_BLOCK - 1) & ~(APP_REGION_BLOCK - 1), .align = APP_REGION_BLOCK,
                             .owner = owner_asid, .access = (uint8_t)((access & ~cpu_only) | (held ? HELD : 0)),
                             .base = heap_end, .phys_min = heap_end, .flags = cpu_only ? UMEM_CPU_ONLY : 0,
                             .policy = uncached ? UMEM_NC : UMEM_WB,
                             /* GPU memory takes the GPU's ledger attributes: its device limit (umem_device_limit_set)
                              * and the 256 KiB page alignment of BRN 71317. */
                             .device_mask = gpu ? UMEM_DEV_GPU : 0};
    if (heap_end && !(heap_end & (APP_REGION_BLOCK - 1))) r.flags |= UMEM_AT;
    int s = umem_alloc(&ledger, &r, &b);
    if (s && (r.flags & UMEM_AT)) {
        r.flags &= ~UMEM_AT;
        s = umem_alloc(&ledger, &r, &b);
    }
    if (s) return s;
    if (times) {
        /* Each new acquire zeroes its entire extent before issuing any clean. */
        const uint64_t blocks = b.bytes / APP_REGION_BLOCK, start = ss_counter_ticks();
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
        while ((s = umem_prepare_step(&ledger, &b, APP_REGION_BLOCK)) == 0) {}
    }
    uint64_t address;
    SS_STACK_TABLE(umem_space_map.map, space_ops, map);
    SS_STACK_TABLE(umem_space_map.unmap, space_ops, unmap);
    SS_STACK_TABLE(umem_space_free.unmap, space_ops, unmap);
    SS_STACK_TABLE(umem_space_free.flush, space_ops, flush);
    if (s < 0 || (s = umem_map(&ledger, &b, &space_ops, &space, 0, b.bytes, cpu, &address)) != UMEM_OK) {
        (void)umem_free(&ledger, &b);
        return s < 0 ? s : UMEM_HW;
    }
    *base = address;
    return UMEM_OK;
}
int os_large_acquire(uint64_t bytes, unsigned access, uint64_t heap_end, uint64_t *base,
                     struct os_memory_prepare_times *times)
{ return acquire(bytes, access, 0, heap_end, base, times); }
int os_large_acquire_held(uint64_t bytes, unsigned access, uint64_t *base)
{ return acquire(bytes, access, 1, 0, base, NULL); }
/* Only an extent that os_large_acquire mapped has the space's mapping record, so the stack, the regions and the NPU pool,
 * which admission placed, are refused. Memory that a device space maps, such as a GPU queue's lease, stays: the ledger
 * would refuse to free it, so the CPU mapping is left as it is. Memory a device class holds is given back only by that
 * class (held 1), and the class's memory only so. */
int os_large_release(uint64_t base, unsigned held)
{
    struct umem_buf b;
    struct umem_extent e;
    if (!admitted || umem_lookup(&ledger, base, &b) || umem_describe(&ledger, &b, &e, 0) || e.owner != owner_asid)
        return UMEM_NOT_OWNED;
    if (!(e.access & HELD) != !held) return held ? UMEM_NOT_OWNED : UMEM_BUSY;
    const int maps = umem_device_maps(&ledger, &b);
    if (maps) return maps < 0 ? maps : UMEM_BUSY;
    SS_STACK_TABLE(umem_space_unmap.unmap, space_ops, unmap);
    SS_STACK_TABLE(umem_space_unmap.flush, space_ops, flush);
    SS_STACK_TABLE(umem_space_unmap.quiesced, space_ops, quiesced);
    const int s = umem_unmap(&ledger, &b, &space_ops, &space, base);
    return s ? s : umem_free(&ledger, &b);
}

/* A GPU queue lease (platform/a733/gpu_queue.c): memory that os_large_acquire took with GPU access, or an input of the
 * session that starts on a 2 MiB block, which the GPU reads: its blocks hold no other input or output, and nothing writes
 * them after the upload. The access is the SS_ACCESS_* bits.
 *
 * The queue builds its GPU tables once, from its leases, and keeps them for the session. A lease of acquired memory is
 * therefore recorded in the ledger as a mapping in that context's device space. The record makes
 * os_large_release refuse the memory while the context holds it. Each context removes its own record. */
static int queue_map(void *space, const struct umem_buf *b, uint64_t offset, uint64_t bytes, unsigned prot, uint64_t *address)
{
    (void)space; (void)bytes; (void)prot;
    *address = b->base + offset;
    return UMEM_OK;
}
static const struct umem_space_ops queue_space_ops = {UMEM_SPACE_DEVICE, queue_map, 0, 0, 0};
static int input_on_blocks(uint64_t address, uint64_t *bytes)
{
    unsigned inputs = 0, outputs = 0;
    const struct ss_input_fact *in = os_session_inputs(&inputs);
    const struct ss_output_fact *out = os_session_outputs(&outputs);
    if (address & (APP_REGION_BLOCK - 1)) return 0;
    for (unsigned i = 0; i < inputs; ++i) {
        if (in[i].address != address || !in[i].bytes) continue;
        const uint64_t end = (address + in[i].bytes + APP_REGION_BLOCK - 1) & ~(uint64_t)(APP_REGION_BLOCK - 1);
        for (unsigned j = 0; j < inputs; ++j)
            if (j != i && in[j].address < end && in[j].address + in[j].bytes > address) return 0;
        for (unsigned j = 0; j < outputs; ++j)
            if (out[j].address < end && out[j].address + out[j].bytes > address) return 0;
        *bytes = end - address;
        return 1;
    }
    return 0;
}
int os_large_gpu_lease(const void *context, uint64_t address, uint64_t *bytes, unsigned *access)
{
    if (!context || !bytes || !access) return 0;
    if (input_on_blocks(address, bytes)) {
        *access = SS_ACCESS_READ | SS_ACCESS_GPU_READ;
        return 1;
    }
    struct umem_buf b;
    struct umem_extent e;
    if (!admitted || umem_lookup(&ledger, address, &b) || umem_describe(&ledger, &b, &e, 0) ||
        e.owner != owner_asid || !(e.access & (SS_ACCESS_GPU_READ | SS_ACCESS_GPU_WRITE))) return 0;
    uint64_t gpu;
    SS_STACK_TABLE(umem_space_map.map, queue_space_ops, map);
    SS_STACK_TABLE(umem_space_map.unmap, queue_space_ops, unmap);
    if (umem_map(&ledger, &b, &queue_space_ops, (void *)context, 0, e.bytes,
                 UMEM_PROT_READ | (e.access & SS_ACCESS_GPU_WRITE ? UMEM_PROT_WRITE : 0), &gpu)) return 0;
    *bytes = e.bytes;
    *access = e.access & ~HELD;
    return 1;
}

int os_large_gpu_lease_drop(const void *context, uint64_t address)
{
    uint64_t bytes;
    if (input_on_blocks(address, &bytes)) return 1;
    struct umem_buf b;
    SS_STACK_TABLE(umem_space_unmap.unmap, queue_space_ops, unmap);
    SS_STACK_TABLE(umem_space_unmap.flush, queue_space_ops, flush);
    SS_STACK_TABLE(umem_space_unmap.quiesced, queue_space_ops, quiesced);
    return context && umem_lookup(&ledger, address, &b) == UMEM_OK &&
        umem_unmap(&ledger, &b, &queue_space_ops, (void *)context, address) == UMEM_OK;
}

/* ---- The device ranges the EL3 terminal cleans (apps/os/device-ranges.h) ---- */
uint64_t os_device_ranges_head;
/* The counter at the start and end of each core's walk of the published ranges in the return terminal (cores 0 to 7, two words each);
 * the terminal writes and cleans them, the runner copies them out. */
uint64_t os_cpu_return_walk[16];
static struct os_device_range_page *range_tail;
int os_device_range_publish(uint64_t base, uint64_t bytes)
{
    if (ledger_ready <= 0 || !bytes || ((base | bytes) & 63) || base < UINT64_C(0x42200000) || base + bytes < base ||
        base + bytes > APP_REGION_LIMIT) return 0;
    taskENTER_CRITICAL();
    int ok = 1;
    if (!range_tail || range_tail->count == OS_DEVICE_RANGES_PER_PAGE) {
        struct umem_buf b;
        struct umem_request r = {.bytes = sizeof(struct os_device_range_page), .align = 4096, .owner = UMEM_OWNER_KERNEL, .flags = UMEM_RAW,
                                  .phys_max = UINT64_C(1) << 32};   /* the runner reads the pages over FEL, which has 32-bit addresses */
        if (umem_alloc(&ledger, &r, &b) == 0) {
            struct os_device_range_page *page = (struct os_device_range_page *)(uintptr_t)b.base;
            memset(page, 0, sizeof *page);
            if (range_tail) {
                range_tail->next = b.base;
                if (!aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE, (uintptr_t)range_tail, sizeof *range_tail)) ok = 0;
            } else os_device_ranges_head = b.base;
            range_tail = page;
        } else ok = 0;
    }
    if (ok) {
        range_tail->range[range_tail->count] = (struct os_device_range){base, bytes};
        __atomic_store_n(&range_tail->count, range_tail->count + 1, __ATOMIC_RELEASE);
        __asm__ volatile("dsb sy" ::: "memory");
        /* The runner reads the page over FEL after the return; cached lines do not survive it. */
        if (!aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE, (uintptr_t)range_tail, sizeof *range_tail)) ok = 0;
    }
    taskEXIT_CRITICAL();
    return ok;
}

uint64_t os_space_kernel_ttbr;
uint8_t os_space_active;
volatile uint8_t os_space_app_init_active;
__attribute__((noinline)) void os_space_refuse_create(void)
{
    /* A task created by a direct FreeRTOS call inside the application's init hook has no space to take. The failure ends the
     * session; the task is never served (the failure return stops every task). */
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|OS_SPACE_REFUSED,OS_SPACE_REFUSED,__builtin_return_address(0));
}

static uint64_t owner_ttbr;          /* the application's tag points here */

/* A task waiting for a region: a node on its stack, linked into the list while the wait lasts, inside the kernel
 * critical section that the loader's wake-up takes. */
struct large_waiter { TaskHandle_t task; unsigned region, gave; struct large_waiter *next; };
static struct large_waiter *large_waiters;

struct large_slot *os_large_slot_mutable(unsigned index) { return index < slot_count ? &slots[index] : 0; }
const struct ss_large_region *os_large_record(unsigned index)
{ return index < slot_count ? &large_records[index] : 0; }

/* The space's tag value; the hook installs it at the switch to a tagged task. */
static void install_space(uint64_t kernel_ttbr)
{
    os_space_kernel_ttbr = kernel_ttbr;
    owner_ttbr = app_space_ttbr0(&space);
    __atomic_store_n(&os_space_active, 1, __ATOMIC_RELEASE);
}
const uint64_t *os_large_tag(void) { return admitted ? &owner_ttbr : 0; }

/* Every task of the application carries the tag, with or without a space: it tells the runtime that index 0 of the task
 * is the application's, and the task-switch hook acts on it only once a space is installed. The kernel places a tagged
 * task below the service tasks on a service core (include/os_space.h os_space_placed_priority). */
const void *os_large_task_tag(void) { return &owner_ttbr; }
void ss_large_attach(void *task)
{
    if (task) vTaskSetApplicationTaskTag((TaskHandle_t)task, (TaskHookFunction_t)(uintptr_t)os_large_task_tag());
}

static unsigned state_of(unsigned i) { return __atomic_load_n(&slots[i].state, __ATOMIC_ACQUIRE); }

void *ss_large_base(unsigned index, size_t *bytes)
{
    if (index >= slot_count || state_of(index) != SS_LARGE_READY) return 0;
    if (bytes) *bytes = (size_t)slots[index].bytes;
    return (void *)(uintptr_t)slots[index].base;
}

int ss_large_status(unsigned index, struct ss_large_status *out)
{
    if (index >= slot_count || !out) return -1;
    out->state = state_of(index);
    out->error = slots[index].error;
    out->loaded = __atomic_load_n(&slots[index].loaded, __ATOMIC_RELAXED);
    out->total = slots[index].total;
    uint64_t end = slots[index].finished_us ? slots[index].finished_us : 0;
    out->elapsed_us = end ? end - slots[index].started_us : 0;
    out->copy_us = slots[index].copy_us; out->digest_us = slots[index].digest_us;
    return 0;
}

void os_large_finish(unsigned index, unsigned state, uint32_t error)
{
    if (index >= slot_count) return;
    slots[index].error = error;
    __atomic_store_n(&slots[index].state, state, __ATOMIC_RELEASE);
#ifdef SUNSTONE_SYSINFO
    os_obs_large(index);
#endif
    taskENTER_CRITICAL();           /* a waiter leaves the list in the same critical section */
    for (struct large_waiter *w = large_waiters; w; w = w->next)
        if (w->region == index) {
            w->gave = 1;
            xTaskNotifyGiveIndexed(w->task, SS_NOTIFY_DEADLINE);
        }
    taskEXIT_CRITICAL();
}

int ss_large_wait(unsigned index, uint64_t timeout_us)
{
    if (index >= slot_count) return -1;
    struct large_waiter self = {xTaskGetCurrentTaskHandle(), index, 0, 0};
    taskENTER_CRITICAL();
    self.next = large_waiters;
    large_waiters = &self;
    taskEXIT_CRITICAL();
    TickType_t ticks = (TickType_t)((timeout_us + 999) / 1000), start = xTaskGetTickCount();
    int result = 0;
    for (;;) {
        unsigned state = state_of(index);
        if (state == SS_LARGE_READY) { result = 1; break; }
        if (state == SS_LARGE_FAILED) { result = -1; break; }
        TickType_t used = xTaskGetTickCount() - start;
        if (used >= ticks) break;
        (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE, pdTRUE, ticks - used);
    }
    taskENTER_CRITICAL();
    for (struct large_waiter **w = &large_waiters; *w; w = &(*w)->next)
        if (*w == &self) { *w = self.next; break; }
    /* A notification the loader gave after the wait returned would end the application's next wait on index 0. */
    if (self.gave) (void)ulTaskNotifyTakeIndexed(SS_NOTIFY_DEADLINE, pdTRUE, 0);
    taskEXIT_CRITICAL();
    return result;
}
