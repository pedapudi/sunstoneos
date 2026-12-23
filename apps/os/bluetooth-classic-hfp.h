/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_OS_BLUETOOTH_CLASSIC_HFP_H
#define SUNSTONE_OS_BLUETOOTH_CLASSIC_HFP_H

#include "sunstone_classic.h"

#define BT_HFP_HANDS_FREE_SERVICE 0x111eu
#define BT_HFP_AG_SERVICE 0x111fu
/* The gateway's RFCOMM server channel, which its SDP record names; the
 * Hands-Free unit learns it there (HFP 1.9 section 6.3), so any of 1..30 serves. */
#define OS_CLASSIC_HFP_CHANNEL 1u

struct bt_acl;
struct bt_rfcomm;
struct bt_rfcomm_registry;
struct bt_sdp;
struct bt_security;

void os_classic_hfp_ended(void);
int os_classic_hfp_init(struct bt_acl *, struct bt_security *,
                        int (*publish)(enum ss_classic_event_type, unsigned, unsigned,
                                       const void *, size_t));
/* Other results follow bt_rfcomm_begin. */
enum { BT_HFP_NO_ENDPOINT = 2 };
int os_classic_hfp_open(struct bt_rfcomm *, struct bt_rfcomm_registry *,
                       const struct bt_sdp *, uint8_t channel, unsigned features, uint64_t deadline);
/* Listen for the Hands-Free unit's RFCOMM connection on an incoming link,
 * from its connection on; the channel is admitted once the link is secured.
 * Results as bt_rfcomm_listen. */
int os_classic_hfp_listen(struct bt_rfcomm *, struct bt_rfcomm_registry *, uint64_t link,
                          unsigned features, uint64_t deadline);
/* End this connection's audio and service level connection and release them,
 * keeping the audio worker: 1 ended, 0 pending, -1 fault. After the ACL link
 * has ended, recover retires its audio slot and resets the worker for the
 * peer's next connection, with the same results. */
/* The gateway's supported features in AT+BRSF terms for these ss_classic_peer
 * hfp_features, which the SDP record advertises (HFP 1.9 section 6.3). */
unsigned os_classic_hfp_brsf(unsigned features);
int os_classic_hfp_end(struct bt_rfcomm *, uint64_t deadline);
int os_classic_hfp_recover(void);
/* The application's voice recognition request (ss_classic_send): 1 queued, -1
 * when the connection did not ask for voice recognition. */
int os_classic_hfp_voice(unsigned on);
int os_classic_hfp_service(void);
/* For a failure word: the SCO error (bits 0-3), the phase its first link had
 * (bits 4-8), the state of the audio connection's ACL (bits 9-13), whether a
 * binding failure was an interrupt waiting past its bound (bit 14) and the
 * IDENTITY check (enum bt_sco_identity_site, bits 16-18). */
unsigned os_classic_hfp_sco_fault(void);
/* A nonzero audio_end reports why continuous capture ended. */
int os_classic_hfp_pump(struct bt_rfcomm *, unsigned *audio_end);
/* This connection can only end; the gateway serves the headset's next one. */
int os_classic_hfp_broken(const struct bt_rfcomm *);
int os_classic_hfp_close(struct bt_rfcomm *, uint64_t deadline);
uint64_t os_classic_hfp_progress(void);

#endif
