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

/* A boot-slot update: the one way to write below the FAT32 partition. begin opens slot 0 (A) or 1 (B): its header
 * sector and the payload extent [first_sector, first_sector + sectors), which must lie inside the slots' area
 * (include/a733_storage_fence.h); write writes whole sectors inside that window (anything else is refused at the write
 * command); end closes the window, and the fence is the partition alone again. One window at a time, on a card whose
 * fence is bound. Each returns 1 on success. The caller is OS code at EL1 running on the storage worker
 * (os_storage_exclusive, apps/os/storage.h), so that no file operation shares the card's one request mailbox with the
 * update; no application call reaches these. */
int os_sd_slot_update_begin(unsigned slot, uint64_t first_sector, uint64_t sectors);
int os_sd_slot_write(uint64_t sector, uint32_t count, const uint8_t *data);
int os_sd_slot_update_end(void);
#endif
