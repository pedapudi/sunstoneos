/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_HID_HOST_H
#define SUNSTONE_BT_HID_HOST_H

#include "bt_sdp.h"

#define BT_HID_SERVICE 0x1124u
#define BT_HID_CONTROL_PSM 0x0011u
#define BT_HID_INTERRUPT_PSM 0x0013u

enum bt_hid_host_state {
    BT_HID_HOST_OFF, BT_HID_HOST_LISTENING, BT_HID_HOST_OPENING, BT_HID_HOST_OPEN,
    BT_HID_HOST_CLOSING, BT_HID_HOST_CLOSED, BT_HID_HOST_FAULT
};

enum bt_hid_host_event {
    BT_HID_HOST_CONNECTED, BT_HID_HOST_REPORT, BT_HID_HOST_UNPLUG,
    BT_HID_HOST_DISCONNECTED
};

struct bt_hid_host {
    struct bt_l2cap *l2cap;
    uint64_t acl, control, interrupt, deadline, output;
    int (*publish)(void *, enum bt_hid_host_event, const uint8_t *, size_t);
    void *context;
    enum bt_hid_host_state state;
    unsigned incoming, unplugged, output_failed, output_mtu;
};

/* The report descriptor view remains borrowed until the SDP client is released.
 * The record must advertise the assigned HID control and interrupt PSMs. */
int bt_hid_host_descriptor(const struct bt_sdp *, unsigned record,
                           const uint8_t **descriptor, size_t *bytes);

/* Bind the device-initiated channel listener before starting SDP. The
 * caller must check current ACL security before admitting a request. */
int bt_hid_host_listen(struct bt_hid_host *, struct bt_l2cap *, uint64_t link,
                       uint64_t deadline,
                       int (*publish)(void *, enum bt_hid_host_event, const uint8_t *, size_t),
                       void *context);
int bt_hid_host_admit(const struct bt_hid_host *, uint64_t link, uint16_t psm);

/* Call on the sole Classic owner task after authenticating the exact ACL and
 * validating its HID SDP record. The L2CAP admission callback enforces current
 * link security. The profile callback receives report-protocol bytes, including
 * a report ID when defined by the descriptor. Return 0 from the callback to
 * leave the received item pending, 1 to consume it, or -1 to fail the profile.
 * A reply must not call into an owner worker. */
int bt_hid_host_begin(struct bt_hid_host *, const struct bt_sdp *, unsigned record,
                      uint64_t deadline,
                      int (*publish)(void *, enum bt_hid_host_event, const uint8_t *, size_t),
                      void *context);

/* Run after the existing owner has stepped L2CAP. A return of 1 means progress,
 * 0 means blocked, and -1 means fault with all uncertain backing retained. */
int bt_hid_host_pump(struct bt_hid_host *);
int bt_hid_host_close(struct bt_hid_host *, uint64_t deadline);

/* Sends one report-protocol output report on the interrupt channel. The
 * caller supplies staging for the HIDP header plus report and keeps the
 * report immutable for this call. The lower layer copies on admission. */
int bt_hid_host_output(struct bt_hid_host *, const uint8_t *report, size_t length,
                       uint8_t *staging, size_t capacity, uint64_t deadline);

#endif
