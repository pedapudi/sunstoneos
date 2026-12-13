/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_BLUETOOTH_CLASSIC_HFP_H
#define SUNSTONE_OS_BLUETOOTH_CLASSIC_HFP_H

#include "sunstone_classic.h"

#define BT_HFP_HANDS_FREE_SERVICE 0x111eu

struct bt_acl;
struct bt_rfcomm;
struct bt_rfcomm_registry;
struct bt_sdp;
struct bt_security;

int os_classic_hfp_init(struct bt_acl *, struct bt_security *,
                        int (*publish)(enum ss_classic_event_type, unsigned, unsigned,
                                       const void *, size_t));
/* Other results follow bt_rfcomm_begin. */
enum { BT_HFP_NO_ENDPOINT = 2 };
int os_classic_hfp_open(struct bt_rfcomm *, struct bt_rfcomm_registry *,
                       const struct bt_sdp *, uint8_t channel, unsigned features, uint64_t deadline);
/* The application's voice recognition request (ss_classic_send): 1 queued, -1
 * when the connection did not ask for voice recognition. */
int os_classic_hfp_voice(unsigned on);
int os_classic_hfp_service(void);
int os_classic_hfp_pump(struct bt_rfcomm *);
int os_classic_hfp_close(struct bt_rfcomm *, uint64_t deadline);
uint64_t os_classic_hfp_progress(void);
uint64_t os_classic_hfp_deadline(uint64_t until);

#endif
