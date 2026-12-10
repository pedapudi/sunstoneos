#ifndef SUNSTONE_BT_GATT_H
#define SUNSTONE_BT_GATT_H
/* The GATT client of one LE link (Core 5.4 Vol 3 Part G 4): the ATT_MTU exchange, then one operation at a time from
 * include/sunstone_ble.h. It builds each ATT request, turns each response into events one at a time, and builds the
 * next request of a procedure that continues. It has no transport: the owner sends what bt_gatt_request returns, calls
 * bt_gatt_sent once it is queued, and passes each ATT response to bt_gatt_response until that returns 0, queuing the
 * event of each call that returns 1. So a response's events wait for room in the owner's queue and the next request
 * waits for the response's events. */
#include "sunstone_ble.h"

/* WAIT: a response is awaited. PARSE: a response's entries are being turned into events. VALUE and DONE: a read's
 * value and the operation's end are still to be reported, with no PDU. */
enum bt_gatt_state { BT_GATT_IDLE, BT_GATT_SEND, BT_GATT_WAIT, BT_GATT_PARSE, BT_GATT_VALUE, BT_GATT_DONE };
struct bt_gatt {
    enum bt_gatt_state state;
    unsigned mtu, own_mtu, exchanging;
    struct ss_ble_gatt_op op;
    /* The current request and the procedure's progress: the next handle a discovery or read by UUID starts from, the
     * offset of a long read, and the response entry being turned into events. */
    uint8_t request[3 + SS_BLE_DATA_MAX];
    unsigned request_length, next, parse, status;
    uint8_t data[SS_BLE_DATA_MAX];
    uint8_t value[SS_BLE_VALUE_MAX];
    unsigned value_length;
};
/* Start with the default ATT_MTU 23, and an Exchange MTU request offering own_mtu if it is larger. */
void bt_gatt_init(struct bt_gatt *, unsigned own_mtu);
/* 1 when op is a valid operation for a link with this ATT_MTU. */
int bt_gatt_check(const struct ss_ble_gatt_op *op, unsigned mtu);
/* Start an operation: 1 started, 0 busy (the exchange or an operation runs), -1 invalid. data (op->length bytes) is
 * copied. */
int bt_gatt_start(struct bt_gatt *, const struct ss_ble_gatt_op *);
/* The request to send, or 0. */
const uint8_t *bt_gatt_request(const struct bt_gatt *, size_t *n);
/* The request is queued. A Write Command ends here. */
void bt_gatt_sent(struct bt_gatt *);
/* 1 when a response is awaited, so the ATT transaction timer runs. */
int bt_gatt_waiting(const struct bt_gatt *);
/* One step of the response pdu: 1 with *event filled (type, handle, uuid, data; the caller sets the link), 0 when the
 * PDU is consumed, -1 when it does not answer the outstanding request. With no PDU (pdu 0), in state VALUE or DONE: 1
 * with the read's value or GATT_DONE, 0 when nothing is left. */
int bt_gatt_response(struct bt_gatt *, const uint8_t *pdu, size_t n, struct ss_ble_event *event);
/* The peer's Exchange MTU request: the ATT_MTU becomes the smaller of the two offers (Vol 3 Part F 3.4.2.2). */
void bt_gatt_peer_mtu(struct bt_gatt *, unsigned client_mtu);
#endif
