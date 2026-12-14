/* The virtual board's SD0: it has no card. Every boot of the virtual board is a bench boot, whose volume is the FAT32
 * image in DRAM that the contract names (apps/os/storage.c), so the SD owner (apps/os/sd_owner.c) is never asked to open
 * the card; an open that is asked anyway fails as on a board without a card. This file stands in for the SD0 binding
 * (apps/os/large_sd.c), which needs the MMC controller. */
#include "sd_hw.h"
#include <stdint.h>
/* As in apps/os/large_sd.c: the bus speed mode and the open's stop records, which stay zero without a card. */
uint64_t os_sd_mode[5], os_sd_diag[4];
uint32_t os_sd_bank_first[3], os_sd_bank_reopen[3];
const struct os_sd_hw *os_sd_open_owner(void) { return 0; }
void os_sd_close_owner(void) {}
