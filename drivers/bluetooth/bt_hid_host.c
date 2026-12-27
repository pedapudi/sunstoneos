/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Copyright (C) 2002-2012 Broadcom Corporation
 *
 * HIDP transaction dispatch and control-before-interrupt connection order
 * adapted from ESP-IDF v5.5.1 Bluedroid stack/hid/hidh_conn.c and hiddefs.h.
 * The SunstoneOS Classic owner supplies the L2CAP and SDP workers.
 */
#include "bt_hid_host.h"
#include "bt_memory.h"

#include <string.h>

/* SDP attributes and HIDP transactions (HID Profile sections 5.3 and 7.1). */
enum {
    PROTOCOLS = 0x0004, ADDITIONAL_PROTOCOLS = 0x000d,
    DESCRIPTORS = 0x0206, REPORT_DESCRIPTOR = 0x22,
    SDP_UINT8 = 0x08, SDP_UINT16 = 0x09, SDP_UUID16 = 0x19,
    SDP_TEXT = 4, SDP_SEQUENCE = 6,
    L2CAP_UUID = 0x0100, HIDP_UUID = 0x0011,
    HID_CONTROL = 1, HID_DATA = 10, HID_INPUT = 1, HID_OUTPUT = 2,
    HID_VIRTUAL_CABLE_UNPLUG = 5,
};

struct view { const uint8_t *data; size_t size; };

static int variable(struct view *from, unsigned type, struct view *value)
{
    if (!from->size) return 0;
    const unsigned tag = from->data[0];
    const unsigned size_code = tag & 7u;
    if ((tag >> 3) != type || size_code < 5u) return 0;
    const size_t width = (size_t)1 << (size_code - 5u);
    if (from->size <= width) return 0;
    size_t bytes = 0;
    for (size_t i = 0; i < width; ++i)
        bytes = (bytes << 8) | from->data[1 + i];
    if (bytes > from->size - 1 - width) return 0;
    *value = (struct view){from->data + 1 + width, bytes};
    from->data += 1 + width + bytes;
    from->size -= 1 + width + bytes;
    return 1;
}

static int value16(struct view *from, unsigned tag, unsigned expected)
{
    if (from->size < 3 || from->data[0] != tag ||
        ((unsigned)from->data[1] << 8 | from->data[2]) != expected)
        return 0;
    from->data += 3;
    from->size -= 3;
    return 1;
}

static int protocol(struct view stack, unsigned psm)
{
    struct view layer;
    if (!variable(&stack, SDP_SEQUENCE, &layer) ||
        !value16(&layer, SDP_UUID16, L2CAP_UUID) ||
        !value16(&layer, SDP_UINT16, psm) || layer.size ||
        !variable(&stack, SDP_SEQUENCE, &layer) ||
        !value16(&layer, SDP_UUID16, HIDP_UUID) || layer.size)
        return 0;
    return stack.size == 0;
}

static int attribute(const struct bt_sdp *sdp, unsigned index, uint16_t id,
                     struct view *sequence)
{
    const struct bt_sdp_attribute *attr = bt_sdp_attribute(sdp, index, id);
    if (!attr || attr->offset > sdp->length || attr->length > sdp->length - attr->offset)
        return 0;
    struct view encoded = {sdp->bytes + attr->offset, attr->length};
    return variable(&encoded, SDP_SEQUENCE, sequence) && encoded.size == 0;
}

int bt_hid_host_descriptor(const struct bt_sdp *sdp, unsigned index,
                           const uint8_t **descriptor, size_t *bytes)
{
    const struct bt_sdp_record *record = bt_sdp_record(sdp, index);
    if (!record || !record->matches_class || sdp->service_uuid != BT_HID_SERVICE ||
        !descriptor || !bytes)
        return 0;

    struct view list, stack;
    if (!attribute(sdp, index, PROTOCOLS, &stack) ||
        !protocol(stack, BT_HID_CONTROL_PSM) ||
        !attribute(sdp, index, ADDITIONAL_PROTOCOLS, &list) ||
        !variable(&list, SDP_SEQUENCE, &stack) || list.size ||
        !protocol(stack, BT_HID_INTERRUPT_PSM) ||
        !attribute(sdp, index, DESCRIPTORS, &list))
        return 0;

    struct view report = {0};
    while (list.size) {
        struct view entry, encoded;
        if (!variable(&list, SDP_SEQUENCE, &entry) ||
            entry.size < 2 || entry.data[0] != SDP_UINT8)
            return 0;
        const unsigned kind = entry.data[1];
        entry.data += 2;
        entry.size -= 2;
        if (!variable(&entry, SDP_TEXT, &encoded) || entry.size || !encoded.size)
            return 0;
        if (kind == REPORT_DESCRIPTOR) {
            if (report.data) return 0;
            report = encoded;
        }
    }
    if (!report.data) return 0;
    *descriptor = report.data;
    *bytes = report.size;
    return 1;
}

