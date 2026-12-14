#ifndef SUNSTONE_OS_DISPLAY_POWER_H
#define SUNSTONE_OS_DISPLAY_POWER_H
/* The display service's use of the OS's shared providers (apps/os/display-power.c): the rail leases, the DE's
 * power domain through the power-domain owner, the IOMMU for the DE (master 8), the RCQ command page and cache
 * maintenance. apps/os/display.c does the display's own registers; the host check (checks/display-service.c) models
 * these calls. All run on the display owner task except os_display_power_start. */
#include "a733_pmic.h"
#include <stddef.h>
#include <stdint.h>

/* Before the scheduler: register the domain-1 row, whose answers wake *owner_task (notification index 0). */
int os_display_power_start(void *const *owner_task);
/* The supplies the outputs need while any block is up: DCDC2 and CLDO2 leased shared and the power owner's verification
 * of DCDC2. 1 held; 0 refused, with the provider's answer in *detail. The PCK lease comes with the domain-10 row
 * (apps/os/device-owner.h). */
int os_display_supply(uint32_t *detail);
void os_display_supply_release(void);
/* While the supply is held: read CLDO2's PMIC registers into *snapshot. 1 read; 0 with the provider's answer. */
int os_display_cldo2(struct a733_pmic_snapshot *snapshot, uint32_t *detail);
/* PCK domain 1 (DE_SYS) ON through its row; it stays ON after the close, as for G2D. 1 on; 0 with the row state. */
int os_display_domain(uint32_t *detail);
/* The RCQ command page (4 KiB, non-cacheable, EL1 address = physical), allocated at the first call; null if none. */
uint32_t *os_display_command(void);
/* Map the application's extent [base, base + bytes) read-only for the DE; the first map attaches master 8 with the
 * command page. *iova receives the extent's device address, *command_iova the command page's. 1 mapped; 0 refused. */
int os_display_map(uint64_t base, uint64_t bytes, uint32_t *iova, uint32_t *command_iova);
/* Detach master 8 (the DE has stopped) and forget every mapping. 1 done. */
int os_display_detach(void);
/* The application's extent that holds address (apps/os/large.c). */
int os_display_extent(uint64_t address, uint64_t *base, uint64_t *bytes, unsigned *access);
/* Clean rows of a frame to the point of coherency for the DE. 1 done. */
int os_display_clean(uintptr_t first, size_t row_bytes, size_t stride, size_t rows);
#endif
