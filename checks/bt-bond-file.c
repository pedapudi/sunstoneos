/* SPDX-License-Identifier: Apache-2.0 */
#include "bond_card.h"
#include "bt_le_security.h"
#include "sunstone_app.h"
#include "sunstone_bonds.h"
#include "sunstone_fs.h"
#include "sunstone_storage.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { CLASSIC_PEERS = 6, LE_PEERS = 5, BOND_BYTES = 52 };
enum { SERVICE, CHARACTERISTIC, VALUE, CCC };
static const struct ss_ble_attribute attributes[] = {
    [SERVICE] = {.kind = SS_BLE_PRIMARY},
    [CHARACTERISTIC] = {.kind = SS_BLE_CHARACTERISTIC},
    [VALUE] = {.kind = SS_BLE_VALUE, .properties = SS_BLE_PROP_NOTIFY},
    [CCC] = {.kind = SS_BLE_CCC},
};
SS_BLE_DECLARE_SECURE_SERVER(SS_BLE_PERIPHERAL, 1, 0, 0, 23, attributes,
                             SS_BLE_NO_INPUT_NO_OUTPUT, LE_PEERS);

static const char path[] = SS_BOND_FILE_PATH;
static const char corrupt_path[] = "/CORRUPT.BIN";
static const char overflow_path[] = "/OVERFLOW.BIN";

int ss_ble_bonds_clear(void)
{
    bt_le_security_clear(&ss_ble);
    return 1;
}

int ss_ble_bond_import(const struct ss_ble_bond_record *record)
{
    return bt_le_security_import(&ss_ble, record);
}

static struct ss_ble_bond_record le_bond(unsigned peer)
{
    return (struct ss_ble_bond_record) {
        .bond = {.address = {(uint8_t)peer}, .level = SS_BLE_ENCRYPTED,
                 .has_irk = 1, .ltk = {0x10}, .irk = {0x20}},
    };
}

static void require_empty_le_table(void)
{
    for (unsigned slot = 0; slot < ss_ble.bonds; ++slot) {
        const struct ss_ble_bond empty = {0};
        assert(!memcmp(&ss_ble.bond_storage[slot], &empty, sizeof(empty)));
        for (unsigned i = 0; i < ss_ble.attribute_count; ++i)
            assert(!ss_ble.bond_ccc[slot * ss_ble.attribute_count + i]);
    }
}

/* The application defines its one file system in bond_disk.c, which this check of the card store does not link. */
struct ss_fs bond_files;
static const uint8_t bounds[] = {'S', 'S', 'B', 'W', '0', '0', '0', '4'};
static struct fwr_device card;
static int opened, writable, registered;
static uint64_t written;
static void *arena;

int ss_storage_enable(const void *blob, size_t bytes)
{
    assert(!opened && !registered && bytes == sizeof(bounds) && !memcmp(blob, bounds, bytes));
    opened = writable = 1;
    return 1;
}

int ss_storage_open_read(void)
{
    assert(!opened && !registered);
    opened = 1;
    return 1;
}

int ss_storage_region(void *base, size_t bytes)
{
    assert(opened && writable && !registered && base == arena);
    assert((uintptr_t)base % 64 == 0);
    assert(bytes == 4096);
    registered = 1;
    return 1;
}

int ss_storage_device(struct fwr_device *device)
{
    assert(opened);
    *device = card;
    return 1;
}

int ss_storage_close(void)
{
    assert(opened && writable == registered);
    opened = 0;
    return 1;
}

int ss_memory_acquire(uint64_t bytes, unsigned access, void **out)
{
    assert(!arena && access == (SS_MEMORY_READ | SS_MEMORY_WRITE));
    assert(posix_memalign(&arena, 64, bytes) == 0);
    memset(arena, 0, bytes);
    *out = arena;
    return 0;
}

int ss_memory_release(void *address)
{
    assert(address == arena && !opened);
    free(arena);
    arena = NULL;
    return 0;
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
    assert(opened && writable && registered && (fcntl(disk, F_GETFL) & O_ACCMODE) == O_RDWR);
    written += length;
    return pwrite(disk, bytes, length, (off_t)(lba * FWR_SECTOR)) == (ssize_t)length;
}

