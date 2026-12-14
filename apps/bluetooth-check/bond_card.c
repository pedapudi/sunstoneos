/* SPDX-License-Identifier: Apache-2.0 */
#include "bond_card.h"
#include "sunstone_app.h"
#include "sunstone_storage.h"
#include <errno.h>
#include <string.h>

/* The SD owner requires a 4 KiB registered region. This app uses one
 * file backed by one filesystem sector within that region. */
enum { SD_REGION_BYTES = 4096 };
/* bond_files, the one file system of hid.c, is bond_disk.c's: a session uses one store or the other. */
static struct fwr_volume volume;
static void *arena;
static size_t arena_bytes;
static int card_open, mounted, read_only;

int bond_card_start(const void *bounds, size_t bounds_bytes, int restore)
{
    card_open = 1;
    read_only = restore;
    const int opened = restore ? ss_storage_open_read() : ss_storage_enable(bounds, bounds_bytes);
    struct fwr_device device;
    if (!opened || !ss_storage_device(&device))
        return -EIO;

    uint8_t probe[FWR_SECTOR] __attribute__((aligned(64)));
    uint64_t first, sectors;
    size_t cluster_bytes, bitmap_bytes;
    int r = fwr_probe(&device, probe, &first, &sectors, &cluster_bytes, &bitmap_bytes);
    if (r)
        return -ss_errno(r);

    const size_t fat_bytes = 2u * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR;
    arena_bytes = SD_REGION_BYTES + cluster_bytes + fat_bytes;
    if (ss_memory_acquire(arena_bytes, SS_MEMORY_READ | SS_MEMORY_WRITE, &arena))
        return -ENOMEM;

    uint8_t *file = arena;
    uint8_t *cluster = file + SD_REGION_BYTES;
    uint8_t *fat = cluster + cluster_bytes;
    if (!restore && !ss_storage_region(file, SD_REGION_BYTES))
        return -EIO;

    const struct fwr_config config = {
        .device = device, .base = first, .sectors = sectors,
        .cluster_buffer = cluster, .cluster_buffer_bytes = cluster_bytes,
        .fat_window = fat, .grow_bytes = cluster_bytes,
    };
    r = fwr_mount(&volume, &config);
    if (r)
        return -ss_errno(r);
    mounted = 1;
    return ss_fs_init_files(&bond_files, &volume, file, FWR_SECTOR, 1);
}

int bond_card_close(struct fwr_wear *wear)
{
    int r = 0;
    if (mounted) {
        /* A checkpoint can write filesystem hints. The read-only phase
         * closes its last descriptor before retiring the card. */
        if (!read_only)
            r = fwr_unmount(&volume);
        *wear = *fwr_wear(&volume);
        mounted = 0;
    }
    if (card_open) {
        if (!ss_storage_close())
            return -ss_errno(r ? r : FWR_IO);
        card_open = 0;
    }
    if (arena) {
        memset(arena, 0, arena_bytes);
        if (ss_memory_release(arena) && !r)
            r = FWR_IO;
        arena = NULL;
    }
    return r ? -ss_errno(r) : 0;
}
