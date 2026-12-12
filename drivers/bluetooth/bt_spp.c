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

static uint16_t receive_mtu(const struct bt_l2cap *l2cap, uint16_t n1)
{
    enum { HCI_ACL_HEADER = 4, L2CAP_BASIC_HEADER = 4 };
    const size_t framing = SS_CLASSIC_RFCOMM_UIH_OVERHEAD - (n1 < 128);
    const size_t requested = n1 + framing;
    if (!l2cap || !l2cap->acl || !l2cap->acl->hci || requested <= l2cap->local_mtu)
        return 0;
    const struct bt_h4 *h4 = &l2cap->acl->hci->transport;
    if (!h4->records || !h4->count) return 0;

    /* Only raise the channel MTU when a single HCI ACL can carry the
     * larger PDU. The controller reports its TX capacity; every actual
     * H4 receive record must independently fit the same geometry. */
    size_t acl_bytes = l2cap->acl->mtu;
    for (unsigned i = 0; i < h4->count; ++i) {
        const size_t bytes = h4->records[i].storage.capacity;
        if (bytes <= HCI_ACL_HEADER) return 0;
        if (acl_bytes > bytes - HCI_ACL_HEADER) acl_bytes = bytes - HCI_ACL_HEADER;
    }
    if (acl_bytes <= L2CAP_BASIC_HEADER) return 0;
    size_t maximum = acl_bytes - L2CAP_BASIC_HEADER;
    if (maximum > BT_L2CAP_MTU) maximum = BT_L2CAP_MTU;
    if (maximum > requested) maximum = requested;
    return maximum > l2cap->local_mtu ? (uint16_t)maximum : 0;
}

int bt_spp_begin(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry,
                 const struct bt_sdp *discovery, uint16_t mtu,
                 struct bt_rfcomm_rx_slot *receive, unsigned receive_count,
                 struct bt_rfcomm_buffer *transmit, unsigned transmit_count, uint64_t deadline)
{
    if (!registry || !registry->l2cap || !registry->l2cap->acl || !discovery ||
        discovery->status != BT_SDP_COMPLETE || discovery->service_uuid != BT_SPP_SERVICE)
        return -1;
    if ((transmit != NULL) != (transmit_count != 0))
        return -1;
    const unsigned acl_slots = registry->l2cap->acl->capacity;
    unsigned tx_window = transmit_count;
    if (transmit && acl_slots && tx_window > acl_slots)
        tx_window = acl_slots;
    const uint16_t l2cap_mtu = receive_mtu(registry->l2cap, mtu);
    for (unsigned i = 0; i < discovery->records; ++i) {
        const struct bt_sdp_record *record = bt_sdp_record(discovery, i);
        if (!record || !record->matches_class) continue;
        for (unsigned j = 0; j < record->endpoints; ++j) {
            const struct bt_sdp_endpoint *endpoint = &record->endpoint[j];
            if ((!endpoint->l2cap_psm || endpoint->l2cap_psm == 3) &&
                endpoint->rfcomm_channel && endpoint->rfcomm_channel <= 30)
                return bt_rfcomm_begin_with_buffers(serial, registry, discovery, i, j, mtu,
                                                    l2cap_mtu, receive, receive_count,
                                                    transmit, tx_window, deadline);
        }
    }
    return -1;
}
