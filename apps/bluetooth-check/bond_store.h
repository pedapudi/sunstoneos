/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLUETOOTH_HID_CHECK_BOND_STORE_H
#define BLUETOOTH_HID_CHECK_BOND_STORE_H
#include "sunstone_ble.h"

/* The LE HID case's bond, kept in the SDK's version-1 record (ss_ble_bond_encode): in memory when path is NULL, otherwise
 * in the file path on the volume (the card's FAT32 partition on a card boot), so that a later boot restores the bond. The
 * file is written and read through the storage service's file calls (include/sunstone_storage.h). Each returns 0 or a
 * negated errno value. */
/* -EEXIST when the volume already holds path, 0 when it does not. */
int bond_store_absent(const char *path);
/* Keep the record; a file is created and must not exist. */
int bond_store_save(const char *path, const struct ss_ble_bond_record *record);
/* Replace the cached bonds with the kept record, as ss_ble_bond_load does with a file. */
int bond_store_load(const char *path);
/* Wipe the record kept in memory. */
void bond_store_close(void);
#endif
