#ifndef SUNSTONE_APP_REGION_H
#define SUNSTONE_APP_REGION_H
/* Large application regions in upper memory (docs/designs/large-app-regions.md).
 *
 * Two parts, both free of hardware access so the host checks run the code
 * the image links:
 *   - the region ledger, which hands out 2 MiB-aligned extents of upper
 *     memory to one owner each, and
 *   - the application space, a copy of the kernel's level-1 table in which
 *     one application's extents are readable (and optionally writable) at EL0.
 * Stage-1 descriptor fields follow Arm ARM (DDI 0487) D8, 4 KiB granule,
 * 39-bit input addresses, level-1 table. */
#include <stddef.h>
#include <stdint.h>
#include "umem_policy.h"

#define APP_REGION_BASE UINT64_C(0x80000000)       /* first byte of upper memory: the first level-1 slot with no EL0 mapping */
#define APP_REGION_FLOOR UINT64_C(0x48000000)      /* lowest byte a usable range may start at: the end of the 128 MiB that EL0 reaches in every space */
#define APP_REGION_LIMIT UINT64_C(0x340000000)     /* end of the 12 GiB map */
#define APP_REGION_BLOCK UINT64_C(0x200000)        /* 2 MiB: smallest extent */
#define APP_REGION_GIB UINT64_C(0x40000000)
/* Counts. Nothing here is a tuning constant. The upper memory is APP_REGION_SLOTS gigabytes of level-1 slots
 * (0x80000000 to 0x340000000), which bounds the usable ranges (a range is a run of slots) and the level-2
 * pages of one space (a slot has one level-2 table however many regions touch it), so a space needs at most
 * APP_SPACE_PAGES pages: the root and one table per slot. The number of regions is bounded by the memory:
 * each takes at least one 2 MiB block. A ledger holds the regions its caller records; the caller gives it
 * storage for that many. */
#define APP_REGION_SLOTS 12u
#define APP_REGION_MAX_REGIONS ((APP_REGION_LIMIT - APP_REGION_FLOOR) / APP_REGION_BLOCK)
#define APP_SPACE_PAGES (1u + APP_REGION_SLOTS)

enum app_region_status {
    APP_REGION_OK = 0,
    APP_REGION_INVALID = -1,     /* malformed argument; nothing changed */
    APP_REGION_NO_SPACE = -2,    /* no free extent of the size; nothing changed */
    APP_REGION_QUOTA = -3,       /* the ledger has no free entry: its storage holds every declared region */
    APP_REGION_NOT_OWNED = -4,   /* release of a region the owner does not hold */
    APP_REGION_NO_TABLES = -5    /* the table arena cannot hold the space */
};

enum { APP_REGION_READ = 1, APP_REGION_WRITE = 2 };   /* EL0 access declared */

/* The owner of a guard block: memory that an application's space never maps, kept from every other region. */
#define APP_REGION_GUARD_OWNER 0xffffu
/* The owner of the kernel's own reservations (the NPU pool): memory that no application's space maps either. */
#define APP_REGION_KERNEL_OWNER APP_REGION_GUARD_OWNER

struct app_region_range { uint64_t base, bytes; };

struct app_region_entry {
    uint64_t base, bytes;
    uint16_t owner;               /* ASID of the owning application; 0: slot free */
    uint8_t access;              /* APP_REGION_READ | APP_REGION_WRITE */
};

struct app_region_ledger {
    struct app_region_range *usable;        /* caller storage for usable_capacity ranges */
    unsigned usable_count, usable_capacity;
    struct app_region_entry *entry;         /* caller storage for capacity entries */
    unsigned capacity;
};

/* Admit the upper-memory ranges that the DRAM decode check passed. Every range
 * is 2 MiB-aligned and inside APP_REGION_FLOOR..APP_REGION_LIMIT; the list is
 * sorted and disjoint. No ranges (the check failed) leaves every later
 * acquire refused with APP_REGION_NO_SPACE. Returns 0 or APP_REGION_INVALID. */
int app_region_ledger_init(struct app_region_ledger *, struct app_region_range *usable_storage, unsigned usable_capacity,
                           struct app_region_entry *entry_storage, unsigned entry_capacity,
                           const struct app_region_range *ranges, unsigned count);

/* Reserve bytes (rounded up to 2 MiB) for owner (ASID 1..255). Regions of
 * 1 GiB or more are placed on a 1 GiB boundary when a free one exists;
 * smaller regions take the smallest free gap. */
int app_region_acquire(struct app_region_ledger *, uint16_t owner, uint64_t bytes, unsigned access,
                       uint64_t *base_out, uint64_t *bytes_out);
/* Reserve exactly [base, base + bytes rounded up to 2 MiB) for owner: a region whose address the build chose. Refused
 * with APP_REGION_NO_SPACE when the extent is not inside one usable range or overlaps an entry. */
