#ifndef SUNSTONE_USB_FILE_H
#define SUNSTONE_USB_FILE_H

#include "fat32_ro.h"
#include "sunstone_app.h"

/* Add sdk/usb-file/usb_file.c to the application's SOURCES. Serialize
 * all USB storage calls. Keep each open file at a fixed address. */
struct usb_file {
    struct fat32 volume;
    struct fat32_cursor cursor;
    uint64_t id, until_us;
    uint32_t max_blocks, pending_lba, pending_count;
};

/* Pass a unit from ss_usb_storage_info and the partition bounds in
 * 512-byte sectors. Pass (0, 0) to discover a single primary FAT32
 * partition in the MBR or a raw volume at sector zero. Multiple FAT32
 * entries require explicit bounds. For a known raw volume, pass
 * (0, unit->blocks).
 * The mount belongs to this file. On success, cursor.remaining is its
 * size in bytes. Both calls take an absolute ss_counter_ticks()/24
 * deadline. Open returns FAT32_OK or a negative fat32_status. */
int usb_file_open(struct usb_file *, const struct ss_usb_storage_unit *,
                  uint32_t first, uint32_t sectors, const char *path, uint64_t until_us);

/* Read one contiguous run into a buffer of at least 512 bytes. Returns
 * file bytes, 0 at EOF, or a negative fat32_status. The last sector may
 * include padding after the returned bytes. Discard the file on error. */
int usb_file_read(struct usb_file *, void *buffer, size_t capacity, uint64_t until_us);

/* After FAT32_IO from open or read, drain any timed-out USB request
 * before reusing the file or making other USB storage calls. Supply
 * scratch of at least max(512, previous read capacity) bytes. Returns
 * 1 when idle, 0 while pending (retry after a USB wake), -1 for short
 * scratch. The device may require disconnection to end a stalled read. */
int usb_file_drain(struct usb_file *, void *scratch, size_t capacity);
#endif
