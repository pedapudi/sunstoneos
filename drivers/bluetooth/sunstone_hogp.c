/*
 * SPDX-FileCopyrightText: 2017-2024 Espressif Systems (Shanghai) CO LTD
 * SPDX-License-Identifier: Apache-2.0
 * Adapted from ESP-IDF v5.5.1 components/esp_hid/src/nimble_hidh.c.
 * The application BLE event queue replaces the NimBLE callbacks and semaphores.
 */
#include "sunstone_hogp.h"

#define HID_SERVICE 0x1812u
#define HID_REPORT_MAP 0x2a4bu
#define HID_REPORT 0x2a4du
#define CLIENT_CONFIG 0x2902u
#define REPORT_REFERENCE 0x2908u
#define REPORT_INPUT 1u
#define REPORT_FEATURE 3u

enum phase {
    IDLE, SERVICES, CHARACTERISTICS, MAP, DESCRIPTORS, REFERENCE, SUBSCRIBE, READY, FAILED,
};

static int uuid_is(const struct ss_ble_event *event, uint16_t uuid)
{
    return event->uuid_length == 2 && event->uuid[0] == (uint8_t)uuid && event->uuid[1] == (uuid >> 8);
}

int ss_hogp_start(struct ss_hogp *client, unsigned link,
                  struct ss_hogp_service *services, size_t service_capacity,
                  struct ss_hogp_report *reports, size_t report_capacity)
{
    if (!client || client->phase != IDLE || link >= UINT8_MAX ||
        !services || !service_capacity || !reports || !report_capacity) return -1;
    const struct ss_ble_gatt_op discover = {
        .kind = SS_BLE_DISCOVER_SERVICES, .uuid_length = 2, .start = 1, .end = UINT16_MAX,
        .uuid = {(uint8_t)HID_SERVICE, HID_SERVICE >> 8},
    };
    const int result = ss_ble_gatt(link, &discover);
    if (result == 1) {
        *client = (struct ss_hogp){
            .link = link, .phase = SERVICES,
            .services = services, .service_capacity = service_capacity,
            .reports = reports, .report_capacity = report_capacity,
        };
    }
    return result;
}

static enum ss_hogp_event_type fail(struct ss_hogp *client, struct ss_hogp_event *out, uint16_t status)
{
    client->phase = FAILED;
    out->status = status;
    return SS_HOGP_ERROR;
}

/* The current operation has ended. This client owns the link's requests during setup. */
static enum ss_hogp_event_type post(struct ss_hogp *client, struct ss_hogp_event *out, enum phase phase,
                                    const struct ss_ble_gatt_op *op)
{
    if (ss_ble_gatt(client->link, op) != 1) return fail(client, out, SS_HOGP_REQUEST_FAILED);
    client->phase = (uint8_t)phase;
    client->last_handle = 0;
    client->value_seen = 0;
    return SS_HOGP_NONE;
}

static enum ss_hogp_event_type discover_characteristics(struct ss_hogp *client, struct ss_hogp_event *out)
{
    const struct ss_hogp_service *service = &client->services[client->service_index];
    client->map_handle = 0;
    const struct ss_ble_gatt_op op = {
        .kind = SS_BLE_DISCOVER_CHARACTERISTICS, .start = (uint16_t)(service->start + 1), .end = service->end,
    };
    return post(client, out, CHARACTERISTICS, &op);
}

static void save_service(struct ss_hogp *client, const struct ss_ble_event *event)
{
    if (!uuid_is(event, HID_SERVICE) || event->handle <= client->last_handle || event->end_handle <= event->handle) {
        client->status = SS_HOGP_MALFORMED;
        return;
    }
    if (client->service_count == client->service_capacity) {
        client->status = SS_HOGP_NO_SPACE;
        return;
    }
    client->services[client->service_count++] = (struct ss_hogp_service){event->handle, event->end_handle};
    client->last_handle = event->end_handle;
}

static void end_report(struct ss_hogp *client, uint16_t end)
{
    if (client->report_count == client->report_index) return;
    struct ss_hogp_report *previous = &client->reports[client->report_count - 1];
    if (!previous->end) previous->end = end;
}

