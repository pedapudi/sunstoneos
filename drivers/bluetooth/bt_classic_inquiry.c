/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_classic_inquiry.h"

#include <string.h>

/* Core 5.4 Vol 4 Part E 7.1.1, 7.1.2, 7.1.19, 7.1.20, 7.3.50, 7.7.1, 7.7.2, 7.7.7, 7.7.33 and 7.7.38. */
enum { SET_MODE = 0x0c45, INQUIRY = 0x0401, CANCEL = 0x0402, RNR = 0x0419, RNR_CANCEL = 0x041a,
       COMPLETE = 0x0e, STATUS = 0x0f, INQUIRY_COMPLETE = 0x01, BASIC_RESULT = 0x02,
       RNR_COMPLETE = 0x07, RSSI_RESULT = 0x22, EXTENDED_RESULT = 0x2f,
       EIR_BYTES = 240, EIR_START = 17, UUID_BYTES = 16, MAX_PERIODS = 0x30 };
/* Core 5.4 Vol 4 Part E 6.6: default Page Timeout is 5.12 s; leave margin before starting another RNR. */
#define RNR_HEADROOM_US UINT64_C(6000000)

static int fault(struct bt_classic_inquiry *q)
{
    q->state = BT_CLASSIC_INQUIRY_FAILED;
    return -1;
}

static uint32_t cod24(const uint8_t p[3])
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
}

