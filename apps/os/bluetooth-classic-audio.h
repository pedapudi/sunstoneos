/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_BLUETOOTH_CLASSIC_AUDIO_H
#define SUNSTONE_OS_BLUETOOTH_CLASSIC_AUDIO_H

#include "sunstone_classic.h"

struct bt_l2cap;

/* Single radio owner. Initialize before starting L2CAP. The authorization
 * callback must check the live ACL's security and avoid protocol dispatch. */
void os_classic_audio_ended(void);
int os_classic_audio_init(struct bt_l2cap *,
                          int (*publish)(enum ss_classic_event_type, unsigned status,
                                         unsigned restored, const void *, size_t),
                          int (*authorize)(void *, uint64_t, uint16_t, unsigned), void *context);
int os_classic_audio_endpoint_valid(unsigned profile, const uint8_t endpoint[4]);
int os_classic_audio_begin(unsigned profile, uint64_t link, const uint8_t endpoint[4], uint64_t deadline);
int os_classic_audio_admit(uint64_t link, uint16_t psm, unsigned incoming);
/* Called after L2CAP. 1 means connected and announced, 0 means waiting,
 * and -1 is an error. A peer close is observable through disconnected. */
int os_classic_audio_pump(void);
int os_classic_audio_disconnected(void);
uint64_t os_classic_audio_progress(void);
int os_classic_audio_close(uint64_t deadline);
uint64_t os_classic_audio_deadline(uint64_t until);
/* The source receives a writable packet with the RTP headroom. AVRCP
 * receives [operation, released]. The adapter publishes TRANSMITTED after
 * retirement or a peer response. The caller may reuse its input on 1. */
int os_classic_audio_send(uint8_t *packet, size_t bytes, uint64_t deadline);

#endif
