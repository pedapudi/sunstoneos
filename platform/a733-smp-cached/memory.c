#include "a733_cached_memory.h"
#include "../../include/os_space.h"
#include "a733_cpu_coherence.h"
#include "a733_cpu_start.h"
#include "a733_device_memory_layout.h"
#include "os_memory_tables.h"
#if defined(SUNSTONE_A733_OS) && defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
#include "umem.h"
#include "umem_cpu.h"
#include "sunstone_stack_callbacks.h"
#include "app_region.h"
#include "aarch64_device_memory.h"
extern struct umem *os_large_umem(void);
extern const struct app_space *os_large_space(void);
#endif
#ifdef SUNSTONE_A733_OS
#include "../../apps/os/application.h"
#endif
#if defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
#include "a733_usb_memory.h"
#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY) || defined(SUNSTONE_CAMERA_EXTERNAL_POOL)
#error "USB class memory requires its own fixed pool profile"
#endif
#endif
/* Physical pools use 2 MiB level-2 blocks, so one translation per block
 * checks their attributes at admission. The generic USB application alias
 * uses separate level-3 pages and is outside those allocator checks.
 * checks/usb-memory.py verifies its page permissions and physical targets. */
const uintptr_t a733_local_pool_stride = (uintptr_t)2 << 20;
#if defined(A733_GPU_OUTPUT_EL0_READ_ONLY) && defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
#error "The read-only GPU output view rewrites local-layout entries; the extended layout has none"
#endif
#define TABLE __attribute__((section(".bss.a733_cached_tables"),aligned(4096)))
#define BIT(n) (UINT64_C(1) << (n))
uint64_t a733_cached_el3_l1[512] TABLE, a733_cached_el3_l2[512] TABLE;
uint64_t a733_cached_el3_l3[512] TABLE;
uint64_t a733_cached_el1_l1[512] TABLE, a733_cached_el1_l2[512] TABLE;
#if defined(SUNSTONE_A733_OS)
uint64_t a733_cached_table_alias_l3[512] TABLE;
/* The level-2 pages of slots 2 and 3, used when the application image area lies in them (area_tables). */
uint64_t a733_cached_el1_area_l2[2][512] TABLE;
uint64_t *os_kernel_l1_mutable(void) { return (uint64_t *)(uintptr_t)OS_KERNEL_TABLE_ALIAS_BASE; }
uint64_t *os_kernel_l2_mutable(void) { return (uint64_t *)(uintptr_t)(OS_KERNEL_TABLE_ALIAS_BASE + 4096); }
#ifdef SUNSTONE_A733_OS_STACK_WATERMARK
__attribute__((used, retain)) uint32_t os_el1_stack_used_bytes(unsigned core)
{
    if (core >= OS_EL1_STACK_CORES) return UINT32_MAX;
    uintptr_t base = OS_EL1_STACK_BASE + core * OS_EL1_STACK_STRIDE + OS_EL1_STACK_PAGE;
    for (unsigned offset = 0; offset < A733_CONTINUE_STACK_BYTES; offset += sizeof(uint64_t)) {
        uint64_t word;
        /* The runtime C and exception frames use the same mapping. Inspect
         * raw memory without assuming the effective type of the frame. */
        __asm__ volatile("ldr %0, [%1]" : "=r"(word) : "r"(base + offset) : "memory");
        if (word != OS_EL1_STACK_WATERMARK) return A733_CONTINUE_STACK_BYTES - offset;
    }
    return 0;
}
#endif
#endif
#if defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
uint64_t a733_cached_usb_el1_l3[A733_USB_MEMORY_ALIAS_TABLES][512] TABLE;
#endif
/* Word 0 holds the EL1 table sum; the rest keeps the line to itself. Code
 * names it last so that it follows the table pages (checks/cpu-table-walks.py). */
uint64_t a733_cached_el1_table_sum[8] __attribute__((section(".bss.a733_cached_tables"),aligned(64)));
/* Non-OS profiles keep snapshots because the monitor identity mapping is
 * inaccessible at EL1. OS readers use the protected alias of the live tables. */