int bt_classic_inquiry_init(struct bt_classic_inquiry *q, struct bt_hci *hci,
                            const struct bt_classic_inquiry_config *cfg, uint64_t deadline)
{
    if (!q || q->state != BT_CLASSIC_INQUIRY_OFF || !hci || !cfg || !cfg->periods ||
        cfg->periods > MAX_PERIODS || cfg->resolve_names > 1 ||
        (cfg->filter & ~(BT_CLASSIC_INQUIRY_FILTER_UUID | BT_CLASSIC_INQUIRY_FILTER_CLASS |
                         BT_CLASSIC_INQUIRY_FILTER_ALL)) ||
        deadline <= hci->transport.now)
        return -1;
    unsigned any_uuid = 0;
    for (unsigned i = 0; i < UUID_BYTES; ++i) any_uuid |= cfg->uuid[i];
    if ((cfg->filter & BT_CLASSIC_INQUIRY_FILTER_UUID) && !any_uuid) return -1;
    if ((cfg->filter & BT_CLASSIC_INQUIRY_FILTER_CLASS) &&
        (!cfg->class_mask || cfg->class_mask > 0xffffffu || (cfg->class_value & ~cfg->class_mask)))
        return -1;
    if ((cfg->filter & BT_CLASSIC_INQUIRY_FILTER_ALL) &&
        !(cfg->filter & (BT_CLASSIC_INQUIRY_FILTER_UUID | BT_CLASSIC_INQUIRY_FILTER_CLASS)))
        return -1;
    memset(q, 0, sizeof(*q));
    q->hci = hci;
    q->has_uuid = any_uuid != 0;
    q->filter = cfg->filter;
    q->resolve_names = cfg->resolve_names;
    q->periods = (uint8_t)cfg->periods;
    q->class_mask = cfg->class_mask;
    q->class_value = cfg->class_value;
    q->state = BT_CLASSIC_INQUIRY_MODE;
    q->deadline = deadline;
    memcpy(q->uuid, cfg->uuid, sizeof(q->uuid));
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

static size_t name_bytes(const uint8_t *p, size_t limit)
{
    size_t n = 0;
    while (n < limit && p[n]) {
        const uint8_t lead = p[n++];
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return 0;
        const size_t rest = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (rest > limit - n) return 0;
        const uint8_t first = p[n];
        if ((lead == 0xe0 && first < 0xa0) || (lead == 0xed && first > 0x9f) ||
            (lead == 0xf0 && first < 0x90) || (lead == 0xf4 && first > 0x8f))
            return 0;
        for (size_t i = 0; i < rest; ++i)
            if ((p[n++] & 0xc0u) != 0x80u) return 0;
    }
    return n;
}

static int filter_matches(const struct bt_classic_inquiry *q, unsigned matched_uuid, const uint8_t cod[3])
{
    const unsigned want_uuid = (q->filter & BT_CLASSIC_INQUIRY_FILTER_UUID) != 0;
    const unsigned want_class = (q->filter & BT_CLASSIC_INQUIRY_FILTER_CLASS) != 0;
    if (!want_uuid && !want_class) return 1;
    const unsigned matched_class = want_class && ((cod24(cod) & q->class_mask) == q->class_value);
    if (q->filter & BT_CLASSIC_INQUIRY_FILTER_ALL)
        return (!want_uuid || matched_uuid) && (!want_class || matched_class);
    return (want_uuid && matched_uuid) || (want_class && matched_class);
}

static void record_device(struct bt_classic_inquiry *q, const uint8_t address[6], uint8_t page_scan_mode,
                          const uint8_t cod[3], uint16_t clock_offset, int has_rssi, int8_t rssi,
                          unsigned matched_uuid, const uint8_t *name, size_t name_len, int complete_name)
{
    if (page_scan_mode > 2 || !filter_matches(q, matched_uuid, cod)) return;
    struct bt_classic_inquiry_device *slot = NULL;
    for (unsigned i = 0; i < q->count; ++i) {
        if (!memcmp(q->devices[i].peer.address, address, 6)) {
            slot = &q->devices[i];
            break;
        }
    }
    if (!slot) {
        if (q->count < BT_CLASSIC_INQUIRY_DEVICES) {
            slot = &q->devices[q->count++];
        } else {
            /* Table full: replace the weakest entry without an active RNR if this signal is stronger. */
            unsigned weakest = BT_CLASSIC_INQUIRY_DEVICES;
            for (unsigned i = 0; i < q->count; ++i) {
                const struct bt_classic_inquiry_device *d = &q->devices[i];
                if (d->rnr_state == 2) continue;
                if (weakest == BT_CLASSIC_INQUIRY_DEVICES ||
                    (!(d->flags & BT_CLASSIC_INQUIRY_RSSI) && (q->devices[weakest].flags & BT_CLASSIC_INQUIRY_RSSI)) ||
                    ((d->flags & BT_CLASSIC_INQUIRY_RSSI) && (q->devices[weakest].flags & BT_CLASSIC_INQUIRY_RSSI) &&
                     d->rssi < q->devices[weakest].rssi))
                    weakest = i;
            }
            if (weakest == BT_CLASSIC_INQUIRY_DEVICES || !has_rssi ||
                ((q->devices[weakest].flags & BT_CLASSIC_INQUIRY_RSSI) && rssi <= q->devices[weakest].rssi))
                return;
            slot = &q->devices[weakest];
        }
        memset(slot, 0, sizeof(*slot));
        memcpy(slot->peer.address, address, 6);
        slot->peer.page_scan_mode = page_scan_mode;
        slot->peer.clock_offset = clock_offset;
        memcpy(slot->class_of_device, cod, 3);
        if (has_rssi) {
            slot->rssi = rssi;
            slot->flags |= BT_CLASSIC_INQUIRY_RSSI;
        }
        if (matched_uuid) slot->flags |= BT_CLASSIC_INQUIRY_UUID;
        if (name_len) {
            memcpy(slot->name, name, name_len);
            slot->name_length = (uint8_t)name_len;
            slot->flags |= BT_CLASSIC_INQUIRY_NAME | (complete_name ? 0u : BT_CLASSIC_INQUIRY_SHORT_NAME);
        }
        if (q->resolve_names && (!(slot->flags & BT_CLASSIC_INQUIRY_NAME) || (slot->flags & BT_CLASSIC_INQUIRY_SHORT_NAME)))
            slot->rnr_state = 1;
        slot->dirty = 1;
        return;
    }

    /* Update paging parameters silently; republish only on new information. */
    slot->peer.page_scan_mode = page_scan_mode;
    slot->peer.clock_offset = clock_offset;
    unsigned changed = 0;
    if (has_rssi && (!(slot->flags & BT_CLASSIC_INQUIRY_RSSI) || rssi > slot->rssi)) {
        slot->rssi = rssi;
        slot->flags |= BT_CLASSIC_INQUIRY_RSSI;
        changed = 1;
    }
    if (matched_uuid && !(slot->flags & BT_CLASSIC_INQUIRY_UUID)) {
        slot->flags |= BT_CLASSIC_INQUIRY_UUID;
        changed = 1;
    }
    if (name_len) {
        const unsigned had_name = (slot->flags & BT_CLASSIC_INQUIRY_NAME) != 0;
        const unsigned had_short = (slot->flags & BT_CLASSIC_INQUIRY_SHORT_NAME) != 0;
        if (complete_name) {
            if (!had_name || had_short || slot->name_length != name_len || memcmp(slot->name, name, name_len)) {
                memcpy(slot->name, name, name_len);
                slot->name_length = (uint8_t)name_len;
                slot->flags = (uint8_t)((slot->flags | BT_CLASSIC_INQUIRY_NAME) & ~BT_CLASSIC_INQUIRY_SHORT_NAME);
                if (slot->rnr_state == 1) slot->rnr_state = 0;
                changed = 1;
            }
        } else if (!had_name || (had_short && (slot->name_length != name_len || memcmp(slot->name, name, name_len)))) {
            memcpy(slot->name, name, name_len);
            slot->name_length = (uint8_t)name_len;
            slot->flags |= BT_CLASSIC_INQUIRY_NAME | BT_CLASSIC_INQUIRY_SHORT_NAME;
            changed = 1;
        }
    }
    if (changed) slot->dirty = 1;
}

static void ingest_extended(struct bt_classic_inquiry *q, const uint8_t *p)
{
    const uint8_t *eir = p + EIR_START;
    unsigned has_uuids = 0, matched_uuid = 0;
    const uint8_t *name = NULL;
    size_t name_len = 0;
    int complete_name = 0;
    for (size_t i = 0; i < EIR_BYTES && eir[i];) {
        const size_t size = eir[i];
        if (size > EIR_BYTES - i - 1) break;
        const unsigned type = eir[i + 1];
        const size_t width = type == 2 || type == 3 ? 2 : type == 4 || type == 5 ? 4 :
                             type == 6 || type == 7 ? UUID_BYTES : 0;
        if (width && (size - 1) % width == 0) {
            for (size_t start = i + 2; start + width <= i + 1 + size; start += width) {
                if (!has_uuids) {
                    if (q->uuid_reports < UINT16_MAX) ++q->uuid_reports;
                    has_uuids = 1;
                }
                if (q->has_uuid && !matched_uuid) {
                    uint8_t uuid[UUID_BYTES];
                    expand(uuid, eir + start, width);
                    if (!memcmp(q->uuid, uuid, sizeof(uuid))) matched_uuid = 1;
                }
            }
        } else if ((type == 0x09 || type == 0x08) && size > 1) {
            /* Complete Local Name (0x09) supersedes Shortened Local Name (0x08). */
            const int complete = type == 0x09;
            const size_t len = name_bytes(eir + i + 2, size - 1);
            if (len && (complete || !complete_name)) {
                name = eir + i + 2;
                name_len = len;
                complete_name = complete;
            }
        }
        i += size + 1;
    }
    const uint16_t clock_offset = (uint16_t)(p[14] | (unsigned)p[15] << 8) | 0x8000u;
    record_device(q, p + 3, p[9], p + 11, clock_offset, 1, (int8_t)p[16],
                  matched_uuid, name, name_len, complete_name);
}

static unsigned next_rnr_candidate(const struct bt_classic_inquiry *q)
{
    /* Resolve strongest-signal matches first, preferring UUID matches, so nearby
     * target devices get names immediately after inquiry ends. */
    unsigned best = BT_CLASSIC_INQUIRY_DEVICES;
    for (unsigned i = 0; i < q->count; ++i) {
        const struct bt_classic_inquiry_device *d = &q->devices[i];
        if (d->rnr_state != 1) continue;
        if (best == BT_CLASSIC_INQUIRY_DEVICES) { best = i; continue; }
        const struct bt_classic_inquiry_device *b = &q->devices[best];
        const unsigned du = (d->flags & BT_CLASSIC_INQUIRY_UUID) != 0;
        const unsigned bu = (b->flags & BT_CLASSIC_INQUIRY_UUID) != 0;
        if (du != bu) { if (du) best = i; continue; }
        const unsigned dr = (d->flags & BT_CLASSIC_INQUIRY_RSSI) != 0;
        const unsigned br = (b->flags & BT_CLASSIC_INQUIRY_RSSI) != 0;
        if (dr != br) { if (dr) best = i; continue; }
        if (dr && d->rssi > b->rssi) best = i;
    }
    return best;
}

int bt_classic_inquiry_record(struct bt_classic_inquiry *q, const struct bt_h4_record *r)
{
    if (!q || !r || r->type != 4 || r->length < 2 || q->state >= BT_CLASSIC_INQUIRY_DONE) return 0;
    const uint8_t *p = r->storage.bytes;
    if (q->tag && r->tag == q->tag && (p[0] == COMPLETE || p[0] == STATUS)) {
        const unsigned op = q->state == BT_CLASSIC_INQUIRY_MODE ? SET_MODE :
                            q->state == BT_CLASSIC_INQUIRY_START ? INQUIRY :
                            q->state == BT_CLASSIC_INQUIRY_CANCEL ? CANCEL :
                            q->state == BT_CLASSIC_INQUIRY_RNR_START ? RNR : RNR_CANCEL;
        const int status = p[0] == STATUS;
        if (op == RNR_CANCEL) {
            if (status || r->length != 12 || p[1] != 10 || (p[3] | (unsigned)p[4] << 8) != RNR_CANCEL ||
                memcmp(p + 6, q->devices[q->rnr_index].peer.address, 6))
                return fault(q);
            const unsigned result = p[5];
            if (result && result != 0x02 && result != 0x0c && result != 0x12)
                return fault(q);
            q->tag = 0;
            /* Cancellation acknowledgment leaves the name request's terminal
             * event outstanding. A natural completion can race the cancel. */
            if (q->rnr_completed) q->state = BT_CLASSIC_INQUIRY_DONE;
            return 1;
        }
        if (r->length != 6 || (p[status ? 4 : 3] | (unsigned)p[status ? 5 : 4] << 8) != op)
            return fault(q);
        if (op == RNR) {
            /* Command Status normally acknowledges Remote Name Request; unknown-command refusal may use Complete. */
            if (!status && !p[5]) return fault(q);
            const unsigned result = p[status ? 2 : 5];
            q->tag = 0;
            if (!result) {
                q->devices[q->rnr_index].rnr_state = 2;
                q->state = BT_CLASSIC_INQUIRY_RNR_WAIT;
            } else {
                q->devices[q->rnr_index].rnr_state = 0;
            }
            return 1;
        }
        if (status != (q->state == BT_CLASSIC_INQUIRY_START)) return fault(q);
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
        if (q->state == BT_CLASSIC_INQUIRY_CANCEL) {
            if (q->cancel_refused) q->state = BT_CLASSIC_INQUIRY_DONE;
        } else if (q->stopping || !q->resolve_names || next_rnr_candidate(q) == BT_CLASSIC_INQUIRY_DEVICES) {
            q->state = BT_CLASSIC_INQUIRY_DONE;
        } else {
            q->state = BT_CLASSIC_INQUIRY_RNR_START;
        }
        return 1;
    }
    if (p[0] == EXTENDED_RESULT &&
        (q->state == BT_CLASSIC_INQUIRY_ACTIVE || q->state == BT_CLASSIC_INQUIRY_CANCEL)) {
        if (r->length != EIR_START + EIR_BYTES || p[1] != 255 || p[2] != 1) return fault(q);
        if (q->state == BT_CLASSIC_INQUIRY_ACTIVE) {
            if (q->reports < UINT16_MAX) ++q->reports;
            ingest_extended(q, p);
        }
        return 1;
    }
    if ((p[0] == RSSI_RESULT || p[0] == BASIC_RESULT) &&
        (q->state == BT_CLASSIC_INQUIRY_ACTIVE || q->state == BT_CLASSIC_INQUIRY_CANCEL)) {
        if (r->length < 3) return fault(q);
        const unsigned n = p[2];
        const int has_rssi = p[0] == RSSI_RESULT;
        /* Each responder contributes a complete record. Some older RSSI controllers
         * retain the extra page scan mode byte of the basic result (as in Linux's
         * inquiry_info_rssi_pscan). The total payload length identifies that form. */
        const size_t stride = has_rssi && p[1] == 1u + 15u * n ? 15u : 14u;
        if (r->length != 3 + stride * n || p[1] != 1 + stride * n) return fault(q);
        if (q->state == BT_CLASSIC_INQUIRY_ACTIVE) {
            const size_t cod_offset = has_rssi && stride == 14u ? 8u : 9u;
            for (unsigned i = 0; i < n; ++i) {
                const uint8_t *response = p + 3 + stride * i;
                const uint8_t *cod = response + cod_offset;
                const uint16_t clock_offset = (uint16_t)(cod[3] | (unsigned)cod[4] << 8) | 0x8000u;
                const int8_t rssi = has_rssi ? (int8_t)cod[5] : 0;
                record_device(q, response, response[6], cod, clock_offset, has_rssi, rssi, 0, NULL, 0, 0);
            }
        }
        return 1;
    }
    if (p[0] == RNR_COMPLETE &&
        (q->state == BT_CLASSIC_INQUIRY_RNR_WAIT || q->state == BT_CLASSIC_INQUIRY_RNR_CANCEL)) {
        if (r->length != 257 || p[1] != 255) return fault(q);
        if (q->rnr_index >= q->count || memcmp(p + 3, q->devices[q->rnr_index].peer.address, 6))
            return 1;
        struct bt_classic_inquiry_device *d = &q->devices[q->rnr_index];
        d->rnr_state = 0;
        if (q->state == BT_CLASSIC_INQUIRY_RNR_WAIT && !p[2]) {
            const size_t len = name_bytes(p + 9, BT_CLASSIC_INQUIRY_NAME_MAX);
            if (len && (!(d->flags & BT_CLASSIC_INQUIRY_NAME) || (d->flags & BT_CLASSIC_INQUIRY_SHORT_NAME) ||
                        d->name_length != len || memcmp(d->name, p + 9, len))) {
                memcpy(d->name, p + 9, len);
                d->name_length = (uint8_t)len;
                d->flags = (uint8_t)((d->flags | BT_CLASSIC_INQUIRY_NAME) & ~BT_CLASSIC_INQUIRY_SHORT_NAME);
                d->dirty = 1;
            }
        }
        if (q->state == BT_CLASSIC_INQUIRY_RNR_WAIT) {
            q->state = q->stopping ? BT_CLASSIC_INQUIRY_DONE : BT_CLASSIC_INQUIRY_RNR_START;
        } else {
            q->rnr_completed = 1;
            if (!q->tag) q->state = BT_CLASSIC_INQUIRY_DONE;
        }
        return 1;
    }
    return 0;
}

int bt_classic_inquiry_pump(struct bt_classic_inquiry *q)
{
    if (!q || q->state == BT_CLASSIC_INQUIRY_FAILED) return -1;
    if (q->state == BT_CLASSIC_INQUIRY_DONE || q->tag || q->cancel_refused ||
        q->state == BT_CLASSIC_INQUIRY_RNR_CANCEL)
        return 0;
    if (q->hci->transport.now >= q->deadline) {
        if (q->state == BT_CLASSIC_INQUIRY_RNR_START) {
            q->state = BT_CLASSIC_INQUIRY_DONE;
            return 1;
        }
        return fault(q);
    }
    if (q->stopping && (q->state <= BT_CLASSIC_INQUIRY_START || q->state == BT_CLASSIC_INQUIRY_RNR_START)) {
        q->state = BT_CLASSIC_INQUIRY_DONE;
        return 1;
    }
    if ((q->state == BT_CLASSIC_INQUIRY_ACTIVE || q->state == BT_CLASSIC_INQUIRY_RNR_WAIT) && !q->stopping)
        return 0;
    if (q->state == BT_CLASSIC_INQUIRY_RNR_START) {
        const unsigned next = next_rnr_candidate(q);
        if (next == BT_CLASSIC_INQUIRY_DEVICES ||
            q->deadline - q->hci->transport.now <= RNR_HEADROOM_US) {
            q->state = BT_CLASSIC_INQUIRY_DONE;
            return 1;
        }
        const struct bt_classic_inquiry_device *d = &q->devices[next];
        uint8_t params[10];
        memcpy(params, d->peer.address, 6);
        params[6] = d->peer.page_scan_mode;
        params[7] = 0;
        params[8] = (uint8_t)d->peer.clock_offset;
        params[9] = (uint8_t)(d->peer.clock_offset >> 8);
        const int r = bt_hci_request(q->hci, RNR, params, sizeof(params), q->deadline);
        if (r == 1) {
            q->tag = q->hci->command_tag;
            q->rnr_index = (uint8_t)next;
            if (q->rnr_tried < UINT8_MAX) ++q->rnr_tried;
        }
        return r < 0 ? fault(q) : r;
    }
    if (q->state == BT_CLASSIC_INQUIRY_RNR_WAIT) {
        const struct bt_classic_inquiry_device *d = &q->devices[q->rnr_index];
        const int r = bt_hci_request(q->hci, RNR_CANCEL, d->peer.address, 6, q->deadline);
        if (r == 1) {
            q->tag = q->hci->command_tag;
            q->rnr_completed = 0;
            q->state = BT_CLASSIC_INQUIRY_RNR_CANCEL;
        }
        return r < 0 ? fault(q) : r;
    }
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
    const int r = bt_hci_request(q->hci, (uint16_t)op, params, size, q->deadline);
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

const struct bt_classic_inquiry_device *bt_classic_inquiry_next(const struct bt_classic_inquiry *q)
{
    if (!q) return NULL;
    for (unsigned i = 0; i < q->count; ++i)
        if (q->devices[i].dirty) return &q->devices[i];
    return NULL;
}

int bt_classic_inquiry_ack(struct bt_classic_inquiry *q, const struct bt_classic_inquiry_device *d)
{
    if (!q || !d || d < q->devices || d >= q->devices + q->count || !d->dirty) return -1;
    q->devices[d - q->devices].dirty = 0;
    return 1;
}
