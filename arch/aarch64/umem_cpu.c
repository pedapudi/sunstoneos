#include "umem_cpu.h"
#include "aarch64_device_memory.h"
#include "a733_cpu_coherence.h"

static void store(void *ctx, uint64_t *entry, uint64_t value)
{
    (void)ctx;
    *(volatile uint64_t *)entry = value;
#if (A733_CPU_COHERENCE_TCR & 0xf00) == 0
    __asm__ volatile("dc cvac, %0" :: "r"(entry) : "memory");
#endif
}
static void dsb_ish(void *ctx) { (void)ctx; __asm__ volatile("dsb ish" ::: "memory"); }
static void isb(void *ctx) { (void)ctx; __asm__ volatile("isb" ::: "memory"); }
static void tlbi_va_all_asids(void *ctx, uint64_t va) { (void)ctx; __asm__ volatile("tlbi vaae1is, %0" :: "r"(va >> 12) : "memory"); }
static int dc_civac(void *ctx, uint64_t va, uint64_t bytes)
{
    (void)ctx;
    return aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE, (uintptr_t)va, (size_t)bytes) ? 0 : -1;
}

static void tlbi_asid(void *ctx, uint16_t asid) { (void)ctx; __asm__ volatile("tlbi aside1is, %0" :: "r"((uint64_t)asid << 48) : "memory"); }

const struct umem_cpu_ops umem_cpu_el1 = {0, store, dsb_ish, isb, tlbi_va_all_asids, dc_civac, tlbi_asid};

int umem_maintain_el1(void *ctx, enum umem_op op, uint64_t base, uint64_t bytes)
{
    (void)ctx;
    switch (op) {
    case UMEM_OP_ZERO: {
        uint64_t dczid;
        __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
        /* DCZID_EL0.BS is log2(words), with bit 4 set if DC ZVA is prohibited.
         * The ledger supplies page-aligned Normal memory. */
        const uint64_t block = UINT64_C(4) << (dczid & 15);
        if (!(dczid & 16) && !((base | bytes) & (block - 1))) {
            for (uint64_t a = base; a < base + bytes; a += block)
                __asm__ volatile("dc zva, %0" :: "r"(a) : "memory");
        } else {
            for (uint64_t a = base; a < base + bytes; a += 8)
                *(volatile uint64_t *)(uintptr_t)a = 0;
        }
        return 0;
    }
    case UMEM_OP_CLEAN:
        return aarch64_device_cache(AARCH64_CACHE_CLEAN, (uintptr_t)base, (size_t)bytes) ? 0 : -1;
    case UMEM_OP_CLEAN_INVALIDATE:
        return aarch64_device_cache(AARCH64_CACHE_CLEAN_INVALIDATE, (uintptr_t)base, (size_t)bytes) ? 0 : -1;
    case UMEM_OP_STORE_BARRIER:
        __asm__ volatile("dmb oshst" ::: "memory");
        return 0;
    case UMEM_OP_LOAD_BARRIER:
        __asm__ volatile("dmb oshld" ::: "memory");
        return 0;
    }
    return -1;
}