static uint64_t el1_l1_head[16];
void os_kernel_l1_head(uint64_t out[16])
{
#if defined(SUNSTONE_A733_OS)
    const uint64_t *source = os_kernel_l1_mutable();
#else
    const uint64_t *source = el1_l1_head;
#endif
    for (unsigned i = 0; i < 16; ++i) out[i] = source[i];
}
static uint64_t el1_l2_copy[512];          /* Non-OS snapshot of level-1 slot 1's level-2 table. */
void os_kernel_l2_slot1(uint64_t out[512])
{
#if defined(SUNSTONE_A733_OS)
    const uint64_t *source = os_kernel_l2_mutable();
#else
    const uint64_t *source = el1_l2_copy;
#endif
    for (unsigned i = 0; i < 512; ++i) out[i] = source[i];
}
extern unsigned char __tables_start[], __tables_end[], __bss_end[], __heap_end[];
extern unsigned char __device_pool_start[], __device_pool_end[];
#if defined(SUNSTONE_A733_OS)
extern unsigned char __os_rodata_block[];
extern unsigned char a733_cpu_el1_stacks[];
#endif
extern unsigned char __uncached_pool_start[], __uncached_pool_end[];
/* DRAM above the boot image that EL1 maps when this boot's decode check
 * passes: level-2 blocks below 0x80000000, level-1 blocks from there. The same
 * table is the list the check receives and drives the entry writes. The
 * extended layout already maps 0x48000000-0x79000000 with its pools. */
#if !defined(SUNSTONE_CAMERA_EXTERNAL_POOL)
static const struct a733_dram_range dram_map[] = {
#if !defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
    {UINT64_C(0x48000000), UINT64_C(0x79000000) - UINT64_C(0x48000000)},
#endif
    {UINT64_C(0x80000000), A733_DRAM_APP_END - UINT64_C(0x80000000)},
};
#define DRAM_MAP_RANGES (unsigned)(sizeof dram_map / sizeof dram_map[0])
/* The one word the decode check writes: kernel memory (EL3 bss), outside every range above. */
static uint64_t dram_probe_scratch[1];
#endif
/* No image links drivers/dram/a733_dram_decode.c yet, so this default is the
 * one definition in every image: no decode evidence, so no entry above the
 * current map. The driver's definition, which has the same declaration in
 * a733_dram.h, replaces it in an image that links the driver. */
__attribute__((weak)) int a733_dram_decode_check(const struct a733_dram_range *ranges, unsigned count, uint64_t *scratch, unsigned scratch_words)
{
    (void)ranges; (void)count; (void)scratch; (void)scratch_words;
    return 0;
}

#if defined(SUNSTONE_A733_OS)
/* The application image area (docs/designs/application-memory-layout.md, "Application image area"): the link script places
 * the application's text, read-only data, and data with bss in 2 MiB blocks from __app_image_start. An image without the
 * area leaves the symbols undefined, and they are zero. */
extern const char __app_image_start[] __attribute__((weak)), __app_rodata_start[] __attribute__((weak)),
    __app_data_start[] __attribute__((weak)), __app_image_end[] __attribute__((weak));
/* Each level-1 slot the area occupies becomes a level-2 table of 2 MiB blocks with the slot's attributes, mapped as the
 * image's own blocks are: text read-only and executable at EL1 and EL0 (AP[2:1] = 0b11, PXN and UXN clear), read-only data
 * read-only and execute-never, data read-write at EL1 and EL0 and execute-never. Every task reaches them, whatever its
 * space, as it reaches the core's blocks: kernel code that runs in any task links and unlinks the application's task
 * records, which lie in its bss. The slot must be mapped already: the DRAM decode check passed there. */
