/* Admission of the application's large regions through the ledger (docs/designs/large-app-regions.md).
 * It runs once, on one core, before the scheduler starts. The records come from the session
 * (SS_EXTENT_LARGE); the usable upper memory comes from the board: the ranges that the DRAM
 * decode check passed. */
#include "app_large.h"
#include "../board/application.h"
#include "sunstone_crumb.h"
#include "os.h"
#include "application.h"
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
/* The large regions a session page can list, and the view's entries: those regions, the session's inputs and outputs, and
 * six extents of the OS in the application's space (the main stack, the NPU reservation, the published result record, the
 * thermal reading table, the headset's state and the scheduler backing). A GPU image can also map the service client
 * table and the peer records with their stacks. */
#define LARGE_CAPACITY SS_SESSION_LARGE_MAX
enum { LEDGER_CAPACITY = SS_SESSION_LARGE_MAX + SS_SESSION_FACTS_MAX + 6u
#ifdef SUNSTONE_A733_OS_GPU
    + 2u
#endif
};
static struct large_slot slots[LARGE_CAPACITY];
static struct app_region_entry view_entries[LEDGER_CAPACITY];
/* The ledger of the unified memory allocator (docs/designs/unified-memory.md). Its first entries come from this array;
 * it carves the pages for the rest from the memory it manages. The chunk policy bytes cover the DRAM the ledger can
 * hold, 2 MiB each, from the first byte of usable memory to the end of the installed memory. */
#define UMEM_FIRST_CELLS 64u
static uint8_t umem_cells[UMEM_FIRST_CELLS * 128] __attribute__((aligned(16)));
static struct umem ledger;
static struct umem_el1_map policy_map;
static struct umem_policy_table kernel_table, application_tables[APP_REGION_SLOTS];
static uint8_t chunk_policy[(APP_REGION_LIMIT - APP_REGION_FLOOR) / UMEM_CHUNK];
/* The application's regions as the space builder reads them: a snapshot of the owner's extents from the ledger. */
static struct app_region_ledger view;
/* One space: the root and a level-2 table per upper slot, the most it can need (app_region.h). */
static uint64_t arena_pages[APP_SPACE_PAGES][512] __attribute__((aligned(4096)));
static struct app_table_arena arena;
static struct app_space space;
static unsigned slot_count;
static int admitted, ledger_ready;
static void *main_stack;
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
void *os_large_main_stack(void) { return main_stack; }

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
/* The application image area (docs/designs/application-memory-layout.md, "Application image area"): the link script places
 * the application's text, read-only data, and data with bss from __app_image_start, each part on a 2 MiB boundary. An
 * image without the area leaves the symbols undefined, and they are zero. */
extern const char __app_image_start[] __attribute__((weak)), __app_image_end[] __attribute__((weak));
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
    kernel_table = (struct umem_policy_table){.l2 = os_kernel_l2_mutable()};
    ledger_ready = -1;
    if (!count || umem_policy_init(&policy_map, &umem_cpu_el1, os_kernel_l1_mutable(), &kernel_table, 0) ||
        umem_init(&ledger, &umem_boot_hooks, umem_cells, sizeof umem_cells / umem_cell_bytes(), chunk_policy,
                  APP_REGION_FLOOR, sizeof chunk_policy, ranges, count)) return 0;
    uint64_t mmfr0, tcr;
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1\n mrs %1, tcr_el1" : "=r"(mmfr0), "=r"(tcr));
    app_asid_pool_init(&asids, mmfr0, tcr);
    owner_asid = app_asid_alloc(&asids);
    if (!owner_asid || !image_area_take()) return 0;
    /* The run's inputs and outputs, at addresses the host or the build chose, precede every allocation, including table
     * storage and a host constructed before application admission. The application reads an input and writes an output. */
    unsigned inputs = 0, outputs = 0;
    const struct ss_input_fact *in = os_session_inputs(&inputs);
    const struct ss_output_fact *out = os_session_outputs(&outputs);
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
struct export_state { unsigned count, refused; uint16_t owner; };
int os_headset_memory(void) __attribute__((weak));   /* in the headset library, which an image links only for the headset */
int os_thermal_memory(void);                          /* the thermal reading table (apps/os/thermal.c) */
static int export_one(void *ctx, const struct umem_extent *e)
{
    struct export_state *x = ctx;
    if (e->owner == UMEM_OWNER_KERNEL && !e->access) return 0;
    if (x->count >= LEDGER_CAPACITY) { x->refused = 1; return 1; }
    view_entries[x->count++] = (struct app_region_entry){e->base, e->bytes, x->owner, e->access};
    return 0;
}
static int export_regions(uint16_t owner)
{
    struct export_state x = {0, 0, owner};
    view = (struct app_region_ledger){.entry = view_entries, .capacity = LEDGER_CAPACITY};
    memset(view_entries, 0, sizeof view_entries);
    (void)umem_for_each(&ledger, owner, export_one, &x);
    if (!x.refused) (void)umem_for_each(&ledger, UMEM_OWNER_KERNEL, export_one, &x);
    /* The table builder scans the view once per block it maps: it sees the exported entries, not the storage sized for
     * the most a session can describe. */
    view.capacity = x.count;
    return !x.refused;
}

