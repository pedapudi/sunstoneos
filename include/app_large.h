#ifndef SUNSTONE_APP_LARGE_H
#define SUNSTONE_APP_LARGE_H
#include "app_region.h"
/* The card's block device, supplied by the board's SD binding (apps/os/large_sd.c). */
#include "fat32_ro.h"
struct os_large_device {
    struct fat32_device sync;          /* absolute sectors; used for the volume's metadata between requests */
    struct fat32_async async;          /* one request in flight, into the buffers below */
    uint64_t partition_first, partition_sectors;   /* zero sectors: use the first FAT32 partition of the MBR */
    uint8_t *buffers;                  /* two stream buffers, each buffer_sectors sectors */
    uint32_t buffer_sectors;
};
const struct os_large_device *os_large_device(void);
/* Release the device (the SD binding restores clock, pins and rail). */
void os_large_device_close(void);
struct aarch64_translation;
/* The EL0 translation of address in the application's tables (a733_translate_fn); the current regime's when the image has no
 * application space. */
int os_large_translate_el0(uintptr_t address, int write, struct aarch64_translation *out);
/* The application's extent that holds address (apps/os/large.c): base, size and SS_ACCESS_* bits; 0 when the address is
 * not in memory the application took with ss_memory_acquire or that a device class holds for it. */
int os_large_extent(uint64_t address, uint64_t *base, uint64_t *bytes, unsigned *access);
#endif