static const struct bt_l2cap_channel *channel(const struct bt_hid_host *h,
                                               uint64_t generation)
{
    if (!generation) return NULL;
    for (unsigned i = 0; i < h->l2cap->channel_count; ++i) {
        const struct bt_l2cap_channel *entry = &h->l2cap->channels[i];
        if (entry->generation == generation && entry->link == h->acl) return entry;
    }
    return NULL;
}

static const struct bt_l2cap_channel *channel_for_psm(const struct bt_hid_host *h, uint16_t psm)
{
    for (unsigned i = 0; i < h->l2cap->channel_count; ++i) {
        const struct bt_l2cap_channel *c = &h->l2cap->channels[i];
        if (c->state != BT_L2CAP_UNUSED && c->link == h->acl && c->psm == psm)
            return c;
    }
    return NULL;
}

int bt_hid_host_listen(struct bt_hid_host *h, struct bt_l2cap *l2cap, uint64_t link,
                       uint64_t deadline,
                       int (*publish)(void *, enum bt_hid_host_event, const uint8_t *, size_t),
                       void *context)
{
    if (!h || h->state != BT_HID_HOST_OFF || !l2cap || l2cap->state != BT_L2CAP_ACTIVE || !link ||
        !publish || !bt_l2cap_storage_disjoint(l2cap, h, sizeof(*h)) ||
        deadline <= l2cap->acl->hci->transport.now)
        return -1;
    *h = (struct bt_hid_host){.l2cap = l2cap, .acl = link, .deadline = deadline,
        .publish = publish, .context = context, .state = BT_HID_HOST_LISTENING, .incoming = 1};
    return 1;
}

int bt_hid_host_admit(const struct bt_hid_host *h, uint64_t link, uint16_t psm)
{
    if (!h || !h->incoming || link != h->acl ||
        (h->state != BT_HID_HOST_LISTENING && h->state != BT_HID_HOST_OPENING))
        return 0;
    const struct bt_l2cap_channel *control = channel_for_psm(h, BT_HID_CONTROL_PSM);
    if (psm == BT_HID_CONTROL_PSM) return !control;
    return psm == BT_HID_INTERRUPT_PSM && control &&
        (control->state == BT_L2CAP_CONFIGURING || control->state == BT_L2CAP_OPEN) &&
        !channel_for_psm(h, BT_HID_INTERRUPT_PSM);
}

int bt_hid_host_begin(struct bt_hid_host *h, const struct bt_sdp *sdp, unsigned index,
                      uint64_t deadline,
                      int (*publish)(void *, enum bt_hid_host_event, const uint8_t *, size_t),
                      void *context)
{
    const uint8_t *descriptor;
    size_t bytes;
    if (!h || (h->state != BT_HID_HOST_OFF && h->state != BT_HID_HOST_LISTENING) ||
        !sdp || !sdp->l2cap || !publish ||
        !bt_l2cap_storage_disjoint(sdp->l2cap, h, sizeof(*h)) ||
        !bt_range_disjoint(h, sizeof(*h), sdp, sizeof(*sdp)) ||
        !bt_hid_host_descriptor(sdp, index, &descriptor, &bytes))
        return -1;
    if (h->state == BT_HID_HOST_LISTENING) {
        if (h->l2cap != sdp->l2cap || h->acl != sdp->link ||
            h->deadline != deadline || h->publish != publish || h->context != context)
            return -1;
        h->state = BT_HID_HOST_OPENING;
        return 1;
    }
    uint64_t control;
    int r = bt_l2cap_open(sdp->l2cap, sdp->link, BT_HID_CONTROL_PSM, deadline, &control);
    if (r != 1) return r;
    *h = (struct bt_hid_host){.l2cap = sdp->l2cap, .acl = sdp->link, .control = control,
        .deadline = deadline, .publish = publish, .context = context, .state = BT_HID_HOST_OPENING};
    return 1;
}