static void install_space(uint64_t kernel_ttbr);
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
    large_records = os_session_extent(board_session_sealed(), SS_EXTENT_LARGE, &record_bytes);
    unsigned count = (unsigned)(record_bytes / sizeof(struct ss_large_region));
    if (admitted) return large_failed(1);
    uint64_t ttbr;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr));
    /* The table's pages may be unmapped at EL1, so its entries come from the platform's copy (os_space.h). */
    static uint64_t base_l1[512], base_l2[512];
    os_kernel_l1_head(base_l1);
    os_kernel_l2_slot1(base_l2);
    /* Every application takes its published result record from the ledger, and its main stack too, with a guard block
     * below. */
    if (!ledger_prepare()) return large_failed(3);
    os_kernel_l1_head(base_l1);
    os_kernel_l2_slot1(base_l2);
    if (!owner_asid || count > LARGE_CAPACITY || record_bytes % sizeof(struct ss_large_region)) return large_failed(2);
    if (large_admit_with(&region_allocator, owner_asid, large_records, count, slots, LARGE_CAPACITY)) return large_failed(7);
    /* The NPU's reservation comes from what the regions left: the largest extent it can address, trimmed to what the runtime
     * places. It belongs to the application and is mapped in its space. A refusal is recorded and leaves the NPU unprepared
     * (os_npu_start refuses); it does not stop the application. */
    if (!os_npu_pool_prepare(&ledger, owner_asid)) return large_failed(9);
    /* The device owners whose memory the application's tasks reach take it now, before the tables are built
     * (owner-memory.h): the thermal reading table and the headset's state in a session that grants the headset. */
#ifdef SUNSTONE_A733_OS_GPU
    os_gpu_client_memory();
