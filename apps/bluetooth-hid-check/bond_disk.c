/* SPDX-License-Identifier: Apache-2.0 */
#include "bond_disk.h"
#include "sunstone_app.h"
#include <sunstone_stack_callbacks.h>
#include <string.h>

/* A minimum-cluster-count FAT32 volume, with one sector per cluster.
 * The application owns the entire block device in RAM. */
enum {
    CLUSTERS = 65525,
    ROOT_CLUSTER = 2,
    RESERVED = 32,
    FSINFO = 1,
    BACKUP_BOOT = 6,
    FAT_COPIES = 2,
    FAT_SECTORS = ((CLUSTERS + 2) * 4 + FWR_SECTOR - 1) / FWR_SECTOR,
    SECTORS = RESERVED + FAT_COPIES * FAT_SECTORS + CLUSTERS,
    DISK_BYTES = SECTORS * FWR_SECTOR,
};

struct ss_fs bond_files;
static struct fwr_volume volume;
static void *disk;
static int mounted;
static uint8_t cluster[FWR_SECTOR] __attribute__((aligned(64)));
static uint8_t fat_window[2 * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR];
static uint8_t file_buffer[2 * FWR_SECTOR];

static int disk_read(void *context, uint64_t sector, uint32_t count, uint8_t *buffer)
{
    if (sector >= SECTORS || count > SECTORS - sector) return 0;
    memcpy(buffer, (const uint8_t *)context + sector * FWR_SECTOR, count * FWR_SECTOR);
    return 1;
}

static int disk_write(void *context, uint64_t sector, uint32_t count, const uint8_t *buffer)
{
    if (sector >= SECTORS || count > SECTORS - sector) return 0;
    memcpy((uint8_t *)context + sector * FWR_SECTOR, buffer, count * FWR_SECTOR);
    return 1;
}

static void put16(uint8_t *p, uint16_t value)
{
    p[0] = (uint8_t)value;
    p[1] = (uint8_t)(value >> 8);
}

static void put32(uint8_t *p, uint32_t value)
{
    put16(p, (uint16_t)value);
    put16(p + 2, (uint16_t)(value >> 16));
}

static void format(uint8_t *boot)
{
    memset(boot, 0, DISK_BYTES);
    /* FAT32 BPB, one sector per cluster, mirrored FATs and a clean root. */
    boot[0] = 0xeb;
    boot[1] = 0x58;
    boot[2] = 0x90;
    memcpy(boot + 3, "SUNSTONE", 8);
    put16(boot + 11, FWR_SECTOR);
    boot[13] = 1;
    put16(boot + 14, RESERVED);
    boot[16] = FAT_COPIES;
    boot[21] = 0xf8;
    put32(boot + 32, SECTORS);
    put32(boot + 36, FAT_SECTORS);
    put32(boot + 44, ROOT_CLUSTER);
    put16(boot + 48, FSINFO);
    put16(boot + 50, BACKUP_BOOT);
    boot[64] = 0x80;
    boot[66] = 0x29;
    memcpy(boot + 71, "BOND TEST  FAT32   ", 19);
    put16(boot + 510, 0xaa55);
    memcpy(boot + BACKUP_BOOT * FWR_SECTOR, boot, FWR_SECTOR);

    uint8_t *info = boot + FSINFO * FWR_SECTOR;
    put32(info, 0x41615252);
    put32(info + 484, 0x61417272);
    put32(info + 488, CLUSTERS - 1);
    put32(info + 492, ROOT_CLUSTER + 1);
    put32(info + 508, 0xaa550000);
    memcpy(boot + (BACKUP_BOOT + FSINFO) * FWR_SECTOR, info, FWR_SECTOR);

    for (unsigned i = 0; i < FAT_COPIES; ++i) {
        uint8_t *fat = boot + (RESERVED + i * FAT_SECTORS) * FWR_SECTOR;
        put32(fat, 0x0ffffff8);
        put32(fat + 4, 0x0fffffff);
        put32(fat + ROOT_CLUSTER * 4, 0x0fffffff);
    }
}

static int mount(void)
{
    SS_STACK_TARGET(fwr_config.now, 0);
    SS_STACK_TARGET(fwr_device.yield, 0);
    SS_STACK_TARGET(fwr_device.transaction, 0);
    SS_STACK_TARGET(fwr_device.write_classified, 0);
    SS_STACK_TARGET(fwr_device.write_start, 0);
    SS_STACK_TARGET(fwr_device.write_status, 0);
    struct fwr_config config = {
        .device = { .context = disk,
                    .read = SS_STACK_BIND(fwr_device.read, disk_read),
                    .write = SS_STACK_BIND(fwr_device.write, disk_write),
                    .sectors = SECTORS, .au_sectors = 1 },
        .sectors = SECTORS, .cluster_buffer = cluster, .cluster_buffer_bytes = sizeof(cluster),
        .fat_window = fat_window, .grow_bytes = FWR_SECTOR,
    };
    int r = fwr_mount(&volume, &config);
    if (r) return r;
    mounted = 1;
    return ss_fs_init_files(&bond_files, &volume, file_buffer, sizeof(file_buffer), 1);
}

int bond_disk_start(void)
{
    int r = ss_memory_acquire(DISK_BYTES, SS_MEMORY_READ | SS_MEMORY_WRITE, &disk);
    if (r) return r;
    format(disk);
    return mount();
}

int bond_disk_remount(void)
{
    int r = fwr_unmount(&volume);
    if (r) return r;
    mounted = 0;
    memset(&bond_files, 0, sizeof(bond_files));
    memset(file_buffer, 0, sizeof(file_buffer));
    return mount();
}

int bond_disk_close(void)
{
    if (!disk) return 0;
    int r = mounted ? fwr_unmount(&volume) : 0;
    mounted = 0;
    /* Wipe the file and metadata before returning the pages to the allocator. */
    memset(disk, 0, DISK_BYTES);
    memset(file_buffer, 0, sizeof(file_buffer));
    int released = ss_memory_release(disk);
    disk = NULL;
    return r ? r : released;
}
