// SPDX-License-Identifier: Apache-2.0
#include "sunstone_ble.h"
#include "sunstone_fs.h"
#include <errno.h>
#include <string.h>

/* Version 1: magic, identity and keys, little-endian CCC handle and bits,
 * then CRC-32. The byte-only key structure has no ABI padding. */
enum { BOND_BYTES = 52, BOND_CHECKSUM = 48 };
_Static_assert(sizeof(struct ss_ble_bond) == 41, "bond wire record");

static void erase(uint8_t *bytes, size_t length)
{
    volatile uint8_t *p = bytes;
    while (length--)
        *p++ = 0;
}

static uint32_t checksum(const uint8_t *bytes)
{
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < BOND_CHECKSUM; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static unsigned checked(const uint8_t *bytes)
{
    const uint32_t crc = checksum(bytes);
    for (unsigned i = 0; i < sizeof(crc); ++i)
        if (bytes[BOND_CHECKSUM + i] != (uint8_t)(crc >> (8u * i)))
            return 0;
    return bytes[0] == 'S' && bytes[1] == 'B' && bytes[2] == 'L' && bytes[3] == 1;
}

int ss_ble_bond_save(struct ss_fs *fs, const char *path, const struct ss_ble_bond_record *record)
{
    if (!fs || !path || !record)
        return -EINVAL;
    uint8_t bytes[BOND_BYTES] = {'S', 'B', 'L', 1};
    memcpy(bytes + 4, &record->bond, sizeof(record->bond));
    bytes[45] = (uint8_t)record->ccc_handle;
    bytes[46] = (uint8_t)(record->ccc_handle >> 8);
    bytes[47] = record->ccc_bits;
    const uint32_t crc = checksum(bytes);
    for (unsigned i = 0; i < sizeof(crc); ++i)
        bytes[BOND_CHECKSUM + i] = (uint8_t)(crc >> (8u * i));

    int r = ss_open(fs, path, SS_O_WRONLY | SS_O_CREAT | SS_O_APPEND);
    if (r >= 0) {
        const int fd = r;
        struct ss_stat st;
        r = ss_fstat(fs, fd, &st);
        /* An interrupted append may leave a suffix shorter than a record. */
        if (!r && st.size % BOND_BYTES)
            r = ss_ftruncate(fs, fd, st.size - st.size % BOND_BYTES);
        if (!r) {
            const ssize_t written = ss_write(fs, fd, bytes, sizeof(bytes));
            r = written == sizeof(bytes) ? ss_fsync(fs, fd) : written < 0 ? (int)written : -EIO;
        }
        const int closed = ss_close(fs, fd);
        if (!r)
            r = closed;
    }
    erase(bytes, sizeof(bytes));
    return r;
}

int ss_ble_bond_load(struct ss_fs *fs, const char *path)
{
    if (!fs || !path || ss_ble_bonds_clear() != 1)
        return -EINVAL;
    const int fd = ss_open(fs, path, SS_O_RDONLY);
    if (fd < 0)
        return fd == -ENOENT ? 0 : fd;

    uint8_t bytes[BOND_BYTES];
    struct ss_ble_bond_record record;
    int r = 0;
    for (;;) {
        const ssize_t read = ss_read(fs, fd, bytes, sizeof(bytes));
        if (read < 0) {
            r = (int)read;
            break;
        }
        if (read != sizeof(bytes))
            break;
        if (!checked(bytes)) {
            r = -EBADMSG;
            break;
        }
        memcpy(&record.bond, bytes + 4, sizeof(record.bond));
        record.ccc_handle = (uint16_t)(bytes[45] | (unsigned)bytes[46] << 8);
        record.ccc_bits = bytes[47];
        const int imported = ss_ble_bond_import(&record);
        if (imported != 1) {
            r = imported < 0 ? -EBADMSG : -ENOSPC;
            break;
        }
    }
    erase(bytes, sizeof(bytes));
    erase((uint8_t *)&record, sizeof(record));
    const int closed = ss_close(fs, fd);
    if (!r)
        r = closed;
    if (r)
        (void)ss_ble_bonds_clear();
    return r;
}