static void save_characteristic(struct ss_hogp *client, const struct ss_ble_event *event)
{
    const struct ss_hogp_service *service = &client->services[client->service_index];
    if (event->handle <= service->start || event->handle <= client->last_handle ||
        event->value_handle <= event->handle || event->value_handle > service->end) {
        client->status = SS_HOGP_MALFORMED;
        return;
    }
    end_report(client, (uint16_t)(event->handle - 1));
    client->last_handle = event->value_handle;
    if (uuid_is(event, HID_REPORT_MAP)) {
        if (client->map_handle || !(event->properties & SS_BLE_PROP_READ)) client->status = SS_HOGP_MALFORMED;
        else client->map_handle = event->value_handle;
    } else if (uuid_is(event, HID_REPORT) && (event->properties & SS_BLE_PROP_NOTIFY)) {
        if (client->report_count == client->report_capacity) client->status = SS_HOGP_NO_SPACE;
        else {
            client->reports[client->report_count++] = (struct ss_hogp_report){
                .service = service->start, .handle = event->value_handle,
            };
        }
    }
}

/* The ESP-IDF client resolves the CCC and Report Reference within this characteristic's range. */
static void save_descriptor(struct ss_hogp *client, const struct ss_ble_event *event)
{
    struct ss_hogp_report *report = &client->reports[client->report_index];
    if (event->handle <= report->handle || event->handle <= client->last_handle || event->handle > report->end) {
        client->status = SS_HOGP_MALFORMED;
        return;
    }
    client->last_handle = event->handle;
    if (uuid_is(event, CLIENT_CONFIG)) {
        if (report->ccc) client->status = SS_HOGP_MALFORMED;
        else report->ccc = event->handle;
    } else if (uuid_is(event, REPORT_REFERENCE)) {
        if (report->reference) client->status = SS_HOGP_MALFORMED;
        else report->reference = event->handle;
    }
}

static void save_reference(struct ss_hogp *client, const struct ss_ble_event *event)
{
    struct ss_hogp_report *report = &client->reports[client->report_index];
    if (client->value_seen || event->handle != report->reference || event->length != 2 ||
        event->data[1] < REPORT_INPUT || event->data[1] > REPORT_FEATURE) {
        client->status = SS_HOGP_MALFORMED;
        return;
    }
    report->id = event->data[0];
    report->type = event->data[1];
    client->value_seen = 1;
}

static enum ss_hogp_event_type next_report(struct ss_hogp *client, struct ss_hogp_event *out)
{
    if (client->report_index < client->report_count) {
        const struct ss_hogp_report *report = &client->reports[client->report_index];
        if (report->handle >= report->end) return fail(client, out, SS_HOGP_MALFORMED);
        const struct ss_ble_gatt_op op = {
            .kind = SS_BLE_DISCOVER_DESCRIPTORS, .start = (uint16_t)(report->handle + 1), .end = report->end,
        };
        return post(client, out, DESCRIPTORS, &op);
    }
    if (++client->service_index < client->service_count) return discover_characteristics(client, out);
    if (!client->input_count) return fail(client, out, SS_HOGP_NO_INPUT);
    client->phase = READY;
    return SS_HOGP_READY;
}

static enum ss_hogp_event_type subscribe(struct ss_hogp *client, struct ss_hogp_event *out)
{
    struct ss_hogp_report *report = &client->reports[client->report_index];
    if (!client->value_seen) return fail(client, out, SS_HOGP_MALFORMED);
    if (report->type != REPORT_INPUT) {
        ++client->report_index;
        return next_report(client, out);
    }
    if (!report->ccc) return fail(client, out, SS_HOGP_MALFORMED);
    for (size_t i = client->report_index; i;) {
        const struct ss_hogp_report *previous = &client->reports[--i];
        if (previous->service != report->service) break;
        if (previous->subscribed && previous->id == report->id) return fail(client, out, SS_HOGP_MALFORMED);
    }
    const uint8_t ccc_data[] = {1, 0};
    const struct ss_ble_gatt_op op = {
        .kind = SS_BLE_WRITE, .handle = report->ccc, .length = sizeof(ccc_data), .data = ccc_data,
    };
    /* A peer can notify as soon as it handles the write. */
    const enum ss_hogp_event_type result = post(client, out, SUBSCRIBE, &op);
    if (result == SS_HOGP_NONE) report->subscribed = 1;
    return result;
}

