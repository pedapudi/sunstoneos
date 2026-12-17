/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_CLASSIC_INQUIRY_H
#define SUNSTONE_BT_CLASSIC_INQUIRY_H
#include "bt_acl.h"

enum bt_classic_inquiry_state {
    BT_CLASSIC_INQUIRY_OFF, BT_CLASSIC_INQUIRY_MODE, BT_CLASSIC_INQUIRY_START,
    BT_CLASSIC_INQUIRY_ACTIVE, BT_CLASSIC_INQUIRY_CANCEL, BT_CLASSIC_INQUIRY_DONE,
    BT_CLASSIC_INQUIRY_FAILED,
};

struct bt_classic_inquiry {
    struct bt_hci *hci;
    struct bt_acl_peer peer;
    uint16_t reports, uuid_reports;
    uint8_t uuid[16], periods, matched;
    int8_t rssi;                            /* of the matched peer, dBm */
    enum bt_classic_inquiry_state state;
    uint64_t deadline, tag;
    unsigned stopping, completed, cancel_refused;
};

/* Starts a single General Inquiry. The supplied UUID must occur in a
 * list of services in the EIR; 16- and 32-bit entries count as their 128-bit form. Of several matching devices the one
 * with the strongest signal is the peer. Reports are consumed without retaining names.
 * periods is the caller's inquiry duration in 1.28 s controller units. */
int bt_classic_inquiry_init(struct bt_classic_inquiry *, struct bt_hci *,
                            const uint8_t uuid[16], unsigned periods, uint64_t deadline);
int bt_classic_inquiry_record(struct bt_classic_inquiry *, const struct bt_h4_record *);
int bt_classic_inquiry_pump(struct bt_classic_inquiry *);
void bt_classic_inquiry_stop(struct bt_classic_inquiry *);

#endif
