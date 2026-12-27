#ifndef SUNSTONE_OS_IOMMU_SPACE_H
#define SUNSTONE_OS_IOMMU_SPACE_H

#include "../../drivers/iommu/a733_iommu_owner.h"

#define OS_IOMMU_IOVA_BASE UINT64_C(0x10000000)

/* Private to the IOMMU. Each device service supplies one zero-initialized record per live address range
 * and keeps it until release or detach. A mapped prefix can grow within a reserved aperture after its previous mapping retires. */
struct os_iommu_iova {
    struct os_iommu_iova *next;
    uint64_t first, end;
    uint64_t iova, bytes;
    uint16_t masters;
    struct a733_iommu_span mapped;
};

struct os_iommu_space {
    struct a733_iommu_owner owner;
    struct os_iommu_iova *ranges;
};

/* Serialized by the OS IOMMU mutex. The host register and table-walk model drives the same operations. */
enum { OS_IOMMU_ATTACH_RETAINED = -2 };
int os_iommu_space_reserve(struct os_iommu_space *, uint64_t bytes, uint64_t align, uint64_t *iova,
                           struct os_iommu_iova *, uint16_t masters, uint64_t guard);
int os_iommu_space_unmap(struct os_iommu_space *, struct os_iommu_iova *);
int os_iommu_space_release(struct os_iommu_space *, struct os_iommu_iova *);
int os_iommu_space_attach(struct os_iommu_space *, uint16_t masters, const struct a733_iommu_span *, unsigned count);
int os_iommu_space_map(struct os_iommu_space *, uint16_t masters, const struct a733_iommu_span *, unsigned count);
int os_iommu_space_detach(struct os_iommu_space *, uint16_t masters, int require_clean);

#endif