static int fault(struct bt_hid_host *h)
{
    h->state = BT_HID_HOST_FAULT;
    return -1;
}

static const struct bt_l2cap_pdu *received(const struct bt_hid_host *h)
{
    const struct bt_l2cap_pdu *first = NULL;
    for (unsigned i = 0; i < BT_L2CAP_PDUS; ++i) {
        const struct bt_l2cap_pdu *p = &h->l2cap->rx[i];
        if (p->state == BT_L2CAP_RECEIVED &&
            (p->channel == h->control || (h->interrupt && p->channel == h->interrupt)) &&
            (!first || first->serial > p->serial))
            first = p;
    }
    return first;
}

static int report(struct bt_hid_host *h, const struct bt_l2cap_pdu *p)
{
    /* The L2CAP receive view retains the four-byte Basic header. Bluedroid
     * splits the HIDP header into transaction and parameter the same way,
     * then passes only the report body to its consumer. */
    const size_t header = 4;
    if (p->length <= header) return -1;
    const uint8_t *bytes = p->bytes + header;
    const unsigned transaction = bytes[0] >> 4;
    const unsigned parameter = bytes[0] & 0x0fu;
    if (p->channel == h->interrupt && transaction == HID_DATA && parameter == HID_INPUT &&
        p->length > header + 1)
        return h->publish(h->context, BT_HID_HOST_REPORT, bytes + 1, p->length - header - 1);
    if (p->channel == h->control && transaction == HID_CONTROL &&
        parameter == HID_VIRTUAL_CABLE_UNPLUG && p->length == header + 1) {
        int r = h->publish(h->context, BT_HID_HOST_UNPLUG, NULL, 0);
        if (r == 1) h->unplugged = 1;
        return r;
    }
    /* Optional control transactions and reserved transactions carry no input. */
    return 1;
}

static int close_channel(struct bt_hid_host *h, uint64_t *which)
{
    if (!*which) return 0;
    const struct bt_l2cap_channel *c = channel(h, *which);
    if (!c || c->state == BT_L2CAP_QUARANTINED) return -1;
    if (c->state == BT_L2CAP_OPEN) return bt_l2cap_close(h->l2cap, *which, h->deadline);
    if (c->state != BT_L2CAP_CLOSED) return 0;
    int r = bt_l2cap_release_channel(h->l2cap, *which);
    if (r == 1) *which = 0;
    return r;
}

