/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SUNSTONE_A733_IOMMU_H
#define SUNSTONE_A733_IOMMU_H
#include <stddef.h>
#include <stdint.h>

#define A733_IOMMU_BASE UINT64_C(0x03900000)
#define A733_IOMMU_BANK_BYTES 0x10000u
#define A733_IOMMU_REAL_MASTERS 0x0fcfu
#define A733_IOMMU_CSI_MASTER 1u
/* Allwinner IOMMU v2 page-table format: a leaf table of 4 KiB maps one 4 MiB window. See docs/iommu.md. */
#define A733_IOMMU_LEAF_BYTES 4096u
#define A733_IOMMU_WINDOW_BYTES (UINT64_C(1) << 22)
#define A733_IOMMU_READ 1u
#define A733_IOMMU_WRITE 2u

struct a733_iommu_span {
    uint64_t iova, physical, bytes; /* Complete, exclusively reserved pages. */
    unsigned access; /* Device permissions; READ, WRITE, or both. */
};
#endif
