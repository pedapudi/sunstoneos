// SPDX-License-Identifier: Apache-2.0
#include "sunstone_stack_callbacks.h"
#include "bt_bond_record.h"
#include "sunstone_ble.h"
#include "sunstone_fs.h"
#include <errno.h>
#include <string.h>

/* Version 1 records share a fixed width and CRC. SBL carries LE identity,
 * keys and CCC fields. SBC carries the Classic identity, flags and Link Key
 * followed by zero bytes. The key structures have no ABI padding. */
enum { BOND_CHECKSUM = SS_BOND_FILE_RECORD_BYTES - sizeof(uint32_t) };
enum bond_kind { BOND_LE = 'L', BOND_CLASSIC = 'C' };
_Static_assert(sizeof(struct ss_ble_bond) == 41, "LE bond wire record");
_Static_assert(sizeof(struct ss_classic_bond) == 23, "Classic bond wire record");

static void erase(void *bytes, size_t length)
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

static int checked(const uint8_t *bytes)
{
    if (bytes[0] != 'S' || bytes[1] != 'B' || bytes[3] != 1 ||
        (bytes[2] != BOND_LE && bytes[2] != BOND_CLASSIC))
        return 0;
    const uint32_t crc = checksum(bytes);
    for (size_t i = 0; i < sizeof(crc); ++i)
        if (bytes[BOND_CHECKSUM + i] != (uint8_t)(crc >> (8u * i)))
            return 0;
    if (bytes[2] == BOND_CLASSIC)
        for (size_t i = 4 + sizeof(struct ss_classic_bond); i < BOND_CHECKSUM; ++i)
            if (bytes[i])
                return 0;
    return 1;
}

static void seal(uint8_t bytes[SS_BOND_FILE_RECORD_BYTES])
{
    const uint32_t crc = checksum(bytes);
    for (size_t i = 0; i < sizeof(crc); ++i)
        bytes[BOND_CHECKSUM + i] = (uint8_t)(crc >> (8u * i));
}

void ss_ble_bond_encode(const struct ss_ble_bond_record *record,
                        uint8_t bytes[SS_BOND_FILE_RECORD_BYTES])
{
    memset(bytes, 0, SS_BOND_FILE_RECORD_BYTES);
    bytes[0] = 'S';
    bytes[1] = 'B';
    bytes[2] = BOND_LE;
    bytes[3] = 1;
    memcpy(bytes + 4, &record->bond, sizeof(record->bond));
    bytes[45] = (uint8_t)record->ccc_handle;
    bytes[46] = (uint8_t)(record->ccc_handle >> 8);
    bytes[47] = record->ccc_bits;
    seal(bytes);
}

static void decode_le(struct ss_ble_bond_record *record, const uint8_t *bytes)
{
    memcpy(&record->bond, bytes + 4, sizeof(record->bond));
    record->ccc_handle = (uint16_t)(bytes[45] | (unsigned)bytes[46] << 8);
    record->ccc_bits = bytes[47];
}

int ss_ble_bond_decode(struct ss_ble_bond_record *record,
                       const uint8_t bytes[SS_BOND_FILE_RECORD_BYTES])
{
    if (!checked(bytes))
        return -EBADMSG;
    if (bytes[2] != BOND_LE)
        return 0;
    decode_le(record, bytes);
    return 1;
}

static int append(struct ss_fs *fs, const char *path, uint8_t bytes[SS_BOND_FILE_RECORD_BYTES])
{
    int r = ss_open(fs, path ? path : SS_BOND_FILE_PATH, SS_O_WRONLY | SS_O_CREAT | SS_O_APPEND);
    if (r >= 0) {
        const int fd = r;
        struct ss_stat st;
        r = ss_fstat(fs, fd, &st);
        /* An interrupted append may leave a suffix shorter than a record. */
        if (!r && st.size % SS_BOND_FILE_RECORD_BYTES)
            r = ss_ftruncate(fs, fd, st.size - st.size % SS_BOND_FILE_RECORD_BYTES);
        if (!r) {
            const ssize_t written = ss_write(fs, fd, bytes, SS_BOND_FILE_RECORD_BYTES);
            r = written == SS_BOND_FILE_RECORD_BYTES ? ss_fsync(fs, fd) : written < 0 ? (int)written : -EIO;
        }
        const int closed = ss_close(fs, fd);
        if (!r)
            r = closed;
    }
    erase(bytes, SS_BOND_FILE_RECORD_BYTES);
    return r;
}

