/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_BLUETOOTH_CLASSIC_H
#define SUNSTONE_OS_BLUETOOTH_CLASSIC_H

#include <stdint.h>
struct bt_hci;
struct bt_acl_le_ops;
struct ss_bluetooth_classic;
extern const struct ss_bluetooth_classic *os_classic_declaration;

int os_classic_selected(void);
int os_classic_hfp_selected(void);
unsigned os_classic_receive_bytes(void);
void os_classic_event_mask(uint8_t mask[8]);
int os_classic_init(struct bt_hci *, uint64_t deadline);
/* An LE host on the same controller (include/bt_acl.h), between init and its first command. */
int os_classic_share(const struct bt_acl_le_ops *, unsigned links);
int os_classic_step(unsigned budget, uint64_t deadline);
int os_classic_stop(uint64_t deadline);
int os_classic_stopped(void);
uint32_t os_classic_fault_detail(void);
/* The encryption events the security owner has seen (struct ss_bluetooth_status). */
void os_classic_encryption_counts(uint16_t *changes, uint16_t *refreshes);
uint32_t os_classic_fault_site(void);
uint64_t os_classic_progress(void);
uint64_t os_classic_deadline(uint64_t until);
void os_classic_notify(void);

#endif