static int area_tables(void)
{
    const uint64_t text = (uintptr_t)__app_image_start, rodata = (uintptr_t)__app_rodata_start,
                   data = (uintptr_t)__app_data_start, end = (uintptr_t)__app_image_end;
    if (text == end) return 1;
    if (((text | rodata | data | end) & UINT64_C(0x1fffff)) || text < UINT64_C(0x80000000) || rodata < text ||
        data < rodata || end < data || end > UINT64_C(0x100000000)) return 0;
    for (uint64_t slot = text >> 30; slot <= (end - 1) >> 30; ++slot) {
        const uint64_t block = a733_cached_el1_l1[slot];
        if ((block & 3) != 1) return 0;
        uint64_t *page = a733_cached_el1_area_l2[slot - 2];
        for (unsigned j = 0; j < 512; ++j) {
            const uint64_t pa = (slot << 30) + (uint64_t)j * 0x200000;
            uint64_t d = (block & ~UINT64_C(0x0000ffffc0000000)) | pa;
            if (pa >= text && pa < rodata) d = (d | (UINT64_C(3) << 6)) & ~(BIT(53) | BIT(54));
            else if (pa >= rodata && pa < data) d |= UINT64_C(3) << 6;
            else if (pa >= data && pa < end) d |= UINT64_C(1) << 6;
            page[j] = d;
        }
        a733_cached_el1_l1[slot] = (uintptr_t)page | 3;
    }
    return 1;
}
#endif

int a733_cached_memory_prepare(void)
{
    uint64_t el, sctlr3, sctlr1, daif, mpidr; unsigned core;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    if (el != 12) return 0;
    __asm__ volatile("mrs %0, sctlr_el3\n mrs %1, sctlr_el1\n mrs %2, daif\n mrs %3, mpidr_el1"
        : "=r"(sctlr3), "=r"(sctlr1), "=r"(daif), "=r"(mpidr));
    if (((sctlr3 | sctlr1) & UINT64_C(0x02001005)) || (daif & 0x3c0) != 0x3c0 ||
        !a733_cpu_index(mpidr, &core) || core) return 0;
    uintptr_t wb = (uintptr_t)__device_pool_start, we = (uintptr_t)__device_pool_end;
    uintptr_t nc = (uintptr_t)__uncached_pool_start, ne = (uintptr_t)__uncached_pool_end;
#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
    struct a733_device_memory_layout layout;
    if (!a733_device_memory_tables_admitted(&layout) ||
        (uintptr_t)__bss_end > (uintptr_t)__heap_end || (uintptr_t)__heap_end > 0x42000000 ||
        wb != layout.wb_start || we != layout.wb_end || nc != layout.nc_start || ne != layout.nc_end) return 0;
#elif defined(SUNSTONE_CAMERA_EXTERNAL_POOL)
    if(!a733_camera_memory_admitted() || wb!=A733_CAMERA_POOL_START || we!=A733_CAMERA_POOL_END ||
       nc!=ne || (uintptr_t)__bss_end>(uintptr_t)__heap_end ||
       (uintptr_t)__heap_end>0x41f00000)return 0;
#elif defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
    /* These are immutable linker allocations, not physical RAM discovery.
     * The runner establishes launch authority before this image executes. */
    if(
#if defined(SUNSTONE_USB_LEDGER_MEMORY) && SUNSTONE_USB_LEDGER_MEMORY
       nc!=ne ||
#else
       nc!=A733_USB_MEMORY_BASE || ne!=A733_USB_MEMORY_END ||
#endif
       (uintptr_t)__bss_end>(uintptr_t)__heap_end || (uintptr_t)__heap_end>wb ||
       we<wb || (we!=wb && ((wb|we)&4095 || we>0x41f00000)))return 0;
#else
#if defined(SUNSTONE_NPU_LARGE_GRAPH)
    if (!a733_device_memory_local_pool_valid(wb, we)) return 0;
#endif
    if ((uintptr_t)__bss_end > (uintptr_t)__heap_end || (uintptr_t)__heap_end > wb || we < wb ||
        (we != wb && ((wb | we) & 4095 || we > 0x41f00000)) ||
        (ne != nc && (nc != 0x41c00000 || ne != 0x41e00000 || we > nc))) return 0;
#endif
    /* With the MMU off, EL3 addresses the Secure space. Remove any Secure line
     * over the table section before the first descriptor write, so no later
     * eviction or publication writes stale data over a descriptor. */
    uint64_t now;
    __asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(now));
    #if defined(SUNSTONE_A733_OS)
    /* Clear stale Secure aliases before the guarded Nonsecure EL1 stacks are installed. */
    const uintptr_t stack_backing = (uintptr_t)a733_cpu_el1_stacks;
    const uintptr_t stack_backing_end = stack_backing + sizeof(a733_cpu_el1_stacks);
    if (a733_cpu_coherence_flush(stack_backing, sizeof(a733_cpu_el1_stacks), now + 240000) != 1) return 0;
