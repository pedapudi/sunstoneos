/* SPDX-License-Identifier: Apache-2.0 */
#ifndef BLUETOOTH_HID_CHECK_BOND_DISK_H
#define BLUETOOTH_HID_CHECK_BOND_DISK_H

#include "sunstone_fs.h"

extern struct ss_fs bond_files;
int bond_disk_start(void);
int bond_disk_remount(void);
int bond_disk_close(void);

#endif
