#ifndef SUNSTONE_OS_SD_FILE_REGION_H
#define SUNSTONE_OS_SD_FILE_REGION_H
#include <stddef.h>
#include <stdint.h>

/* The storage service's use of the card (apps/os/storage.c): it is the card's only user. */
struct fwr_device;
/* Open the card; the SD0 owner (apps/os/sd_owner.c) then binds the write path to the card's fence, which it builds from
 * the card's own partition table (include/a733_storage_fence.h). 1 with the card open. */
int os_sd_card_open(void);
/* 1 when the fence is bound: the FAT32 partition is writable. 0 leaves the volume read-only (a card whose table has no
 * FAT32 partition at or after the boot area's end). */
int os_sd_file_writable(void);
int os_sd_file_region(void *base, size_t bytes);
/* Release a registered flush region only after its volume has drained. */
int os_sd_release_file_region(void *base, size_t bytes);
int os_sd_file_device(struct fwr_device *);

/* Report the command limit in sectors. Open only if one command can read minimum sectors. */
struct fat32_device;
int os_sd_bench_reader(struct fat32_device *device, uint32_t cid[4], uint32_t minimum, uint32_t *limit);

/* A boot update: the one way to write below the FAT32 partition. begin opens one target, A733_STORAGE_FENCE_SLOT_A, _SLOT_B
 * or _MONITOR (include/a733_storage_fence.h): its header sector and the payload extent [first_sector, first_sector +
 * sectors), which must lie inside that target's area; write writes whole sectors inside that window (anything else is
 * refused at the write command); end closes the window, and the fence is the partition alone again. One window at a time,
 * on a card whose fence is bound. Each returns 1 on success. The card's one request mailbox serves one client at a time:
 * the application that opened the card on a bench boot (ss_card_boot_begin, include/sunstone_storage.h), or OS code on the
 * storage worker (os_storage_exclusive, apps/os/storage.h) while the storage service has the card mounted. */
int os_sd_boot_update_begin(unsigned target, uint64_t first_sector, uint64_t sectors);
int os_sd_boot_write(uint64_t sector, uint32_t count, const uint8_t *data);
int os_sd_boot_update_end(void);
#endif
