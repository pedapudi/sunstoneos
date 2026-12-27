/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_HOGP_H
#define SUNSTONE_HOGP_H

#include "sunstone_ble.h"
#ifdef __cplusplus
extern "C" {
#endif

enum ss_hogp_event_type {
    SS_HOGP_NONE,
    SS_HOGP_MAP,
    SS_HOGP_READY,
    SS_HOGP_INPUT,
    SS_HOGP_ERROR,
    SS_HOGP_DISCONNECTED,
};

/* ERROR carries the ATT completion status or one of these client errors. */
enum ss_hogp_status {
    SS_HOGP_MALFORMED = SS_BLE_GATT_MALFORMED,
    SS_HOGP_NO_SERVICE,
    SS_HOGP_NO_SPACE,
    SS_HOGP_NO_INPUT,
    SS_HOGP_REQUEST_FAILED,
};

struct ss_hogp_event {
    uint16_t status;
    uint16_t service;       /* MAP and INPUT identify the primary service by its handle. */
    uint8_t report_id;      /* INPUT identifies the report within that service's Report Map. */
    uint16_t length;
    const uint8_t *data;     /* MAP and INPUT borrow the supplied BLE event's bytes. */
    uint32_t dropped;       /* INPUT carries link notifications/commands dropped since the previous INPUT. */
};

/* Supply one entry per HID service and one per Report characteristic with the Notify property.
 * The client owns these arrays until DISCONNECTED. Their contents are private to the client. */
struct ss_hogp_service { uint16_t start, end; };
struct ss_hogp_report {
    uint16_t service, handle, end, ccc, reference;
    uint8_t id, type, subscribed;
};
struct ss_hogp {
    struct ss_hogp_service *services;
    struct ss_hogp_report *reports;
    size_t service_capacity, service_count, service_index;
    size_t report_capacity, report_count, report_index, input_count;
    uint32_t dropped;
    unsigned link;
    uint16_t map_handle, last_handle, status;
    uint8_t phase, value_seen;
};

/* Start on an encrypted connection with a zero-initialized client. Returns 1 posted, 0 busy,
 * or -1 invalid. The client owns GATT client requests on this link until READY or ERROR.
 * Call ss_hogp_event for every BLE event on this link, including DISCONNECTED. A new connection
 * can reuse the client after DISCONNECTED. Discovery and subscription repeat on each connection.
 * This client receives Report Protocol input from HID services. The application interprets
 * reports using MAP and their Report IDs. */
int ss_hogp_start(struct ss_hogp *client, unsigned link,
                  struct ss_hogp_service *services, size_t service_capacity,
                  struct ss_hogp_report *reports, size_t report_capacity);

/* MAP supplies the Report Map. INPUT supplies notification bytes without a prefixed Report ID
 * and may arrive before READY. READY confirms all input subscriptions. ERROR ends setup, and
 * DISCONNECTED releases the client's state. out is set when the return value is not NONE. */
enum ss_hogp_event_type ss_hogp_event(struct ss_hogp *client, const struct ss_ble_event *event,
                                     struct ss_hogp_event *out);

#ifdef __cplusplus
}
#endif
#endif
