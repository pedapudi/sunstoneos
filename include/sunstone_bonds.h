/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BONDS_H
#define SUNSTONE_BONDS_H

#include <stddef.h>
#include <stdint.h>

struct ss_fs;

#define SS_BOND_FILE_PATH "/sunstone/bt/bonds"

/* Width of one version-1 record written by either bond save function. */
#define SS_BOND_FILE_RECORD_BYTES 52u

/* The 128-bit BR/EDR Link Key in HCI Link Key Notification and Link Key
 * Request Reply (Core 5.4, Vol 4, Part E). The peer address uses HCI byte order. */
#define SS_CLASSIC_LINK_KEY_BYTES 16u
enum ss_classic_bond_flags {
    SS_CLASSIC_BOND_AUTHENTICATED = 1u,
    SS_CLASSIC_BOND_SECURE_CONNECTIONS = 2u,
};
struct ss_classic_bond {
    uint8_t address[6], flags, key[SS_CLASSIC_LINK_KEY_BYTES];
};

/* From the application task. A NULL path selects SS_BOND_FILE_PATH. The file may also hold records written by
 * ss_ble_bond_save. Save appends one verified key and syncs the file.
 * Load returns one record per Classic identity, using the latest entry.
 * It returns 0 with *loaded set on success (including an absent file),
 * -ENOSPC when identities exceed capacity, or another negated errno.
 * On error, *loaded is zero and any keys decoded by this call are erased. */
int ss_classic_bond_save(struct ss_fs *, const char *path,
                         const struct ss_classic_bond *);
int ss_classic_bond_load(struct ss_fs *, const char *path,
                         struct ss_classic_bond *records, size_t capacity,
                         size_t *loaded);

#endif
