/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_IOMMU_H
#define SUNSTONE_A733_IOMMU_H
#include <stddef.h>
#include <stdint.h>

#define A733_IOMMU_BASE UINT64_C(0x03900000)
#define A733_IOMMU_BANK_BYTES 0x10000u
#define A733_IOMMU_REAL_MASTERS 0x0fcfu
#define A733_IOMMU_CSI_MASTER 1u
/* Allwinner IOMMU v2 page-table format. See docs/iommu.md. */
#define A733_IOMMU_DIRECTORY_BYTES 16384u
#define A733_IOMMU_LEAF_BYTES 4096u
#define A733_IOMMU_WINDOW_BYTES (UINT64_C(1) << 22)
/* A nonempty contiguous interval starting on a 4 MiB IOVA boundary. */
#define A733_IOMMU_ALIGNED_SPAN_TABLE_BYTES(bytes) \
    (A733_IOMMU_DIRECTORY_BYTES + A733_IOMMU_LEAF_BYTES * (1u + ((bytes) - 1u) / A733_IOMMU_WINDOW_BYTES))
#define A733_IOMMU_READ 1u
#define A733_IOMMU_WRITE 2u

/* IDs 4/5 are absent. IDs 0..3 use bank0; IDs 6..11 use bank1.
 * Each bank has one directory, shared by every translated master.
 */
struct a733_iommu_master {
    const char *name;
    uint8_t id, bank, local_id;
    uint32_t micro_offset; /* Relative to A733_IOMMU_BASE. */
};
const struct a733_iommu_master *a733_iommu_master(unsigned id);
struct a733_iommu_span {
    uint64_t iova, physical, bytes; /* Complete, exclusively reserved pages. */
    unsigned access; /* Device permissions; READ, WRITE, or both. */
};
struct a733_iommu_tables {
    uint32_t *words; /* Exclusive arena, CPU and physical aligned to 16 KiB. */
    uint64_t physical;
    size_t bytes;
    const struct a733_iommu_span *spans;
    size_t count;
};
/* Minimum table bytes for these mappings, or zero for an invalid declaration.
 * The directory needs one 4 KiB leaf for every distinct 4 MiB IOVA window. */
size_t a733_iommu_table_bytes(const struct a733_iommu_span *, size_t count);
/* Size an arena before allocation fills the physical addresses. Only the
 * IOVA and byte counts are used. Build checks the completed declaration. */
size_t a733_iommu_iova_table_bytes(const struct a733_iommu_span *, size_t count);
/* Offline only. IOVA [0x1000,2^34); CPU physical [0x40000000,2^34).
 * Refuses aliases, incomplete pages, overlapping physical/IOVA spans, and a
 * short or unaligned arena. Refusal changes neither output nor the arena.
 * Keep the span declarations immutable and outside device-mapped memory for
 * the lifetime of the tables, including after installation or a fault. */
int a733_iommu_build(struct a733_iommu_tables *, uint32_t *words, size_t arena_bytes,
    uint64_t table_physical, const struct a733_iommu_span *, size_t count);
int a733_iommu_validate(const struct a733_iommu_tables *);
int a733_iommu_translate(const struct a733_iommu_tables *, uint64_t iova,
    unsigned access, uint64_t *physical);

