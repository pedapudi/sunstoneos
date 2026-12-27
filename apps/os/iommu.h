#ifndef SUNSTONE_OS_IOMMU_H
#define SUNSTONE_OS_IOMMU_H
/* The OS image's IOMMU (drivers/iommu/a733_iommu_owner.h, docs/iommu.md): one owner for every master an OS service
 * drives. A service attaches its masters, from its own owner task, while their power domain is on and their clocks
 * run, and detaches them from its close or quiesce path after draining them; the last detach disables both banks and
 * returns the IOMMU clock lease. Device addresses come from os_iommu_iova, so that every master's spans share the one
 * directory without overlap. Calls are serialized and bounded. */
#include "iommu-space.h"

/* Reserve bytes (a whole number of pages) for masters, with guard bytes left unmapped on each side.
 * The mapped address is aligned to align (a power of two, at least a page).
 * Attach or map publishes a whole-page prefix at the reserved address. */
int os_iommu_iova(uint64_t bytes, uint64_t align, uint64_t *iova, struct os_iommu_iova *,
                  uint16_t masters, uint64_t guard);
/* OS_IOMMU_ATTACH_RETAINED means the shared tables or hardware may have
 * changed. Keep the backing pages until drain and successful detach. */
int os_iommu_attach(uint16_t masters, const struct a733_iommu_span *, unsigned count);
int os_iommu_map(const struct a733_iommu_span *, unsigned count, uint16_t masters);
/* Retire a drained mapping while keeping its address reserved for new backing pages. */
int os_iommu_unmap(struct os_iommu_iova *);
/* Cancel an unpublished reservation, or unmap and release a published one once its masters have drained. */
int os_iommu_release(struct os_iommu_iova *);
/* Keep the backing pages on failure. A peer may still use the directory. */
int os_iommu_detach(uint16_t masters);
/* Detach one drained master only if the detach scan is clean. Returns 1 on success, 0 with the recorded
 * fault and mappings still attached, or -1 on error. Keep the backing unless the call succeeds. */
int os_iommu_detach_clean(unsigned master, struct a733_iommu_owner_fault *out);
/* Collect and acknowledge faults. Returns 1 if this master is clean, 0 with its recorded fault, or -1 on error. */
int os_iommu_scan(unsigned master, struct a733_iommu_owner_fault *out);
/* Check an attached group under one lock. Returns 1 only for a clean group. */
int os_iommu_scan_group(uint16_t masters);
/* Read both banks' prefetch words (offset 0x2c of each bank) while the IOMMU is active: 1 read, -1 refused. */
int os_iommu_prefetch(uint32_t words[2]);
/* The owner's records (state, entry words, fault step), for a service's result; read between calls. */
const struct a733_iommu_owner *os_iommu_owner(void);
#endif
