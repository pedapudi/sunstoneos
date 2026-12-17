#ifndef SUNSTONE_A733_DEVICE_MEMORY_LAYOUT_H
#define SUNSTONE_A733_DEVICE_MEMORY_LAYOUT_H
#include <stdint.h>
#include <stddef.h>
#include "a733_dram.h"
/* The large NPU graph uses existing identity-mapped image RAM. This fixed
 * exception grants no external-memory, cache, device or physical authority.
 * The runtime with USB input owns it. */
#if defined(SUNSTONE_NPU_LARGE_GRAPH)
#if !defined(SUNSTONE_NPU_SINGLE_CORE) || !defined(SUNSTONE_NPU_INTERRUPT) || \
    !defined(SUNSTONE_NPU_RUNTIME_INPUT)
#error Large NPU graphs require the single-core IRQ runtime with USB input
#endif
#define A733_NPU_GRAPH_POOL_START UINT64_C(0x41600000)
#define A733_NPU_GRAPH_POOL_END UINT64_C(0x41a00000)
/* Geometry only. Both EL3 table preparation and the EL1 allocator use this
 * predicate; their state, mapping and ownership checks remain separate. */
static inline int a733_device_memory_local_pool_valid(uintptr_t start, uintptr_t end)
{
    return start == A733_NPU_GRAPH_POOL_START && end == A733_NPU_GRAPH_POOL_END;
}
#endif
/* The EL1 tables map the local non-cacheable pool with one 2 MiB level-2 block. */
#define A733_DEVICE_MEMORY_BLOCK ((size_t)2 << 20)
/* EL1 stage-1 block descriptor for DRAM beyond the boot image: physical
 * address pa, UXN and PXN, access flag, inner shareable (SH = 0b11), MAIR
 * index 1 (Normal write-back) and AP = 0b00 (EL1 read/write, no EL0 access).
 * Level-1 (1 GiB) and level-2 (2 MiB) blocks share the format. The cached
 * builder's DRAM map above the boot image and the memory qualification
 * image's tested map both use it. The entry is non-global (nG, bit 11), so a
 * TLB entry filled through the kernel's table carries the kernel's ASID, 0.
 * Application spaces map parts of the same addresses with their own ASIDs
 * (docs/designs/large-app-regions.md); a global kernel entry would match
 * under every ASID and hide or conflict with those mappings. */
#define A733_EL1_DRAM_BLOCK(pa) ((uint64_t)(pa) | (UINT64_C(1) << 54) | (UINT64_C(1) << 53) | \
    (UINT64_C(1) << 11) | (UINT64_C(1) << 10) | (UINT64_C(3) << 8) | (UINT64_C(1) << 2) | 1)
/* The top of DRAM that the EL1 tables can map: 12 GiB from 0x40000000. The
 * cached builder maps DRAM above the boot image only when
 * a733_dram_decode_check() of a733_dram.h passes for those ranges. */
#define A733_DRAM_MAP_END UINT64_C(0x340000000)
/* The last 2 MiB block of the map belongs to the DRAM decode probe (drivers/dram/a733_dram_decode_probe.c): the probe writes
 * a token in its last word at boot and the ledger never hands the block out, so the probe tests that the top of memory exists
 * without touching anything an application can hold. Application ranges end at A733_DRAM_APP_END. */
#define A733_DRAM_TOP_BLOCK UINT64_C(0x200000)
#define A733_DRAM_APP_END (A733_DRAM_MAP_END - A733_DRAM_TOP_BLOCK)
/* The address step of the local pool check, a733_memory_local_check() in
 * a733_memory_critical.h. An image whose tables map every local pool byte
 * with 2 MiB level-2 block descriptors defines it as 2 MiB:
 * platform/a733-smp-cached/memory.c and platform/a733/platform.c do. The
 * weak default beside the check, 4096, checks every page. A file that defines
 * it must not include a733_memory_critical.h. */
extern const uintptr_t a733_local_pool_stride;
#endif