int bt_hid_host_pump(struct bt_hid_host *h)
{
    if (!h || h->state == BT_HID_HOST_FAULT) return -1;
    if (h->state == BT_HID_HOST_OFF || h->state == BT_HID_HOST_CLOSED) return 0;
    if (h->l2cap->state != BT_L2CAP_ACTIVE) return fault(h);
    if (h->state == BT_HID_HOST_LISTENING) return 0;

    const struct bt_l2cap_channel *interrupt = channel(h, h->interrupt);
    if (h->incoming && !h->interrupt && (interrupt = channel_for_psm(h, BT_HID_INTERRUPT_PSM)))
        h->interrupt = interrupt->generation;
    /* The peer can reconfigure an open channel. Reserve one byte for
     * HIDP DATA before publishing the report limit, including at open. */
    const unsigned mtu = interrupt && interrupt->state == BT_L2CAP_OPEN ? interrupt->remote_mtu : 0;
    h->output_mtu = mtu ? (mtu < BT_L2CAP_MTU ? mtu : BT_L2CAP_MTU) - 1 : 0;
    if (h->output) {
        const struct bt_l2cap_pdu *tx = bt_l2cap_tx_pdus_const(h->l2cap);
        const unsigned tx_count = bt_l2cap_tx_count(h->l2cap);
        for (unsigned i = 0; i < tx_count; ++i) {
            const struct bt_l2cap_pdu *p = &tx[i];
            if (p->serial != h->output ||
                (p->state != BT_L2CAP_COMPLETED && p->state != BT_L2CAP_FAILED))
                continue;
            /* L2CAP cancels reports as soon as disconnect begins. The
             * owner still needs the result after we release the packet. */
            h->output_failed = p->state == BT_L2CAP_FAILED;
            if (bt_l2cap_release_result(h->l2cap, h->output) != 1) return fault(h);
            h->output = 0;
            if (h->output_failed && (!interrupt || (interrupt->state != BT_L2CAP_CLOSED &&
                                                     interrupt->state != BT_L2CAP_DISCONNECTING)))
                return fault(h);
            return 1;
        }
    }

    const struct bt_l2cap_channel *control = channel(h, h->control);
    if (h->incoming && !h->control && (control = channel_for_psm(h, BT_HID_CONTROL_PSM)))
        h->control = control->generation;
    if ((h->control && (!control || control->state == BT_L2CAP_QUARANTINED)) ||
        (h->interrupt && (!interrupt || interrupt->state == BT_L2CAP_QUARANTINED)))
        return fault(h);
    if (h->state == BT_HID_HOST_OPENING) {
        if (!h->incoming && control && control->state == BT_L2CAP_OPEN && !interrupt) {
            int r = bt_l2cap_open(h->l2cap, h->acl, BT_HID_INTERRUPT_PSM, h->deadline, &h->interrupt);
            return r < 0 ? fault(h) : r;
        }
        if (control && control->state == BT_L2CAP_OPEN && interrupt && interrupt->state == BT_L2CAP_OPEN) {
            int r = h->publish(h->context, BT_HID_HOST_CONNECTED, NULL, 0);
            if (r < 0) return fault(h);
            if (r == 1) h->state = BT_HID_HOST_OPEN;
            return r;
        }
    }

    if (h->state != BT_HID_HOST_CLOSING &&
        (h->unplugged || (control && control->state == BT_L2CAP_CLOSED) ||
         (interrupt && interrupt->state == BT_L2CAP_CLOSED))) {
        const uint64_t now = h->l2cap->acl->hci->transport.now;
        if (now > UINT64_MAX - h->l2cap->timeout_us) return fault(h);
        h->deadline = now + h->l2cap->timeout_us;
        h->state = BT_HID_HOST_CLOSING;
    }
    const struct bt_l2cap_pdu *p = received(h);
    if (p && h->state != BT_HID_HOST_OPENING) {
        int r = h->state == BT_HID_HOST_OPEN ? report(h, p) : 1;
        if (r < 0) return fault(h);
        if (r == 1 && bt_l2cap_release_receive(h->l2cap, p->serial) != 1) return fault(h);
        return r;
    }
    if (h->state != BT_HID_HOST_CLOSING) return 0;
    if (h->l2cap->acl->hci->transport.now >= h->deadline) return fault(h);

    int r = h->interrupt ? close_channel(h, &h->interrupt) : close_channel(h, &h->control);
    if (r < 0) return fault(h);
    if (r || h->interrupt || h->control || h->output) return r;
    r = h->publish(h->context, BT_HID_HOST_DISCONNECTED, NULL, 0);
    if (r < 0) return fault(h);
    if (r == 1) h->state = BT_HID_HOST_CLOSED;
    return r;
}

int bt_hid_host_close(struct bt_hid_host *h, uint64_t deadline)
{
    if (!h || (h->state != BT_HID_HOST_OPEN && h->state != BT_HID_HOST_OPENING &&
               h->state != BT_HID_HOST_LISTENING) ||
        deadline <= h->l2cap->acl->hci->transport.now)
        return -1;
    h->deadline = deadline;
    h->state = BT_HID_HOST_CLOSING;
    return 1;
}

int bt_hid_host_output(struct bt_hid_host *h, const uint8_t *report, size_t length,
                       uint8_t *staging, size_t capacity, uint64_t deadline)
{
    if (!h || h->state != BT_HID_HOST_OPEN || !report || !length || !staging ||
        length >= capacity || length > h->output_mtu ||
        !bt_range_disjoint(h, sizeof(*h), staging, length + 1) ||
        !bt_l2cap_storage_disjoint(h->l2cap, staging, length + 1))
        return -1;
    if (h->output) return 0;
    memmove(staging + 1, report, length);
    staging[0] = (HID_DATA << 4) | HID_OUTPUT;
    return bt_l2cap_send(h->l2cap, h->interrupt, staging, length + 1, deadline, &h->output);
}
