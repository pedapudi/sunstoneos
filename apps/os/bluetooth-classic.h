/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_BLUETOOTH_CLASSIC_H
#define SUNSTONE_OS_BLUETOOTH_CLASSIC_H

#include <stddef.h>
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
int os_classic_ended(void);
void os_classic_failed(void);
/* The owner's state, for a fault record. */
unsigned os_classic_stage(void);
/* Zeroed memory of the Classic host, taken at the first controller start and used again by every later one. */
enum os_classic_memory { OS_CLASSIC_LINKS, OS_CLASSIC_L2CAP_LINKS, OS_CLASSIC_CHANNELS, OS_CLASSIC_SESSIONS,
    OS_CLASSIC_CONNECTIONS, OS_CLASSIC_KEYS, OS_CLASSIC_SPP_RECEIVE, OS_CLASSIC_SPP_TRANSMIT, OS_CLASSIC_L2CAP_TRANSMIT,
    OS_CLASSIC_SERVER, OS_CLASSIC_HFP, OS_CLASSIC_HFP_LINKS, OS_CLASSIC_HFP_HELD, OS_CLASSIC_AUDIO_SESSIONS,
    OS_CLASSIC_AUDIO_SOURCE, OS_CLASSIC_AUDIO_SINK, OS_CLASSIC_AUDIO_CONTROL, OS_CLASSIC_MEMORY_COUNT };
void *os_classic_memory(enum os_classic_memory, size_t bytes);
uint32_t os_classic_fault_detail(void);
/* The encryption events the security owner has seen (struct ss_bluetooth_status). */
void os_classic_encryption_counts(uint16_t *changes, uint16_t *refreshes);
uint32_t os_classic_fault_site(void);
uint64_t os_classic_progress(void);
uint64_t os_classic_deadline(uint64_t until);
void os_classic_notify(void);
void os_classic_set_tx_mtu(size_t mtu);

#endif
