/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLUETOOTH_HID_CHECK_BOND_CARD_H
#define BLUETOOTH_HID_CHECK_BOND_CARD_H
#include "sunstone_fs.h"

extern struct ss_fs bond_files;
int bond_card_start(const void *bounds, size_t bounds_bytes, int restore);
int bond_card_close(struct fwr_wear *wear);
#endif
