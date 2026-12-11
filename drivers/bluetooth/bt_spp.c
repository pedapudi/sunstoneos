/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Copyright (C) 2006-2012 Broadcom Corporation
 * Copyright (c) 2015-2025 Espressif Systems (Shanghai) CO LTD
 *
 * Serial service UUID and SDP RFCOMM endpoint selection adapted from ESP-IDF
 * v5.5.1 Bluedroid esp_spp_api.c and bta/jv/bta_jv_act.c. SDP and DLC control
 * stay with the SunstoneOS workers.
 */
#include "bt_spp.h"

int bt_spp_begin(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry,
                 const struct bt_sdp *discovery, uint16_t mtu, uint64_t deadline)
{
    if (!discovery || discovery->status != BT_SDP_COMPLETE ||
        discovery->service_uuid != BT_SPP_SERVICE)
        return -1;
    for (unsigned i = 0; i < discovery->records; ++i) {
        const struct bt_sdp_record *record = bt_sdp_record(discovery, i);
        if (!record || !record->matches_class) continue;
        for (unsigned j = 0; j < record->endpoints; ++j) {
            const struct bt_sdp_endpoint *endpoint = &record->endpoint[j];
            if ((!endpoint->l2cap_psm || endpoint->l2cap_psm == 3) &&
                endpoint->rfcomm_channel && endpoint->rfcomm_channel <= 30)
                return bt_rfcomm_begin(serial, registry, discovery, i, j, mtu, deadline);
        }
    }
    return -1;
}