#endif
    if (!os_thermal_memory() ||
        (os_headset_memory && !os_headset_memory())) return large_failed(10);
    /* Results and responses the application writes for the host (apps/os/application.c). */
    if (!os_result_memory() || !os_host_memory()) return large_failed(11);
    /* Every output starts zeroed, in the window as in upper memory, which the kernel's tables map at EL1. */
    {
        unsigned outputs = 0;
        const struct ss_output_fact *out = os_session_outputs(&outputs);
        for (unsigned i = 0; i < outputs; ++i) memset((void *)(uintptr_t)out[i].address, 0, (size_t)out[i].bytes);
    }
    /* The main stack: a 2 MiB block that the guard owner holds below it, so that an overflow is an EL0 fault in memory
     * no space maps. The stack is at the bottom of its own block, whose size bounds the stack the init hook may ask for
     * (ss_main_task), which runs after the tables are built. In an image without an application, or where no extent is
     * free, the static stack stays. */
    if (ss_application.main) {
        uint64_t base, bytes;
        if (region_take(0, APP_REGION_GUARD_OWNER, 2 * APP_REGION_BLOCK, 0, &base, &bytes) == 0) {
            (void)region_give(0, APP_REGION_GUARD_OWNER, base);
            if (region_take_at(APP_REGION_GUARD_OWNER, base, APP_REGION_BLOCK, 0) == 0 &&
                region_take_at(owner_asid, base + APP_REGION_BLOCK, APP_REGION_BLOCK, APP_REGION_READ | APP_REGION_WRITE) == 0)
                main_stack = (void *)(uintptr_t)(base + APP_REGION_BLOCK);
            else
                (void)region_give(0, APP_REGION_GUARD_OWNER, base);     /* give back what the pair took */
        }
    }
    arena = (struct app_table_arena){arena_pages, (uintptr_t)arena_pages, APP_SPACE_PAGES, 0};
    /* Device admission may have converted chunks since the first snapshot. */
    os_kernel_l1_head(base_l1);
    os_kernel_l2_slot1(base_l2);
    const uint64_t *base_tables[APP_REGION_SLOTS] = {base_l2};
    for (unsigned slot = 2; slot < 2 + UMEM_POLICY_UPPER_SLOTS; ++slot)
        if (policy_map.split_mask & (1u << (slot - 2))) base_tables[slot - 1] = policy_map.split[slot - 2].l2;
    /* Private level-2 pages for every slot, so that run-time memory (os_large_acquire) changes only block entries. */
    int built = export_regions(owner_asid) && app_space_build_tables(&space, &arena, base_l1, base_tables, &view,
        owner_asid, owner_asid, APP_SPACE_PRIVATE_TABLES) == 0;
    if (!built) {
        for (unsigned i = 0; i < count; ++i) if (slots[i].bytes) region_give(0, owner_asid, slots[i].base);
        memset(slots, 0, sizeof *slots * count);
        return large_failed(8);
    }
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
 * service's tables, a published device range) take it; admission takes it too, uncontended. */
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
        umem_cpu_el1.store(umem_cpu_el1.ctx, scheduler_kernel_block(pa), KERNEL_BLOCK(pa) | APP_PTE_AP_EL0_RW);
    umem_cpu_el1.dsb_ish(umem_cpu_el1.ctx);
    for (uint64_t pa = scheduler_memory_base; pa < end; pa += APP_REGION_BLOCK)
        umem_cpu_el1.tlbi_va_all_asids(umem_cpu_el1.ctx, pa);
    umem_cpu_el1.dsb_ish(umem_cpu_el1.ctx);
    umem_cpu_el1.isb(umem_cpu_el1.ctx);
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
    umem_cpu_el1.tlbi_asid(0, ((struct app_space *)s)->asid);
    umem_cpu_el1.dsb_ish(0);
    umem_cpu_el1.isb(0);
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
                             .policy = uncached ? UMEM_NC : UMEM_WB};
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
volatile uint8_t os_space_explicit[configNUMBER_OF_CORES];
const void *volatile os_space_explicit_space[configNUMBER_OF_CORES];
__attribute__((noinline)) void os_space_refuse_create(void)
{
    /* A task created by a direct FreeRTOS call inside the application's init hook has no space to take. The failure ends the
     * session; the task is never served (the failure return stops every task). */
    board_fail_at(SUNSTONE_CRUMB_FAIL_RETURN|SUNSTONE_CRUMB_FAIL_APPLICATION<<12|OS_SPACE_REFUSED,OS_SPACE_REFUSED,__builtin_return_address(0));
}
TaskHandle_t os_task_create_static_affinity_set(const void *space,TaskFunction_t entry,const char *name,uint32_t stack_words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb,UBaseType_t affinity)
{
    const unsigned core=portGET_CORE_ID();
    taskENTER_CRITICAL();
    os_space_explicit_space[core]=space;os_space_explicit[core]=1;       /* traceTASK_CREATE tags the task inside the creation, before any core can run it */
    TaskHandle_t h=xTaskCreateStaticAffinitySet(entry,name,stack_words,arg,priority,stack,tcb,affinity);
    os_space_explicit[core]=0;os_space_explicit_space[core]=NULL;
    taskEXIT_CRITICAL();
    return h;
}
TaskHandle_t os_task_create_static(const void *space,TaskFunction_t entry,const char *name,uint32_t stack_words,
    void *arg,UBaseType_t priority,StackType_t *stack,StaticTask_t *tcb)
{
    const unsigned core=portGET_CORE_ID();
    taskENTER_CRITICAL();
    os_space_explicit_space[core]=space;os_space_explicit[core]=1;       /* traceTASK_CREATE tags the task inside the creation, before any core can run it */
    TaskHandle_t h=xTaskCreateStatic(entry,name,stack_words,arg,priority,stack,tcb);
    os_space_explicit[core]=0;os_space_explicit_space[core]=NULL;
    taskEXIT_CRITICAL();
    return h;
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

void ss_large_attach(void *task)
{
    /* Every task of the application carries the tag, with or without a space: it tells the runtime that index 0 of
     * the task is the application's, and the task-switch hook acts on it only once a space is installed. */
    if (task) vTaskSetApplicationTaskTag((TaskHandle_t)task, (TaskHookFunction_t)(uintptr_t)&owner_ttbr);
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