#endif
    if (a733_cpu_coherence_flush((uintptr_t)__tables_start,
            (uintptr_t)__tables_end - (uintptr_t)__tables_start, now + 240000) != 1) return 0;
    if (a733_cpu_coherence_tables(a733_cached_el3_l1, a733_cached_el3_l2,
            (uintptr_t)a733_cached_el3_l2, 3) != 1 ||
        a733_cpu_coherence_tables(a733_cached_el1_l1, a733_cached_el1_l2,
            (uintptr_t)a733_cached_el1_l2, 1) != 1) return 0;
#if defined(SUNSTONE_A733_OS)
    /* The OS text takes as many level-2 blocks from 0x41000000 as its linked code needs, and read-only data starts at the
     * next block (apps/os/sealed-link.patch). The builder above maps the first block as text in both regimes; every
     * further text block gets the same entry at its own address, so EL3 and EL1 execute the whole text and neither
     * writes it. */
    const uintptr_t text_end = (uintptr_t)__os_rodata_block;
    /* The read-only block after the text ends below the storage session at 0x41f00000, which lies in RAM. */
    if (text_end < UINT64_C(0x41200000) || (text_end & UINT64_C(0x1fffff)) || text_end + 0x200000 > UINT64_C(0x41f00000))
        return 0;
    for (uintptr_t a = UINT64_C(0x41200000); a < text_end; a += 0x200000) {
        const unsigned i = (unsigned)((a - UINT64_C(0x40000000)) >> 21);
        a733_cached_el3_l2[i] = a733_cached_el3_l2[8] - UINT64_C(0x41000000) + a;
        a733_cached_el1_l2[i] = a733_cached_el1_l2[8] - UINT64_C(0x41000000) + a;
    }
    /* Read-only data, the application tables and the sealed session have their own level-2 block, the OS link script's RODATA
     * (apps/os/sealed-link.patch). AP = 0b11 makes it read-only at EL1 and EL0, and UXN and PXN make it execute-never
     * at both; it stays write-back inner shareable and one block entry. EL3 keeps its entry: it writes the sealed
     * session with translation off. */
    a733_cached_el1_l2[(text_end - UINT64_C(0x40000000)) >> 21] |=
        (UINT64_C(3) << 6) | BIT(53) | BIT(54);
#endif
#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
    /* Both regimes use identical memory attributes. New EL1 blocks deny EL0. */
    for (uintptr_t a = wb; a < ne; a += 0x200000) {
        unsigned i = (unsigned)((a - 0x40000000) >> 21);
        uint64_t common = a | BIT(54) | BIT(10) | (UINT64_C(3) << 8) | 1 |
            (a < we ? UINT64_C(4) : UINT64_C(8));
        a733_cached_el3_l2[i] = common | BIT(5) | BIT(6);
        a733_cached_el1_l2[i] = common | BIT(53);
    }
