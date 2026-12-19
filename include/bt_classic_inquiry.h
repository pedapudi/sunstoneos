/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_CLASSIC_INQUIRY_H
#define SUNSTONE_BT_CLASSIC_INQUIRY_H
#include "bt_acl.h"

#define BT_CLASSIC_INQUIRY_DEVICES 24u
#define BT_CLASSIC_INQUIRY_NAME_MAX 248u

enum bt_classic_inquiry_flags {
    BT_CLASSIC_INQUIRY_UUID = 1u,
    BT_CLASSIC_INQUIRY_RSSI = 2u,
    BT_CLASSIC_INQUIRY_NAME = 4u,
    BT_CLASSIC_INQUIRY_SHORT_NAME = 8u,
};

enum bt_classic_inquiry_filter {
    BT_CLASSIC_INQUIRY_FILTER_UUID = 1u,
    BT_CLASSIC_INQUIRY_FILTER_CLASS = 2u,
    BT_CLASSIC_INQUIRY_FILTER_ALL = 4u,
};

struct bt_classic_inquiry_config {
    unsigned periods;
    uint8_t filter;
    uint8_t resolve_names;
    uint8_t uuid[16];
    uint32_t class_mask;
    uint32_t class_value;
};

struct bt_classic_inquiry_device {
    struct bt_acl_peer peer;
    uint8_t class_of_device[3];
    int8_t rssi;
    uint8_t flags;
    uint8_t name_length;
    uint8_t rnr_state; /* 0: none/done, 1: pending, 2: active */
    uint8_t dirty;     /* 1: waiting to be published */
    uint8_t name[BT_CLASSIC_INQUIRY_NAME_MAX];
};

enum bt_classic_inquiry_state {
    BT_CLASSIC_INQUIRY_OFF, BT_CLASSIC_INQUIRY_MODE, BT_CLASSIC_INQUIRY_START,
    BT_CLASSIC_INQUIRY_ACTIVE, BT_CLASSIC_INQUIRY_CANCEL,
    BT_CLASSIC_INQUIRY_RNR_START, BT_CLASSIC_INQUIRY_RNR_WAIT, BT_CLASSIC_INQUIRY_RNR_CANCEL,
    BT_CLASSIC_INQUIRY_DONE, BT_CLASSIC_INQUIRY_FAILED,
};

struct bt_classic_inquiry {
    struct bt_hci *hci;
    struct bt_classic_inquiry_device devices[BT_CLASSIC_INQUIRY_DEVICES];
    uint16_t reports, uuid_reports;
    uint8_t uuid[16], has_uuid, filter, resolve_names, periods;
    uint32_t class_mask, class_value;
    uint8_t count, rnr_index, rnr_tried;
    enum bt_classic_inquiry_state state;
    uint64_t deadline, tag;
    unsigned stopping, completed, cancel_refused, rnr_completed;
};

/* Starts a General Inquiry in Extended Inquiry Result mode, filtering responders
 * by service UUID (16-, 32- or 128-bit in EIR) and/or Class of Device, deduplicating
 * by address unless a report brings a new name, UUID match or stronger signal, and
 * optionally querying Remote Name Request (0x0419) after inquiry ends for matches
 * without a complete EIR name. */
int bt_classic_inquiry_init(struct bt_classic_inquiry *, struct bt_hci *,
                            const struct bt_classic_inquiry_config *, uint64_t deadline);
int bt_classic_inquiry_record(struct bt_classic_inquiry *, const struct bt_h4_record *);
int bt_classic_inquiry_pump(struct bt_classic_inquiry *);
void bt_classic_inquiry_stop(struct bt_classic_inquiry *);
/* Next unpublished device update, or NULL; acknowledge after queuing to the app. */
const struct bt_classic_inquiry_device *bt_classic_inquiry_next(const struct bt_classic_inquiry *);
int bt_classic_inquiry_ack(struct bt_classic_inquiry *, const struct bt_classic_inquiry_device *);

#endif