struct a733_iommu_ops {
    int (*now_us)(void *, uint64_t *);
    /* Ordered Device accesses. Offset [0,0x20000), aligned.
     * Return 1 or -1. A successful write includes a completion barrier.
     */
    int (*read)(void *, uint32_t off, uint32_t *, uint64_t);
    int (*write)(void *, uint32_t off, uint32_t, uint64_t);
    /* Publish entire table arena to point of coherency, including a final
     * completion barrier. Return 1, 0 pending, or -1. Own CPU aliases first.
     * Payload cache preparation is a separate camera-memory responsibility.
     */
    int (*publish)(void *, const void *, size_t, uint64_t);
};
enum a733_iommu_state {
    A733_IOMMU_NEW, A733_IOMMU_CHECK,
    A733_IOMMU_PUBLISH, A733_IOMMU_PROGRAM, A733_IOMMU_ACTIVE,
    A733_IOMMU_SCAN, A733_IOMMU_FAULT
};
struct a733_iommu_fault {
    uint32_t bank_status[2], l1_status[2], l2_status[2];
    uint32_t walk_address_low[2][2], walk_address_high[2][2], walk_data[2][2];
    uint32_t micro_status[10], micro_low[10], micro_high[10], micro_data[10];
    uint16_t scanned_masters; /* Only these micro status sets were accessed. */
    uint8_t complete; /* Partial diagnostic data remains valid after IO failure. */
};
struct a733_iommu {
    struct a733_iommu_ops ops;
    struct a733_iommu_tables tables;
    struct a733_iommu_fault fault;
    void *context;
    uint64_t deadline, now, wait_until;
    unsigned index, phase;
    uint16_t translated_masters, accessible_masters;
    enum a733_iommu_state state;
    uint8_t initialized;
};
/* Zeroed fresh storage, one privileged serialized caller, no callback reentry.
 * Initial cold install only: both ENABLE registers must already be zero;
 * faults must be absent. Installs one shared camera directory in both banks;
 * CSI translates, all other masters bypass and remain excluded. Never resets,
 * replaces enabled inherited mappings, acknowledges faults, or releases leases.
 * Untranslated masters stay in bypass.
 * Every profile initializer below calls this function, so every profile's
 * device spans must end at or below A733_IOMMU_IOVA_LIMIT (4 GiB), inside the
 * 34-bit hardware IOVA space.
 */
int a733_iommu_init(struct a733_iommu *, const struct a733_iommu_ops *,
                    void *, const struct a733_iommu_tables *);
/* Fixed decoder profile translates masters 6/7 only. Only 6/7 must be powered; no micro MMIO is issued for the
 * skipped sets (source skip-mask policy). */
int a733_iommu_init_decoder(struct a733_iommu *,const struct a733_iommu_ops *,
    void *,const struct a733_iommu_tables *);
/* Fixed encoder profile translates/accesses master3 only. */
int a733_iommu_init_encoder(struct a733_iommu *,const struct a733_iommu_ops *,
    void *,const struct a733_iommu_tables *);
/* Recorded Bayer ISP0 profile: translate/access CSI master1 and ISP master2, with bank prefetch clear. */
int a733_iommu_init_isp0(struct a733_iommu *,const struct a733_iommu_ops *,
    void *,const struct a733_iommu_tables *);
/* Fixed G2D profile translates/accesses master10 only. */
int a733_iommu_init_g2d(struct a733_iommu *,const struct a733_iommu_ops *,
    void *,const struct a733_iommu_tables *);
/* Fixed offline DI301 profile: translate/access master9 only. */
int a733_iommu_init_deinterlace(struct a733_iommu *,const struct a733_iommu_ops *,
    void *,const struct a733_iommu_tables *);
/* Fixed display profile: translate/access master8 only, READ-only spans. */
int a733_iommu_init_display(struct a733_iommu *,const struct a733_iommu_ops *,
    void *,const struct a733_iommu_tables *);
int a733_iommu_open(struct a733_iommu *, uint64_t deadline_us);
/* At most one MMIO or cache operation, with pre/post deadline checks.
 * Source flush holds its request for at least 10us, then clears it. This is
 * an initial-install sequence, never evidence allowing table reclamation.
 */
int a733_iommu_poll(struct a733_iommu *);
/* Non-destructive fault capture, allowed from ACTIVE or retained FAULT.
 * Reads the fault registers of the profile's accessible masters only.
 * Fault detection ends in FAULT; no recovery/reset is attempted.
 */
int a733_iommu_scan(struct a733_iommu *, uint64_t deadline_us);
#endif
