/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_AVRCP_H
#define SUNSTONE_BT_AVRCP_H

#include "bt_l2cap.h"

#define BT_AVRCP_PSM 0x17u
/* AVRCP panel operations without additional operands. */
enum bt_avrcp_operation {
    BT_AVRCP_VOLUME_UP = 0x41, BT_AVRCP_VOLUME_DOWN, BT_AVRCP_MUTE,
    BT_AVRCP_PLAY, BT_AVRCP_STOP, BT_AVRCP_PAUSE,
    BT_AVRCP_REWIND = 0x48, BT_AVRCP_FAST_FORWARD, BT_AVRCP_EJECT,
    BT_AVRCP_NEXT, BT_AVRCP_PREVIOUS,
};

enum bt_avrcp_status {
    BT_AVRCP_ACCEPTED = 0x09, BT_AVRCP_REJECTED = 0x0a,
    BT_AVRCP_NOT_IMPLEMENTED = 0x08, BT_AVRCP_DISCONNECTED = 0x10,
    BT_AVRCP_TIMED_OUT,
};

struct bt_avrcp {
    struct bt_l2cap *lower;
    int (*authorize)(void *, uint64_t link, uint16_t psm, unsigned incoming);
    int (*operate)(void *, enum bt_avrcp_operation, unsigned released);
    void (*completed)(void *, enum bt_avrcp_operation, unsigned released, enum bt_avrcp_status);
    void *context;
    uint64_t response_us;
    /* The Classic audio owner clears the channel state below after retirement. */
    uint64_t channel, link, request_by, reply_by, close_by, tx_serial;
    /* Longest supported AV/C reply is the six-byte header plus five operands. */
    uint8_t reply[11], reply_length, next_label, operand;
    uint8_t incoming, closing, faulted, lower_checked;
};

/* One serialized owner per L2CAP worker. Initialize before starting L2CAP.
 * operate returns 1 to accept, 0 for unsupported and -1 to reject. Callbacks
 * run in owner context and must not reenter the worker. Unhandled command
 * types get NOT IMPLEMENTED. An accepted controller command reports its
 * peer result in completed; closing an unresolved request reports failure. */
int bt_avrcp_init(struct bt_avrcp *, struct bt_l2cap *, uint64_t response_us,
                 int (*authorize)(void *, uint64_t, uint16_t, unsigned),
                 int (*operate)(void *, enum bt_avrcp_operation, unsigned),
                 void (*completed)(void *, enum bt_avrcp_operation, unsigned, enum bt_avrcp_status),
                 void *context);
int bt_avrcp_admit(void *, uint64_t link, uint16_t psm, unsigned incoming);
int bt_avrcp_open(struct bt_avrcp *, uint64_t link, uint64_t deadline);
/* On an open secure channel, 1 submits, 0 means busy, -1 rejects. */
int bt_avrcp_send(struct bt_avrcp *, enum bt_avrcp_operation, unsigned released, uint64_t deadline);
/* Pump after the owner has advanced L2CAP, never advances lower ownership.
 * 1 active, 0 locally closed, -1 fault; fault leaves lower leases in place. */
int bt_avrcp_pump(struct bt_avrcp *);
int bt_avrcp_close(struct bt_avrcp *, uint64_t deadline);
uint64_t bt_avrcp_deadline(const struct bt_avrcp *, uint64_t current);

#endif
