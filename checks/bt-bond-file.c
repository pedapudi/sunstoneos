/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_ble.h"
#include "sunstone_bonds.h"
#include "sunstone_fs.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { CLASSIC_PEERS = 6, BOND_BYTES = 52 };
static const char path[] = "/BONDS.BIN";
static const char corrupt_path[] = "/CORRUPT.BIN";
static const struct ss_ble_bond_record le_bond = {
    .bond = {.address = {1}, .level = SS_BLE_ENCRYPTED, .has_irk = 1,
             .ltk = {0x10}, .irk = {0x20}},
    .ccc_handle = 0x1234,
    .ccc_bits = 1,
};
static struct ss_ble_bond_record loaded_le;
static unsigned le_count;

int ss_ble_bonds_clear(void)
{
    loaded_le = (struct ss_ble_bond_record){0};
    le_count = 0;
    return 1;
}

int ss_ble_bond_import(const struct ss_ble_bond_record *record)
{
    assert(!le_count);
    loaded_le = *record;
    ++le_count;
    return 1;
}

static int card_read(void *context, uint64_t lba, uint32_t count, uint8_t *bytes)
{
    const int disk = *(const int *)context;
    const size_t length = (size_t)count * FWR_SECTOR;
    return pread(disk, bytes, length, (off_t)(lba * FWR_SECTOR)) == (ssize_t)length;
}

static int card_write(void *context, uint64_t lba, uint32_t count, const uint8_t *bytes)
{
    const int disk = *(const int *)context;
    const size_t length = (size_t)count * FWR_SECTOR;
    assert((fcntl(disk, F_GETFL) & O_ACCMODE) == O_RDWR);
    return pwrite(disk, bytes, length, (off_t)(lba * FWR_SECTOR)) == (ssize_t)length;
}

static void save(struct ss_fs *fs)
{
    assert(!ss_ble_bond_save(fs, path, &le_bond));
    struct ss_classic_bond classic = {.key = {0x30}};
    for (unsigned i = 0; i < CLASSIC_PEERS; ++i) {
        classic.address[0] = (uint8_t)(i + 1);
        assert(!ss_classic_bond_save(fs, path, &classic));
    }
    classic.address[0] = 1; /* same address bytes as LE, distinct transport */
    classic.key[0] = 0x31;
    classic.flags = SS_CLASSIC_BOND_AUTHENTICATED | SS_CLASSIC_BOND_SECURE_CONNECTIONS;
    int fd = ss_open(fs, path, SS_O_WRONLY | SS_O_APPEND);
    assert(fd >= 0 && ss_write(fs, fd, "partial", 7) == 7 && !ss_close(fs, fd));
    assert(!ss_classic_bond_save(fs, path, &classic));
    struct ss_stat st;
    assert(!ss_stat(fs, path, &st) && st.size == BOND_BYTES * (2 + CLASSIC_PEERS));

    uint8_t bytes[BOND_BYTES * 2];
    fd = ss_open(fs, path, SS_O_RDONLY);
    assert(fd >= 0 && ss_read(fs, fd, bytes, sizeof(bytes)) == sizeof(bytes) && !ss_close(fs, fd));
    bytes[BOND_BYTES + 11] ^= 0x80; /* alter the Classic key while retaining its old CRC */
    fd = ss_open(fs, corrupt_path, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    assert(fd >= 0 && ss_write(fs, fd, bytes, sizeof(bytes)) == sizeof(bytes) && !ss_close(fs, fd));
}

static void restore(struct ss_fs *fs)
{
    assert(!le_count && !ss_ble_bond_load(fs, path) && le_count == 1);
    assert(!memcmp(&le_bond.bond, &loaded_le.bond, sizeof(le_bond.bond)));
    assert(loaded_le.ccc_handle == le_bond.ccc_handle && loaded_le.ccc_bits == le_bond.ccc_bits);

    struct ss_classic_bond classic[CLASSIC_PEERS] = {0};
    size_t count = 0;
    assert(!ss_classic_bond_load(fs, path, classic, CLASSIC_PEERS, &count) && count == CLASSIC_PEERS);
    for (unsigned i = 0; i < count; ++i)
        assert(classic[i].address[0] == i + 1 && classic[i].key[0] == (i ? 0x30 : 0x31));
    assert(classic[0].flags == (SS_CLASSIC_BOND_AUTHENTICATED | SS_CLASSIC_BOND_SECURE_CONNECTIONS));

    assert(ss_classic_bond_load(fs, path, classic, CLASSIC_PEERS - 1, &count) == -ENOSPC && !count);
    const struct ss_classic_bond empty[CLASSIC_PEERS - 1] = {0};
    assert(!memcmp(classic, empty, sizeof(empty)));
    assert(ss_ble_bond_load(fs, corrupt_path) == -EBADMSG && !le_count);
    assert(ss_classic_bond_load(fs, corrupt_path, classic, CLASSIC_PEERS, &count) == -EBADMSG && !count);
    assert(!ss_classic_bond_load(fs, "/MISSING.BIN", NULL, 0, &count) && !count);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const int writing = !strcmp(argv[1], "save");
    assert(writing || !strcmp(argv[1], "restore"));
    int disk = open(argv[2], writing ? O_RDWR : O_RDONLY);
    struct stat st;
    assert(disk >= 0 && !fstat(disk, &st) && st.st_size > 0 && st.st_size % FWR_SECTOR == 0);

    struct ss_fs fs;
    struct fwr_volume volume;
    uint8_t cluster[FWR_SECTOR], window[2 * FWR_FAT_WINDOW_SECTORS * FWR_SECTOR];
    uint8_t buffer[SS_FS_MAX_FILES * FWR_SECTOR];
    const struct fwr_config config = {
        .device = {.context = &disk, .read = card_read, .write = card_write,
                   .sectors = st.st_size / FWR_SECTOR, .au_sectors = 1},
        .sectors = st.st_size / FWR_SECTOR,
        .cluster_buffer = cluster, .cluster_buffer_bytes = sizeof(cluster), .fat_window = window,
        .grow_bytes = FWR_SECTOR,
    };
    assert(!fwr_mount(&volume, &config));
    assert(!ss_fs_init_files(&fs, &volume, buffer, FWR_SECTOR, 1));
    if (writing)
        save(&fs);
    else
        restore(&fs);
    assert(!fwr_unmount(&volume));
    if (writing)
        assert(!fsync(disk));
    assert(!close(disk));
    puts(writing ? "Saved mixed Bluetooth records." : "Restored both transports from a fresh process.");
    return 0;
}