#elif defined(SUNSTONE_CAMERA_EXTERNAL_POOL)
    for(uintptr_t a=wb;a<we;a+=0x200000){
        unsigned i=(unsigned)((a-0x40000000)>>21);
        uint64_t common=a|BIT(54)|BIT(10)|(UINT64_C(3)<<8)|5;
        a733_cached_el3_l2[i]=common|BIT(5)|BIT(6);
        a733_cached_el1_l2[i]=common|BIT(53);
    }
#else
#if !defined(SUNSTONE_USB_HOST_GENERIC) || !SUNSTONE_USB_HOST_GENERIC
    if (ne != nc) {
        /* Change both aliases before any cache adoption; preserve NS/AP/XN. */
        a733_cached_el3_l2[14] = (a733_cached_el3_l2[14] & ~UINT64_C(28)) | 8;
        a733_cached_el1_l2[14] = (a733_cached_el1_l2[14] & ~UINT64_C(28)) | 8;
    }
#endif
#if defined(A733_GPU_OUTPUT_EL0_READ_ONLY)
    /* GPU output region 0x46c00000-0x47000000: AP = 0b11, read-only at EL0
     * and EL1 as the text block is, UXN and PXN, still write-back inner
     * shareable. No EL1 or EL0 store can dirty a line of it. EL3 does not
     * map it; only the OS image's identity step stores to its tag area, with
     * translation off, before these tables take effect. */
    a733_cached_el1_l2[54] |= (UINT64_C(3) << 6) | BIT(53) | BIT(54);
    a733_cached_el1_l2[55] |= (UINT64_C(3) << 6) | BIT(53) | BIT(54);
#endif
#endif
    for (unsigned i = 0; i < 512; ++i) {
        uintptr_t a = 0x42000000 + (uintptr_t)i * 4096;
        #if defined(SUNSTONE_A733_OS)
        if (a >= stack_backing && a < stack_backing_end) {
            a733_cached_el3_l3[i] = 0;
            continue;
        }
#endif
        uint64_t v = a | BIT(54) | BIT(10) | BIT(6) | 3;
        /* Whole table pages only: the checksum line after them keeps the
         * Device mapping of the remaining monitor pages. */
        if (a >= (uintptr_t)__tables_start && a + 4096 <= (uintptr_t)__tables_end) {
            v |= 8 | (UINT64_C(3) << 8);
            if (a == (uintptr_t)a733_cached_el1_l1 || a == (uintptr_t)a733_cached_el1_l2
#if defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
                || (a >= (uintptr_t)a733_cached_usb_el1_l3 &&
                    a < (uintptr_t)a733_cached_usb_el1_l3 + sizeof(a733_cached_usb_el1_l3))
#endif
            ) v |= BIT(5);
        }
        a733_cached_el3_l3[i] = v;
    }
    a733_cached_el3_l2[16] = (uintptr_t)a733_cached_el3_l3 | 3;
    a733_cached_el1_l2[16] = 0; /* Monitor identity view stays invalid; the OS has a limited table alias. */
    /* DRAM above the boot image, EL1 read/write, no EL0 access, never
     * executable. A mapped block receives speculative reads, so it is written
     * only when this boot's decode is linear there with no protected region.
     * EL3 entries stay invalid: EL3 does not access that range. */
