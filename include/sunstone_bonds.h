/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BONDS_H
#define SUNSTONE_BONDS_H

#include <stddef.h>
#include <stdint.h>

#define SS_BOND_FILE_PATH "/sunstone/bt/bonds"

/* Width of one version-1 record for LE or Classic Bluetooth. */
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

#endif
