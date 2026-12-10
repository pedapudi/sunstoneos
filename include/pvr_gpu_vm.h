#ifndef SUNSTONE_PVR_GPU_VM_H
#define SUNSTONE_PVR_GPU_VM_H
#include <stddef.h>
#include <stdint.h>

#define PVR_GPU_VM_READ_ONLY 1u
#define PVR_GPU_VM_COHERENT 2u
#define PVR_GPU_VM_SLC_BYPASS 4u
#define PVR_GPU_VM_FW_PROTECT 8u
#define PVR_GPU_VM_CONTEXT_BYTES 32u

/* One physically contiguous span. Sort spans by ascending virtual address;
 * split scatter/gather allocations into spans. Supported page shifts are
 * 12, 14, 16 and 18. BRN 71317 limits this A733 profile to 256 KiB data
 * pages. A single 2 MiB virtual region must use one page
 * size, including disjoint spans within that region. All mappings permit reads;
 * writes are allowed unless READ_ONLY or firmware/parameter-manager protection
 * restricts them. The hardware format has no execute-disable bit here.
 */
struct pvr_gpu_mapping {
    uint64_t address, physical, bytes;
    uint32_t page_shift, flags;
};
struct pvr_gpu_vm_requirements {
    uint64_t table_bytes, mapped_bytes;
    uint32_t table_pages, directory_pages, leaf_tables, mapped_pages;
};
struct pvr_gpu_vm_tables {
    void *cpu;
    size_t bytes;
    const uint64_t *physical_pages;
    uint32_t page_count;
};

/* A733 profile: 40-bit virtual and 36-bit physical addresses. Validate spans
 * and report exact table storage. Empty maps are valid and need one root page.
 * Output is unchanged on refusal and must not overlap the input spans.
 */
int pvr_gpu_vm_require(const struct pvr_gpu_mapping *maps, size_t count,
                        struct pvr_gpu_vm_requirements *out);

/* Construct an exclusively owned offline GPU address space. tables must have
 * the exact required size and page count. Backing pages must be 4 KiB aligned,
 * nonzero, below 2^36, and strictly increasing; CPU storage maps them in that
 * order. They may be discontiguous. No backing page may intersect mapped data.
 * All table pages are zeroed, then valid entries are populated in little-endian
 * order. Unmapped entries remain invalid. Each leaf table owns a full 4 KiB
 * backing page even when its selected page size uses fewer entries.
 *
 * context is an exact 32-byte firmware memory-context record. It receives the
 * root physical address and an unallocated catalogue-register marker. The
 * service must allocate/map this record in firmware memory separately.
 *
 * Inputs must remain stable, CPU outputs must be disjoint from each other and
 * all input records, and callers must provide writable output spans. Offline
 * CPU bytes may be unaligned; typed input records require normal C alignment.
 * The platform owns RAM admission, physical aliases with input/context storage,
 * actual CPU/physical correspondence, and cache publication. Physical aliases
 * among data spans are permitted; admission must enforce consistent ownership,
 * protection, and cache policy across those aliases. COHERENT encodes a bit;
 * it does not establish platform coherence.
 *
 * Returns 1 on success; 0 preserves all output bytes. No allocation, MMIO,
 * device attachment, live mapping change, or translation-cache invalidation.
 * Never replace or reuse device-visible tables until device access has stopped
 * or the required invalidation and completion protocol has been verified.
 */
int pvr_gpu_vm_build(const struct pvr_gpu_mapping *maps, size_t count,
                      const struct pvr_gpu_vm_tables *tables, void *context, size_t context_bytes);

/* A live GPU address space, edited one range at a time (drivers/gpu/pvr_gpu_vm_space.c), for a context whose mappings
 * change while it lives, as a Vulkan device's do (docs/designs/gpu-vulkan-on-board.md). The tables have the formats of
 * pvr_gpu_vm_build. Table pages come from the provider when a range first needs them and stay with the space until
 * the caller discards it: a page the GPU's MMU may have cached can be reused only after an MMU flush, and the pages a
 * space holds are bounded by the largest set of regions it has mapped at once.
 *
 * Edits are not seen by a running GPU until the caller flushes the GPU's MMU caches before the next kick
 * (pvr_gpu_service_mmu_flush). Memory that a range mapped may be reused only after that flush has completed. */
struct pvr_gpu_vm_pages {
    void *ctx;
    /* A 4 KiB table page: its physical address, or 0 when none is left. The space zeroes and publishes it. */
    uint64_t (*get)(void *ctx);
    /* The CPU address of a page that get returned. */
    void *(*cpu)(void *ctx, uint64_t physical);
    /* Make CPU writes to [cpu, cpu + bytes) of a table page visible to the GPU, a cache clean; 0 on failure. */
    int (*publish)(void *ctx, void *cpu, size_t bytes);
};
struct pvr_gpu_vm_space {
    struct pvr_gpu_vm_pages pages;
    uint64_t root;            /* physical address of the catalogue page */
    uint32_t table_pages;     /* pages taken from the provider, the catalogue included */
};
/* Take the catalogue page and write the 32-byte firmware memory-context record, as pvr_gpu_vm_build does. 1 on success. */
int pvr_gpu_vm_space_init(struct pvr_gpu_vm_space *, const struct pvr_gpu_vm_pages *, void *context, size_t context_bytes);
/* Map one span (struct pvr_gpu_mapping, checked as pvr_gpu_vm_build checks it). Refused, with no table entry changed,
 * when a page is already mapped or its 2 MiB region has a leaf table of another page size that still maps a page.
 * 1 on success; 0 on refusal or when the provider has no page, with no page mapped (new empty tables may stay
 * linked). A failed publish also returns 0; the space is then inconsistent and must be discarded. */
int pvr_gpu_vm_map(struct pvr_gpu_vm_space *, const struct pvr_gpu_mapping *);
/* Unmap [address, address + bytes): every page in it must be mapped and lie whole inside it. 1 on success; 0 on
 * refusal, with no entry changed. */
int pvr_gpu_vm_unmap(struct pvr_gpu_vm_space *, uint64_t address, uint64_t bytes);
/* The leaf entry that maps address, for checks and fault reports: 1 and *entry, or 0 when unmapped. */
int pvr_gpu_vm_translate(const struct pvr_gpu_vm_space *, uint64_t address, uint64_t *entry);
#endif