int app_region_acquire_at(struct app_region_ledger *, uint16_t owner, uint64_t base, uint64_t bytes, unsigned access);
int app_region_release(struct app_region_ledger *, uint16_t owner, uint64_t base);
/* Owner (ASID) of the byte at pa, or 0 when no application holds it. A DMA
 * master's grant check asks this before it maps the extent. */
uint16_t app_region_owner_of(const struct app_region_ledger *, uint64_t pa);
uint64_t app_region_free_bytes(const struct app_region_ledger *);

/* ASIDs. Their width is the hardware's: ID_AA64MMFR0_EL1.ASIDBits (bits 7:4) reads 0 for 8 bits and 2 for 16 bits, and
 * TCR_EL1.AS (bit 36) selects 16 bits in the translation regime. The pool hands out 1 to 65535 only when the
 * hardware has 16 bits and TCR_EL1.AS is set; otherwise 1 to 255, because with AS clear the hardware ignores the
 * upper byte of the ASID field and two spaces would share a number. 0 is the kernel's. The pool gives each number
 * out once and never takes one back: nothing tears a space down today (an application runs until the OS stops and
 * the board resets), so no ASID is reused. A teardown that returned a number would have to clear the space's tables
 * and execute `DSB ISH; TLBI ASIDE1IS, <asid << 48>; DSB ISH` before the number could name another space; until that
 * exists, exhaustion is the refusal (app_asid_alloc returns 0). */
struct app_asid_pool { unsigned next, limit; };
#define APP_ID_AA64MMFR0_ASIDBITS(v) (((v) >> 4) & 15u)
#define APP_TCR_AS(v) (((v) >> 36) & 1u)
void app_asid_pool_init(struct app_asid_pool *, uint64_t id_aa64mmfr0_el1, uint64_t tcr_el1);
uint16_t app_asid_alloc(struct app_asid_pool *);

/* Stage-1 descriptor words. */
#define APP_PTE_VALID UINT64_C(1)
#define APP_PTE_TABLE UINT64_C(3)
#define APP_PTE_ATTR_WB (UINT64_C(1) << 2)          /* AttrIndx 1: Normal write-back */
#define APP_PTE_AP_EL0_RW (UINT64_C(1) << 6)        /* AP[2:1] = 0b01 */
#define APP_PTE_AP_RO (UINT64_C(3) << 6)            /* AP[2:1] = 0b11: read-only at both levels */
#define APP_PTE_SH_INNER (UINT64_C(3) << 8)
#define APP_PTE_AF (UINT64_C(1) << 10)
#define APP_PTE_NG (UINT64_C(1) << 11)
#define APP_PTE_PXN (UINT64_C(1) << 53)
#define APP_PTE_UXN (UINT64_C(1) << 54)
#define APP_PTE_TABLE_NO_EL0 (UINT64_C(1) << 61)   /* APTable[0] */
#define APP_PTE_TABLE_READ_ONLY (UINT64_C(1) << 62) /* APTable[1] */
#define APP_PTE_ADDR_MASK UINT64_C(0x0000fffffffff000)

/* Whether descriptor is the kernel's level-2 block of the application image area at physical (docs/designs/
 * application-memory-layout.md, "Application image area"; platform/a733-smp-cached/memory.c, area_tables). The kernel's table
 * maps the area as it maps the image's own blocks, for every task: text read-only and executable at EL1 and EL0, read-only
 * data read-only, data read-write at EL1 and EL0. Each is the EL1-only upper block with only those fields changed. Inline
 * so that the OS ledger (apps/os/large.c) reads it without linking the region ledger (kernel/appmem/app_region.c). */
static inline int app_region_image_block(uint64_t descriptor, uint64_t physical)
{
    const uint64_t block = physical | APP_PTE_VALID | APP_PTE_ATTR_WB | APP_PTE_SH_INNER | APP_PTE_AF | APP_PTE_NG |
        APP_PTE_PXN | APP_PTE_UXN, xn = APP_PTE_PXN | APP_PTE_UXN;
    return descriptor == ((block & ~xn) | APP_PTE_AP_RO) || descriptor == (block | APP_PTE_AP_RO) ||
        descriptor == (block | APP_PTE_AP_EL0_RW);
}

/* Tables for application spaces come from one page arena. */
struct app_table_arena {
    uint64_t (*page)[512];       /* 4 KiB-aligned pages */
    uint64_t physical;           /* physical address of page[0] */
    unsigned capacity, used;
};

struct app_space {
    uint64_t *root;              /* a page of the arena */
    uint64_t root_physical;
    uint16_t asid;
    unsigned tables;             /* pages used, root included */
};

