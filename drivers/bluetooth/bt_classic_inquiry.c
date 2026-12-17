/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_classic_inquiry.h"

#include <string.h>

/* Core 5.4 Vol 4 Part E 7.1.1, 7.1.2, 7.3.50, 7.7.1 and 7.7.38. */
enum { SET_MODE = 0x0c45, INQUIRY = 0x0401, CANCEL = 0x0402,
       COMPLETE = 0x0e, STATUS = 0x0f, INQUIRY_COMPLETE = 0x01, EXTENDED_RESULT = 0x2f,
       EIR_BYTES = 240, EIR_START = 17, UUID_BYTES = 16, MAX_PERIODS = 0x30 };

static int fault(struct bt_classic_inquiry *q)
{
    q->state = BT_CLASSIC_INQUIRY_FAILED;
    return -1;
}

int bt_classic_inquiry_init(struct bt_classic_inquiry *q, struct bt_hci *hci,
                           const uint8_t uuid[16], unsigned periods, uint64_t deadline)
{
    if (!q || q->state != BT_CLASSIC_INQUIRY_OFF || !hci || !uuid || !periods ||
        periods > MAX_PERIODS || deadline <= hci->transport.now)
        return -1;
    *q = (struct bt_classic_inquiry){.hci = hci, .periods = (uint8_t)periods,
                                   .state = BT_CLASSIC_INQUIRY_MODE, .deadline = deadline};
    memcpy(q->uuid, uuid, sizeof(q->uuid));
    return 1;
}

/* A 16- or 32-bit UUID is bytes 12 to 15 of the Bluetooth Base UUID (Core 5.4 Vol 3 Part B 2.5.1), little-endian here as
 * in the EIR. Headsets list their standard profiles in the 16-bit form. */
static void expand(uint8_t out[UUID_BYTES], const uint8_t *p, size_t width)
{
    static const uint8_t base[UUID_BYTES] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0, 0, 0x80, 0, 0x10, 0, 0, 0, 0, 0, 0};
    memcpy(out, base, UUID_BYTES);
    memcpy(width == UUID_BYTES ? out : out + 12, p, width);
}

static void match(struct bt_classic_inquiry *q, const uint8_t *p)
{
    const uint8_t *eir = p + EIR_START;
    int has_uuids = 0;
    for (size_t i = 0; i < EIR_BYTES && eir[i];) {
        size_t size = eir[i];
        if (size > EIR_BYTES - i - 1) return;
        /* Incomplete and complete service lists (Core Specification Supplement Part A 1.1). */
        const unsigned type = eir[i + 1];
        const size_t width = type == 2 || type == 3 ? 2 : type == 4 || type == 5 ? 4 : type == 6 || type == 7 ? UUID_BYTES : 0;
        if (width && (size - 1) % width == 0) {
            for (size_t start = i + 2; start + width <= i + 1 + size; start += width) {
                if (!has_uuids) {
                    if (q->uuid_reports < UINT16_MAX) ++q->uuid_reports;
                    has_uuids = 1;
                }
                uint8_t uuid[UUID_BYTES];
                expand(uuid, eir + start, width);
                if (memcmp(q->uuid, uuid, sizeof(q->uuid))) continue;
                /* Of several, the strongest is the nearest to the board: the one the user holds. */
                const int8_t rssi = (int8_t)p[16];
                if (p[9] <= 2 && (!q->matched || rssi > q->rssi)) {
                    memcpy(q->peer.address, p + 3, sizeof(q->peer.address));
                    q->peer.page_scan_mode = p[9];
                    q->peer.clock_offset = (uint16_t)(p[14] | (unsigned)p[15] << 8) | 0x8000u;
                    q->rssi = rssi;
                    q->matched = 1;
                }
                return;
            }
        }
        i += size + 1;
    }
}