static enum ss_hogp_event_type advance(struct ss_hogp *client, struct ss_hogp_event *out)
{
    switch (client->phase) {
    case SERVICES:
        if (!client->service_count) return fail(client, out, SS_HOGP_NO_SERVICE);
        return discover_characteristics(client, out);
    case CHARACTERISTICS:
        end_report(client, client->services[client->service_index].end);
        if (!client->map_handle) return fail(client, out, SS_HOGP_MALFORMED);
        return post(client, out, MAP, &(struct ss_ble_gatt_op){.kind = SS_BLE_READ, .handle = client->map_handle});
    case MAP:
        if (!client->value_seen) return fail(client, out, SS_HOGP_MALFORMED);
        return next_report(client, out);
    case DESCRIPTORS: {
        const uint16_t reference = client->reports[client->report_index].reference;
        if (!reference) return fail(client, out, SS_HOGP_MALFORMED);
        return post(client, out, REFERENCE, &(struct ss_ble_gatt_op){.kind = SS_BLE_READ, .handle = reference});
    }
    case REFERENCE:
        return subscribe(client, out);
    case SUBSCRIBE:
        ++client->input_count;
        ++client->report_index;
        return next_report(client, out);
    default:
        return SS_HOGP_NONE;
    }
}

static enum ss_hogp_event_type notify(struct ss_hogp *client, const struct ss_ble_event *event,
                                      struct ss_hogp_event *out)
{
    /* A drop can be attached to a non-HID notification. Keep the count for the next input. */
    if (event->dropped > UINT32_MAX - client->dropped) client->dropped = UINT32_MAX;
    else client->dropped += event->dropped;
    /* Like the ESP-IDF input callback, resolve the incoming value handle to a report and its map.
     * Report handles are in discovery order, including across HID services. */
    size_t first = 0, end = client->report_count;
    while (first < end) {
        const size_t middle = first + (end - first) / 2;
        const struct ss_hogp_report *report = &client->reports[middle];
        if (event->handle < report->handle) end = middle;
        else if (event->handle > report->handle) first = middle + 1;
        else {
            if (!report->subscribed) return SS_HOGP_NONE;
            *out = (struct ss_hogp_event){
                .service = report->service, .report_id = report->id, .length = event->length,
                .data = event->data, .dropped = client->dropped,
            };
            client->dropped = 0;
            return SS_HOGP_INPUT;
        }
    }
    return SS_HOGP_NONE;
}

enum ss_hogp_event_type ss_hogp_event(struct ss_hogp *client, const struct ss_ble_event *event,
                                     struct ss_hogp_event *out)
{
    if (!client || !event || !out || client->phase == IDLE || event->link != client->link) return SS_HOGP_NONE;
    *out = (struct ss_hogp_event){0};
    if (event->type == SS_BLE_EVENT_DISCONNECTED) {
        client->phase = IDLE;
        out->status = event->status;
        return SS_HOGP_DISCONNECTED;
    }
    if (client->phase == FAILED) return SS_HOGP_NONE;
    if (event->type == SS_BLE_EVENT_NOTIFICATION)
        return event->security >= SS_BLE_ENCRYPTED ? notify(client, event, out) : SS_HOGP_NONE;
    if (client->phase == READY) return SS_HOGP_NONE;
    if (event->type == SS_BLE_EVENT_GATT_DONE) {
        if (client->status || event->status) return fail(client, out, client->status ? client->status : event->status);
        return advance(client, out);
    }
    if (client->status) return SS_HOGP_NONE;
    if (client->phase == SERVICES && event->type == SS_BLE_EVENT_GATT_SERVICE) save_service(client, event);
    if (client->phase == CHARACTERISTICS && event->type == SS_BLE_EVENT_GATT_CHARACTERISTIC)
        save_characteristic(client, event);
    if (client->phase == DESCRIPTORS && event->type == SS_BLE_EVENT_GATT_DESCRIPTOR) save_descriptor(client, event);
    if (event->type != SS_BLE_EVENT_GATT_VALUE) return SS_HOGP_NONE;
    if (client->phase == REFERENCE) save_reference(client, event);
    if (client->phase != MAP) return SS_HOGP_NONE;
    if (client->value_seen || event->handle != client->map_handle || !event->length || event->length > SS_BLE_VALUE_MAX) {
        client->status = SS_HOGP_MALFORMED;
        return SS_HOGP_NONE;
    }
    client->value_seen = 1;
    *out = (struct ss_hogp_event){
        .service = client->services[client->service_index].start, .length = event->length, .data = event->data,
    };
    return SS_HOGP_MAP;
}