#if !defined(SUNSTONE_CAMERA_EXTERNAL_POOL)
    if (a733_dram_decode_check(dram_map, DRAM_MAP_RANGES, dram_probe_scratch, 1) == 1) {
        for (unsigned r = 0; r < DRAM_MAP_RANGES; ++r) {
            uint64_t base = dram_map[r].base, level1 = base >= UINT64_C(0x80000000);
            uint64_t step = level1 ? UINT64_C(1) << 30 : UINT64_C(1) << 21;
            uint64_t *entry = level1 ? &a733_cached_el1_l1[base >> 30] :
                &a733_cached_el1_l2[(base - UINT64_C(0x40000000)) >> 21];
            for (uint64_t v = A733_EL1_DRAM_BLOCK(base), end = v + dram_map[r].size; v < end; v += step)
                *entry++ = v;
        }
#if defined(SUNSTONE_A733_OS)
        /* The return cleans, at EL3 before the board goes back to the ROM, every range that the OS published as visible to a
         * device or written by one (apps/os/return-terminal.patch, apps/os/device-ranges.h), and it parks on a block
         * that its table does not map as normal write-back memory. Those ranges are chosen at run time, so the EL3 tables
         * map every byte of DRAM that the decode check passed, with the attributes of a level-2 block; they do not depend on
         * where the OS places a buffer. */
        for (unsigned r = 0; r < DRAM_MAP_RANGES; ++r) {
            uint64_t base = dram_map[r].base, end = base + dram_map[r].size;
            if (base >= UINT64_C(0x80000000)) {
                /* Every gigabyte the range touches, as the EL1 loop above maps it: the range ends 2 MiB short of the last
                 * gigabyte (A733_DRAM_TOP_BLOCK), so rounding its end down left 0x3_0000_0000..0x3_4000_0000 unmapped at
                 * EL3 and a device range published there parked the return (board runs 1797224113870345138-f3337dbc,
                 * 1797224123865117191-85cc933e, 1797224463202117834-8d934c17: TERMINAL, then the watchdog). */
                for (uint64_t a = base; a < end; a += UINT64_C(1) << 30)
                    a733_cached_el3_l1[a >> 30] = (a & ~((UINT64_C(1) << 30) - 1)) | BIT(54) | BIT(10) | (UINT64_C(3) << 8) |
                                                  4 | 1 | BIT(5) | BIT(6);
                continue;
            }
            for (uint64_t a = base; a < end; a += 0x200000) {
                uint64_t common = a | BIT(54) | BIT(10) | (UINT64_C(3) << 8) | 4 | 1;
                a733_cached_el3_l2[(a - UINT64_C(0x40000000)) >> 21] = common | BIT(5) | BIT(6);
            }
        }
#endif
    }
#endif
#if defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
#if !defined(SUNSTONE_USB_LEDGER_MEMORY) || !SUNSTONE_USB_LEDGER_MEMORY
    /* One immutable NC physical view in both regimes. Controller metadata,
     * scratch and the remaining pool are inaccessible at EL0. */
    for(uintptr_t a=A733_USB_MEMORY_BASE;a<A733_USB_MEMORY_END;a+=0x200000){
        unsigned i=(unsigned)((a-0x40000000)>>21);
        uint64_t common=a|BIT(54)|BIT(10)|(UINT64_C(3)<<8)|8|1;
        a733_cached_el3_l2[i]=common|BIT(5)|BIT(6);
        a733_cached_el1_l2[i]=common|BIT(53);
    }
#endif
    /* The application alias contains payload pages only. AP=11 is read-only
     * at EL0 and EL1; drivers write through the private identity view. */
    for(unsigned table=0;table<A733_USB_MEMORY_ALIAS_TABLES;++table){
        uintptr_t va=A733_USB_MEMORY_ALIAS_BASE+(uintptr_t)table*0x200000;
        for(unsigned page=0;page<512;++page){
            uintptr_t address=va+(uintptr_t)page*4096;
            uint64_t v=0;
#if !defined(SUNSTONE_USB_LEDGER_MEMORY) || !SUNSTONE_USB_LEDGER_MEMORY
            if(address>=A733_USB_MEMORY_APP_START&&address<A733_USB_MEMORY_APP_END)
                v=(address-A733_USB_MEMORY_ALIAS_BASE+A733_USB_MEMORY_BASE)|BIT(54)|BIT(53)|
                    BIT(10)|(UINT64_C(3)<<8)|(UINT64_C(3)<<6)|8|3;
#else
            (void)address; /* Admission binds the payload after its NC allocation. */
#endif
            a733_cached_usb_el1_l3[table][page]=v;
        }
        unsigned i=(unsigned)((va-0x40000000)>>21);
        a733_cached_el1_l2[i]=(uintptr_t)a733_cached_usb_el1_l3[table]|3;
        a733_cached_el3_l2[i]=0;
    }
