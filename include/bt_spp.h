/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_SPP_H
#define SUNSTONE_BT_SPP_H
#include "bt_rfcomm.h"

#define BT_SPP_SERVICE 0x1101u

/* Create a client DLC from the completed Serial Port Profile SDP query. A
 * valid serial record supplies PSM 3 (or its implied default) and an RFCOMM
 * server channel from 1 to 30. Open and wire retirement use bt_rfcomm_pump.
 * The registry authorizes the exact authenticated ACL and server channel.
 * Receive storage backs the advertised credits and transmit storage backs the
 * outbound window (capped by the controller's reported ACL buffer count) until
 * the DLC is released. Return 1 accepted, 0 busy, -1 invalid service or
 * refused, -2 exhausted. */
int bt_spp_begin(struct bt_rfcomm *, struct bt_rfcomm_registry *, const struct bt_sdp *,
                 uint16_t mtu, struct bt_rfcomm_rx_slot *, unsigned receive_count,
                 struct bt_rfcomm_buffer *, unsigned transmit_count,
                 uint64_t deadline);

#endif