/* Build the space of one application: copy base_l1 (the kernel's level-1
 * table, 512 words) and expose the owner's regions. Every upper-memory entry
 * of base_l1 (slots 2..12) must be a block descriptor with nG set, so a TLB
 * entry for upper memory always carries an ASID; the function refuses
 * otherwise. Slots a region covers entirely become 1 GiB blocks; other
 * slots it touches point to a level-2 table of 2 MiB blocks. On any refusal
 * the arena and the space are as before. */
int app_space_build(struct app_space *, struct app_table_arena *, const uint64_t base_l1[512],
                    const struct app_region_ledger *, uint16_t asid);
/* The same with a separate view: the space carries the ASID asid and exposes the regions that
 * owner holds. APP_SPACE_NO_GIB_BLOCKS maps every slot with 2 MiB blocks even when a region covers it
 * whole, to measure what the 1 GiB blocks save in TLB entries. */
#define APP_SPACE_NO_GIB_BLOCKS 1u
/* APP_SPACE_PRIVATE_TABLES gives the space its own level-2 page for every slot the kernel maps, owned or not, except a slot
 * that is the owner's 1 GiB block, so that app_space_set_access can later change single block entries without replacing a
 * table descriptor that other cores' walks may have cached. A space needs at most APP_SPACE_PAGES pages either way. */
#define APP_SPACE_PRIVATE_TABLES 2u
int app_space_build_view(struct app_space *, struct app_table_arena *, const uint64_t base_l1[512],
                         const struct app_region_ledger *, uint16_t owner, uint16_t asid, unsigned flags);
/* The same for a ledger that has ranges below APP_REGION_BASE, in level-1 slot 1 above APP_REGION_FLOOR. Slot 1 is a
 * table shared by every space; a space that owns bytes there gets its own copy of that level-2 table (one more page),
 * made from base_l2, the kernel's 512 level-2 entries of slot 1: the 64 blocks below the floor keep the kernel's
 * entries, and each block the owner holds above it becomes readable (and writable) at EL0. Every other block above the
 * floor must be the kernel's EL1-only block with nG set, or unmapped. A null base_l2 refuses any region in slot 1. */
int app_space_build_l2(struct app_space *, struct app_table_arena *, const uint64_t base_l1[512], const uint64_t base_l2[512],
                       const struct app_region_ledger *, uint16_t owner, uint16_t asid, unsigned flags);
/* The same with an explicit readable L2 page for each kernel slot 1..12.
 * Split slots preserve each block's WB/NC policy and EL1 mapping. A table
 * descriptor without its readable page is refused before any arena write. */
int app_space_build_tables(struct app_space *, struct app_table_arena *, const uint64_t base_l1[512],
                           const uint64_t *const base_tables[APP_REGION_SLOTS], const struct app_region_ledger *,
                           uint16_t owner, uint16_t asid, unsigned flags);
/* Run-time memory (ss_memory_acquire, docs/designs/application-memory-layout.md): give EL0 access (APP_REGION_READ, with
 * APP_REGION_WRITE for read-write) to the 2 MiB blocks of [base, base + bytes), or take it away with access 0. Each block
 * must lie in a slot with the space's own level-2 page (APP_SPACE_PRIVATE_TABLES); a grant requires the kernel's EL1-only
 * block there, a removal a block with EL0 access, which becomes the kernel's block again. All checks precede the first
 * store; the entries are written through cpu->store and followed by cpu->dsb_ish. The entries changed from one valid
 * descriptor to another, and a TLB may hold the old one under the space's ASID (an EL1 access through the space caches
 * it), so the caller invalidates the ASID's entries before the access is relied on. a resolves the table addresses. */
int app_space_set_access(struct app_space *, const struct app_table_arena *, const struct umem_cpu_ops *,
                         uint64_t base, uint64_t bytes, unsigned access);
/* The descriptor through which EL0 reaches va in the space (a 1 GiB, 2 MiB or 4 KiB leaf), or 0 when EL0 cannot make the
 * access: no valid leaf, or an access-permission field that denies it (a write needs read-write, AP[2:1] = 0b01). physical, when not null, receives the
 * physical address of va. This
 * is the walk the hardware makes for an EL0 access under the space's TTBR0, without needing the space installed. */
uint64_t app_space_el0_descriptor(const struct app_space *, uint64_t va, int write, uint64_t *physical);
/* The same walk with the table words read through `read` (a host model's memory); the table addresses in the
 * descriptors are physical addresses that `read` resolves, and root_physical names the root. */
uint64_t app_space_el0_descriptor_with(const struct app_space *, uint64_t va, int write, uint64_t *physical,
                                       uint64_t (*read)(void *ctx, uint64_t physical), void *ctx);
/* The TTBR0_EL1 word that installs the space: table base and ASID in bits 63:48. */
static inline uint64_t app_space_ttbr0(const struct app_space *s)
{ return s->root_physical | ((uint64_t)s->asid << 48); }

#endif