int bt_classic_inquiry_record(struct bt_classic_inquiry *q, const struct bt_h4_record *r)
{
    if (!q || !r || r->type != 4 || r->length < 2 || q->state >= BT_CLASSIC_INQUIRY_DONE) return 0;
    const uint8_t *p = r->storage.bytes;
    if (q->tag && r->tag == q->tag && (p[0] == COMPLETE || p[0] == STATUS)) {
        const unsigned op = q->state == BT_CLASSIC_INQUIRY_MODE ? SET_MODE :
                            q->state == BT_CLASSIC_INQUIRY_START ? INQUIRY : CANCEL;
        const int status = p[0] == STATUS;
        if (r->length != 6 || status != (q->state == BT_CLASSIC_INQUIRY_START) ||
            (p[status ? 4 : 3] | (unsigned)p[status ? 5 : 4] << 8) != op)
            return fault(q);
        const unsigned result = p[status ? 2 : 5];
        q->tag = 0;
        /* A natural completion can race cancellation. Its terminal event
         * establishes that inquiry has stopped, even if Cancel is refused. */
        if (q->state == BT_CLASSIC_INQUIRY_CANCEL && (!result || result == 0x0c)) {
            if (!result || q->completed) q->state = BT_CLASSIC_INQUIRY_DONE;
            else q->cancel_refused = 1;
            return 1;
        }
        if (result) return fault(q);
        q->state = q->state == BT_CLASSIC_INQUIRY_MODE ? BT_CLASSIC_INQUIRY_START : BT_CLASSIC_INQUIRY_ACTIVE;
        return 1;
    }
    if (p[0] == INQUIRY_COMPLETE &&
        (q->state == BT_CLASSIC_INQUIRY_ACTIVE || q->state == BT_CLASSIC_INQUIRY_CANCEL)) {
        if (r->length != 3 || p[1] != 1 || p[2]) return fault(q);
        q->completed = 1;
        if (q->state == BT_CLASSIC_INQUIRY_ACTIVE || q->cancel_refused)
            q->state = BT_CLASSIC_INQUIRY_DONE;
        return 1;
    }
    if (p[0] == EXTENDED_RESULT && q->state == BT_CLASSIC_INQUIRY_ACTIVE) {
        if (r->length != EIR_START + EIR_BYTES || p[1] != 255 || p[2] != 1) return fault(q);
        if (q->reports < UINT16_MAX) ++q->reports;
        match(q, p);
        return 1;
    }
    return 0;
}

int bt_classic_inquiry_pump(struct bt_classic_inquiry *q)
{
    if (!q || q->state == BT_CLASSIC_INQUIRY_FAILED) return -1;
    if (q->state == BT_CLASSIC_INQUIRY_DONE || q->tag || q->cancel_refused) return 0;
    if (q->hci->transport.now >= q->deadline) return fault(q);
    if (q->stopping && q->state <= BT_CLASSIC_INQUIRY_START) {
        q->state = BT_CLASSIC_INQUIRY_DONE;
        return 1;
    }
    if (q->state == BT_CLASSIC_INQUIRY_ACTIVE && !q->stopping) return 0;
    uint8_t params[] = {0x33, 0x8b, 0x9e, q->periods, 0}; /* GIAC, unlimited result count. */
    unsigned op = CANCEL;
    size_t size = 0;
    if (q->state == BT_CLASSIC_INQUIRY_MODE) {
        op = SET_MODE;
        params[0] = 2; /* Extended Inquiry Result carries the EIR payload. */
        size = 1;
    } else if (q->state == BT_CLASSIC_INQUIRY_START) {
        op = INQUIRY;
        size = sizeof(params);
    }
    int r = bt_hci_request(q->hci, (uint16_t)op, params, size, q->deadline);
    if (r == 1) {
        q->tag = q->hci->command_tag;
        if (op == CANCEL) q->state = BT_CLASSIC_INQUIRY_CANCEL;
    }
    return r < 0 ? fault(q) : r;
}

void bt_classic_inquiry_stop(struct bt_classic_inquiry *q)
{
    q->stopping = 1;
}
