#ifndef SUNSTONE_BT_GATTS_H
#define SUNSTONE_BT_GATTS_H

#include "sunstone_ble.h"

enum bt_gatts_action {
    BT_GATTS_REPLY,
    BT_GATTS_IGNORE,
    BT_GATTS_WRITE,
    BT_GATTS_CCC,
    BT_GATTS_READ_DEFERRED,
    BT_GATTS_WRITE_DEFERRED,
};

struct bt_gatts_result {
    unsigned action, handle, offset, length;
    uint8_t pdu[SS_BLE_ATT_MTU_MAX];
};

/* Validate contiguous handles, characteristic rows, value storage and descriptor placement once at startup. */
int bt_gatts_validate(const struct ss_ble_attribute *attrs, unsigned count);

/* Decode one ATT request on the fixed bearer and construct its response without changing the table or CCC state.
 * The service provides a validated table, the negotiated ATT MTU, and count CCC bytes indexed by handle minus one.
 * length describes only the response bytes. A write action names the affected row and uses p[3..n) for the value.
 * A deferred action names the row and read offset, leaving completion to the service. */
void bt_gatts_request(const struct ss_ble_attribute *attrs, unsigned count, const uint8_t *ccc,
                      unsigned mtu, unsigned security, const uint8_t *p, size_t n, struct bt_gatts_result *r);

#endif