#endif
    #if defined(SUNSTONE_A733_OS)
    if (!area_tables()) return 0;
    /* The table and stack aliases share the walker's write-back policy.
     * Application roots retain the EL1-only entry below the ledger's upper ranges. */
    for (unsigned i = 0; i < 512; ++i) a733_cached_table_alias_l3[i] = 0;
    const uint64_t flags = BIT(54) | BIT(53) | BIT(10) | (UINT64_C(3) << 8) | 4 | 3;
    a733_cached_table_alias_l3[0] = (uintptr_t)a733_cached_el1_l1 | flags;
    a733_cached_table_alias_l3[1] = (uintptr_t)a733_cached_el1_l2 | flags;
    enum { stack_page = (OS_EL1_STACK_BASE - OS_KERNEL_TABLE_ALIAS_BASE) / OS_EL1_STACK_PAGE };
    #if defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
    _Static_assert(stack_page >= 2 + A733_USB_MEMORY_ALIAS_TABLES, "stack and USB table aliases overlap");
    for (unsigned i = 0; i < A733_USB_MEMORY_ALIAS_TABLES; ++i)
        a733_cached_table_alias_l3[2 + i] = (uintptr_t)a733_cached_usb_el1_l3[i] | flags;
    #endif
    for (unsigned slot = 2; slot < 4; ++slot)
        a733_cached_table_alias_l3[OS_KERNEL_AREA_ALIAS_INDEX(slot)] = (uintptr_t)a733_cached_el1_area_l2[slot - 2] | flags;
    _Static_assert(stack_page >= 2 && A733_CONTINUE_STACK_BYTES % OS_EL1_STACK_PAGE == 0,
                   "EL1 stacks require whole pages disjoint from the table aliases");
    for (unsigned core = 0; core < OS_EL1_STACK_CORES; ++core) {
        unsigned p = stack_page + core * (OS_EL1_STACK_STRIDE / OS_EL1_STACK_PAGE) + 1;
        uintptr_t base = stack_backing + core * A733_CONTINUE_STACK_BYTES;
        for (unsigned offset = 0; offset < A733_CONTINUE_STACK_BYTES; offset += OS_EL1_STACK_PAGE)
            a733_cached_table_alias_l3[p++] = (base + offset) | flags;
    }
    a733_cached_el1_l2[(OS_KERNEL_TABLE_ALIAS_BASE - 0x40000000) >> 21] =
        (uintptr_t)a733_cached_table_alias_l3 | 3;
    #endif
    /* Last table step: each core compares this with its own readback. */
    for (unsigned i = 16; i < 512; ++i) if (a733_cached_el1_l1[i]) return 0;
    for (unsigned i = 0; i < 16; ++i) el1_l1_head[i] = a733_cached_el1_l1[i];
    for (unsigned i = 0; i < 512; ++i) el1_l2_copy[i] = a733_cached_el1_l2[i];
    uint64_t sum = 0;
    for (unsigned i = 0; i < 512; ++i) sum += a733_cached_el1_l1[i] + a733_cached_el1_l2[i];
    #if defined(SUNSTONE_A733_OS)
    for (unsigned i = 0; i < 512; ++i)
        sum += a733_cached_table_alias_l3[i] + a733_cached_el1_area_l2[0][i] + a733_cached_el1_area_l2[1][i];
    #endif
    #if defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
    for(unsigned table=0;table<A733_USB_MEMORY_ALIAS_TABLES;++table)
        for(unsigned page=0;page<512;++page)sum+=a733_cached_usb_el1_l3[table][page];
#endif
    a733_cached_el1_table_sum[0] = sum;
#if defined(SUNSTONE_A733_EXTENDED_DEVICE_MEMORY)
    return a733_device_memory_tables_complete();
#else
    return 1;
#endif
}