int ss_ble_bond_save(struct ss_fs *fs, const char *path, const struct ss_ble_bond_record *record)
{
    if (!fs || !record)
        return -EINVAL;
    uint8_t bytes[SS_BOND_FILE_RECORD_BYTES];
    ss_ble_bond_encode(record, bytes);
    return append(fs, path, bytes);
}

int ss_classic_bond_save(struct ss_fs *fs, const char *path, const struct ss_classic_bond *bond)
{
    if (!fs || !bt_classic_bond_valid(bond))
        return -EINVAL;
    uint8_t bytes[SS_BOND_FILE_RECORD_BYTES] = {'S', 'B', BOND_CLASSIC, 1};
    memcpy(bytes + 4, bond, sizeof(*bond));
    seal(bytes);
    return append(fs, path, bytes);
}

static int load(struct ss_fs *fs, const char *path, enum bond_kind kind,
                int (*import)(void *, const uint8_t *), void *context)
{
    const int fd = ss_open(fs, path ? path : SS_BOND_FILE_PATH, SS_O_RDONLY);
    if (fd < 0)
        return fd == -ENOENT ? 0 : fd;

    uint8_t bytes[SS_BOND_FILE_RECORD_BYTES];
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
        if (bytes[2] == kind && (r = SS_STACK_CALL(bond_file.import, import)(context, bytes)))
            break;
    }
    erase(bytes, sizeof(bytes));
    const int closed = ss_close(fs, fd);
    return r ? r : closed;
}

static int import_le(void *context, const uint8_t *bytes)
{
    (void)context;
    struct ss_ble_bond_record record;
    decode_le(&record, bytes);
    const int imported = ss_ble_bond_import(&record);
    erase(&record, sizeof(record));
    return imported == 1 ? 0 : imported < 0 ? -EBADMSG : -ENOSPC;
}

int ss_ble_bond_load(struct ss_fs *fs, const char *path)
{
    if (!fs || ss_ble_bonds_clear() != 1)
        return -EINVAL;
    const int r = load(fs, path, BOND_LE, SS_STACK_BIND(bond_file.import, import_le), NULL);
    if (r)
        (void)ss_ble_bonds_clear();
    return r;
}

struct classic_records {
    struct ss_classic_bond *records;
    size_t count, capacity;
};

static int import_classic(void *context, const uint8_t *bytes)
{
    struct classic_records *store = context;
    struct ss_classic_bond record;
    memcpy(&record, bytes + 4, sizeof(record));
    int r = -EBADMSG;
    if (bt_classic_bond_valid(&record)) {
        size_t i = 0;
        while (i < store->count && memcmp(store->records[i].address, record.address, sizeof(record.address)))
            ++i;
        if (i == store->capacity)
            r = -ENOSPC;
        else {
            store->records[i] = record;
            if (i == store->count)
                ++store->count;
            r = 0;
        }
    }
    erase(&record, sizeof(record));
    return r;
}

int ss_classic_bond_load(struct ss_fs *fs, const char *path,
                         struct ss_classic_bond *records, size_t capacity, size_t *loaded)
{
    if (!loaded)
        return -EINVAL;
    *loaded = 0;
    if (!fs || (capacity && !records) || capacity > SIZE_MAX / sizeof(*records))
        return -EINVAL;
    struct classic_records store = {.records = records, .capacity = capacity};
    const int r = load(fs, path, BOND_CLASSIC, SS_STACK_BIND(bond_file.import, import_classic), &store);
    if (r)
        erase(records, store.count * sizeof(*records));
    else
        *loaded = store.count;
    return r;
}
