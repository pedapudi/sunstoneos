/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BT_BOND_RECORD_H
#define BT_BOND_RECORD_H

#include "sunstone_bonds.h"

/* Private to the owner of a mounted volume. A null path selects SS_BOND_FILE_PATH. */
struct ss_ble_bond_record;
struct ss_fs;
int ss_ble_bond_load(struct ss_fs *fs, const char *path);
int ss_ble_bond_save(struct ss_fs *fs, const char *path, const struct ss_ble_bond_record *record);
int ss_classic_bond_save(struct ss_fs *, const char *path,
                         const struct ss_classic_bond *);
int ss_classic_bond_load(struct ss_fs *, const char *path,
                         struct ss_classic_bond *records, size_t capacity,
                         size_t *loaded);

static inline int bt_classic_bond_valid(const struct ss_classic_bond *bond)
{
    unsigned address = 0, key = 0;
    if (!bond || bond->flags & ~(SS_CLASSIC_BOND_AUTHENTICATED |
                                SS_CLASSIC_BOND_SECURE_CONNECTIONS))
        return 0;
    for (size_t i = 0; i < sizeof(bond->address); ++i)
        address |= bond->address[i];
    for (size_t i = 0; i < sizeof(bond->key); ++i)
        key |= bond->key[i];
    return address && key;
}

#endif