#if defined(SUNSTONE_A733_OS) && defined(SUNSTONE_USB_HOST_GENERIC) && SUNSTONE_USB_HOST_GENERIC
/* Admission binds the payload view once, after the ledger owns the NC arena
 * and before an application root copies the kernel's slot-1 table. */
int os_usb_memory_alias(uint64_t parent_base, uint64_t parent_bytes)
{
    static uint64_t bound_base, bound_bytes;
    if (bound_base) return parent_base == bound_base && parent_bytes == bound_bytes;
    if (!parent_base || (parent_base & (UMEM_CHUNK - 1)) || parent_bytes != A733_USB_MEMORY_PARENT_BYTES ||
        parent_base >= (UINT64_C(1) << 32) || parent_bytes > (UINT64_C(1) << 32) - parent_base || os_large_space()) return 0;
    struct umem *u = os_large_umem();
    struct umem_buf b;
    struct umem_extent e;
    if (!u || umem_lookup(u, parent_base, &b) || umem_describe(u, &b, &e, 0) ||
        e.owner != UMEM_OWNER_KERNEL || e.policy != UMEM_NC || e.bytes < parent_bytes) return 0;
    /* Refuse the complete mapping before writing any alias descriptor. */
    for (uint64_t offset = A733_USB_MEMORY_DATA_OFFSET;
         offset < A733_USB_MEMORY_DATA_OFFSET + A733_USB_MEMORY_DATA_BYTES; offset += UMEM_PAGE) {
        struct aarch64_translation tr;
        if (!aarch64_device_translate((uintptr_t)(parent_base + offset), 1, &tr) ||
            tr.physical != parent_base + offset || tr.attributes != 0x44 ||
            (tr.shareability != 2 && tr.shareability != 3)) return 0;
    }
    uint64_t (*tables)[512] = (uint64_t (*)[512])(uintptr_t)(OS_KERNEL_TABLE_ALIAS_BASE + 2 * 4096);
    const struct umem_cpu_ops *cpu = &umem_cpu_el1;
    for (unsigned t = 0; t < A733_USB_MEMORY_ALIAS_TABLES; ++t)
        for (unsigned p = 0; p < 512; ++p) SS_STACK_CALL(umem_cpu_ops.store, cpu->store)(cpu->ctx, &tables[t][p], 0);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, cpu->dsb_ish)(cpu->ctx);
    for (uint64_t offset = A733_USB_MEMORY_DATA_OFFSET;
         offset < A733_USB_MEMORY_DATA_OFFSET + A733_USB_MEMORY_DATA_BYTES; offset += UMEM_PAGE)
        SS_STACK_CALL(umem_cpu_ops.tlbi_va_all_asids, cpu->tlbi_va_all_asids)(cpu->ctx, A733_USB_MEMORY_ALIAS_BASE + offset);
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, cpu->dsb_ish)(cpu->ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, cpu->isb)(cpu->ctx);
    for (unsigned t = 0; t < A733_USB_MEMORY_ALIAS_TABLES; ++t)
        for (unsigned p = 0; p < 512; ++p) {
            uint64_t offset = (uint64_t)t * UMEM_CHUNK + (uint64_t)p * UMEM_PAGE;
            uint64_t d = 0;
            if (offset >= A733_USB_MEMORY_DATA_OFFSET && offset < A733_USB_MEMORY_DATA_OFFSET + A733_USB_MEMORY_DATA_BYTES)
                d = (parent_base + offset) | BIT(54) | BIT(53) | BIT(10) | (UINT64_C(3) << 8) |
                    (UINT64_C(3) << 6) | 8 | 3;
            SS_STACK_CALL(umem_cpu_ops.store, cpu->store)(cpu->ctx, &tables[t][p], d);
        }
    SS_STACK_CALL(umem_cpu_ops.dsb_ish, cpu->dsb_ish)(cpu->ctx);
    SS_STACK_CALL(umem_cpu_ops.isb, cpu->isb)(cpu->ctx);
    bound_base = parent_base; bound_bytes = parent_bytes;
    return 1;
}
#endif
