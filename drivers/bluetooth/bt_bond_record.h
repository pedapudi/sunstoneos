/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BT_BOND_RECORD_H
#define BT_BOND_RECORD_H

#include "sunstone_bonds.h"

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