static void save(struct ss_fs *fs)
{
    assert(!ss_mkdir(fs, "/sunstone"));
    assert(!ss_mkdir(fs, "/sunstone/bt"));
    struct ss_ble_bond_record le = le_bond(1);
    assert(!ss_ble_bond_save(fs, NULL, &le));
    struct ss_classic_bond classic = {.key = {0x30}};
    for (unsigned i = 0; i < CLASSIC_PEERS; ++i) {
        classic.address[0] = (uint8_t)(i + 1);
        assert(!ss_classic_bond_save(fs, NULL, &classic));
    }
    classic.address[0] = 1; /* same address bytes as LE, distinct transport */
    classic.key[0] = 0x31;
    classic.flags = SS_CLASSIC_BOND_AUTHENTICATED | SS_CLASSIC_BOND_SECURE_CONNECTIONS;
    int fd = ss_open(fs, path, SS_O_WRONLY | SS_O_APPEND);
    assert(fd >= 0 && ss_write(fs, fd, "partial", 7) == 7 && !ss_close(fs, fd));
    assert(!ss_classic_bond_save(fs, NULL, &classic));

    for (unsigned i = 2; i <= LE_PEERS; ++i) {
        le = le_bond(i);
        assert(!ss_ble_bond_save(fs, NULL, &le));
    }
    le = le_bond(1);
    le.bond.ltk[0] = 0x11;
    assert(!ss_ble_bond_save(fs, NULL, &le)); /* replace an identity in the full table */
    le.ccc_handle = CCC + 1;
    le.ccc_bits = 1;
    assert(!ss_ble_bond_save(fs, NULL, &le));

    for (unsigned i = 1; i <= LE_PEERS + 1; ++i) {
        le = le_bond(i);
        assert(!ss_ble_bond_save(fs, overflow_path, &le));
    }

    struct ss_stat st;
    assert(!ss_stat(fs, path, &st) && st.size == BOND_BYTES * (3 + LE_PEERS + CLASSIC_PEERS));

    uint8_t bytes[BOND_BYTES * 2];
    fd = ss_open(fs, path, SS_O_RDONLY);
    assert(fd >= 0 && ss_read(fs, fd, bytes, sizeof(bytes)) == sizeof(bytes) && !ss_close(fs, fd));
    bytes[BOND_BYTES + 11] ^= 0x80; /* alter the Classic key while retaining its old CRC */
    fd = ss_open(fs, corrupt_path, SS_O_WRONLY | SS_O_CREAT | SS_O_EXCL);
    assert(fd >= 0 && ss_write(fs, fd, bytes, sizeof(bytes)) == sizeof(bytes) && !ss_close(fs, fd));
}

static void restore(struct ss_fs *fs)
{
    require_empty_le_table();
    assert(!ss_ble_bond_load(fs, NULL));
    for (unsigned i = 0; i < ss_ble.bonds; ++i) {
        struct ss_ble_bond_record expected = le_bond(i + 1);
        if (!i)
            expected.bond.ltk[0] = 0x11;
        assert(!memcmp(&expected.bond, &ss_ble.bond_storage[i], sizeof(expected.bond)));
        assert(ss_ble.bond_ccc[i * ss_ble.attribute_count + CCC] == (i == 0));
    }
    const struct ss_ble_bond_record excess = le_bond(LE_PEERS + 1);
    assert(ss_ble_bond_import(&excess) == 0);
    assert(ss_ble_bond_load(fs, overflow_path) == -ENOSPC);
    require_empty_le_table();

    struct ss_classic_bond classic[CLASSIC_PEERS] = {0};
    size_t count = 0;
    assert(!ss_classic_bond_load(fs, NULL, classic, CLASSIC_PEERS, &count) && count == CLASSIC_PEERS);
    for (unsigned i = 0; i < count; ++i)
        assert(classic[i].address[0] == i + 1 && classic[i].key[0] == (i ? 0x30 : 0x31));
    assert(classic[0].flags == (SS_CLASSIC_BOND_AUTHENTICATED | SS_CLASSIC_BOND_SECURE_CONNECTIONS));

    assert(ss_classic_bond_load(fs, NULL, classic, CLASSIC_PEERS - 1, &count) == -ENOSPC && !count);
    const struct ss_classic_bond empty[CLASSIC_PEERS - 1] = {0};
    assert(!memcmp(classic, empty, sizeof(empty)));
    assert(ss_ble_bond_load(fs, corrupt_path) == -EBADMSG);
    require_empty_le_table();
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

    card = (struct fwr_device) {
        .context = &disk, .read = card_read, .write = card_write,
        .sectors = st.st_size / FWR_SECTOR, .au_sectors = 1,
    };
    assert(!bond_card_start(bounds, sizeof(bounds), !writing));
    if (writing)
        save(&bond_files);
    else
        restore(&bond_files);
    struct fwr_wear wear = {0};
    assert(!bond_card_close(&wear) && !opened && !arena);
    assert(wear.bytes_written == written && (written != 0) == writing);
    if (writing)
        assert(!fsync(disk));
    assert(!close(disk));
    puts(writing ? "Saved mixed Bluetooth records." : "Restored both transports from a fresh process.");
    return 0;
}
