/* SPDX-License-Identifier: Apache-2.0 */
#include "bond_store.h"
#include "sunstone_app.h"
#include "sunstone_bonds.h"
#include "sunstone_storage.h"
#include <errno.h>
#include <string.h>

static uint8_t kept[SS_BOND_FILE_RECORD_BYTES];
static int keeping;

int bond_store_absent(const char *path)
{
    uint64_t size = 0;
    int directory = 0;
    const int r = ss_file_stat(path, &size, &directory);
    return r == -ENOENT ? 0 : r ? r : -EEXIST;
}

int bond_store_save(const char *path, const struct ss_ble_bond_record *record)
{
    uint8_t bytes[SS_BOND_FILE_RECORD_BYTES];
    ss_ble_bond_encode(record, bytes);
    if (!path) {
        memcpy(kept, bytes, sizeof kept);
        keeping = 1;
        memset(bytes, 0, sizeof bytes);
        return 0;
    }
    const int fd = ss_file_open(path, SS_FILE_WRITE | SS_FILE_CREATE | SS_FILE_EXCLUSIVE);
    if (fd < 0) { memset(bytes, 0, sizeof bytes); return fd; }
    const long put = ss_file_write(fd, 0, bytes, sizeof bytes);
    memset(bytes, 0, sizeof bytes);
    /* The close puts the record and the directory entry on the volume. */
    const int r = ss_file_close(fd);
    if (put != (long)sizeof bytes) return put < 0 ? (int)put : -EIO;
    return r;
}

int bond_store_load(const char *path)
{
    uint8_t bytes[SS_BOND_FILE_RECORD_BYTES];
    int r = 0;
    if (!path) {
        if (!keeping) return -ENOENT;
        memcpy(bytes, kept, sizeof bytes);
    } else {
        uint64_t size = 0;
        int directory = 0;
        r = ss_file_stat(path, &size, &directory);
        if (r) return r;
        if (directory || size != sizeof bytes) return -EBADMSG;
        const int fd = ss_file_open(path, SS_FILE_READ);
        if (fd < 0) return fd;
        const long got = ss_file_read(fd, 0, bytes, sizeof bytes);
        r = ss_file_close(fd);
        if (got != (long)sizeof bytes) r = got < 0 ? (int)got : -EBADMSG;
    }
    struct ss_ble_bond_record record;
    memset(&record, 0, sizeof record);
    /* An LE record decodes to 1; the case keeps no Classic record. */
    if (!r && ss_ble_bond_decode(&record, bytes) != 1) r = -EBADMSG;
    /* The cached set is cleared before the import: the restore link can only accept encryption proved with this key. */
    if (!r && ss_ble_bonds_clear() != 1) r = -EIO;
    if (!r && ss_ble_bond_import(&record) != 1) r = -EIO;
    memset(&record, 0, sizeof record);
    memset(bytes, 0, sizeof bytes);
    return r;
}

void bond_store_close(void)
{
    memset(kept, 0, sizeof kept);
    keeping = 0;
}
