/*
 * Adapted from Zephyr v4.2.1 avctp.c and avrcp.c.
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright (C) 2024 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sunstone_stack_callbacks.h"
#include "bt_avrcp.h"
#include "bt_classic_memory.h"
#include "a733_range.h"

enum {
    PROFILE = 0x110e,
    AVCTP_RESPONSE = 2,
    AVCTP_INVALID_PROFILE = 1,
    AVCTP_PACKET_TYPE = 0x0c,
    AVCTP_HEADER = 3,
    AVC_HEADER = 3,
    HEADER = AVCTP_HEADER + AVC_HEADER,
    CONTROL = 0,
    STATUS = 1,
    STABLE = 0x0c,
    PANEL = 0x48,
    UNIT = 0xff,
    UNIT_INFO = 0x30,
    SUBUNIT_INFO = 0x31,
    PASS_THROUGH = 0x7c,
    RELEASE = 0x80,
};

static int fail(struct bt_avrcp *q)
{
    q->faulted = 1;
    return -1;
}

static uint64_t now(const struct bt_avrcp *q)
{
    return q->lower->acl->hci->transport.now;
}

static int valid_lower(struct bt_avrcp *q)
{
    if (!q || !q->lower || q->faulted || q->lower->state != BT_L2CAP_ACTIVE)
        return 0;
    if (!q->lower_checked) {
        if (!bt_l2cap_storage_disjoint(q->lower, q, sizeof(*q)) ||
            !bt_acl_lower_disjoint(q->lower->acl, q, sizeof(*q)))
            return 0;
        q->lower_checked = 1;
    }
    return 1;
}

static const struct bt_l2cap_channel *channel(const struct bt_avrcp *q)
{
    for (unsigned i = 0; i < q->lower->channel_count; ++i) {
        const struct bt_l2cap_channel *c = &q->lower->channels[i];
        if (c->state != BT_L2CAP_UNUSED && c->generation == q->channel)
            return c->link == q->link && c->psm == BT_AVRCP_PSM ? c : NULL;
    }
    return NULL;
}

int bt_avrcp_init(struct bt_avrcp *q, struct bt_l2cap *lower, uint64_t response_us,
                 int (*authorize)(void *, uint64_t, uint16_t, unsigned),
                 int (*operate)(void *, enum bt_avrcp_operation, unsigned),
                 void (*completed)(void *, enum bt_avrcp_operation, unsigned, enum bt_avrcp_status),
                 void *context)
{
    if (!q || !lower || q->lower || lower->state != BT_L2CAP_OFF || !authorize ||
        !response_us || (!operate && !completed) || !bt_l2cap_storage_disjoint(lower, q, sizeof(*q)))
        return -1;
    *q = (struct bt_avrcp){.lower = lower, .response_us = response_us, .authorize = authorize,
                          .operate = operate, .completed = completed, .context = context};
    return 1;
}

int bt_avrcp_admit(void *context, uint64_t link, uint16_t psm, unsigned incoming)
{
    struct bt_avrcp *q = context;
    if (!q || !q->lower)
        return -1;
    const int allowed = SS_STACK_LOAD(bt_avrcp.authorize, q->authorize)(q->context, link, psm, incoming);
    if (psm != BT_AVRCP_PSM || allowed != 1)
        return allowed;
    if (!valid_lower(q))
        return -1;
    if (q->channel || q->closing)
        return 0;
    if (!incoming)
        return 1;
    struct bt_l2cap *lower = q->lower;
    if (lower->next_channel == UINT64_MAX || lower->next_cid > UINT16_MAX)
        return 0;
    for (unsigned i = 0; i < lower->channel_count; ++i) {
        if (lower->channels[i].state == BT_L2CAP_UNUSED) {
            q->channel = lower->next_channel;
            q->link = link;
            q->incoming = 1;
            return 1;
        }
    }
    return 0;
}

int bt_avrcp_open(struct bt_avrcp *q, uint64_t link, uint64_t deadline)
{
    if (!valid_lower(q) || q->closing)
        return -1;
    if (q->channel)
        return 0;
    uint64_t id;
    const int result = bt_l2cap_open(q->lower, link, BT_AVRCP_PSM, deadline, &id);
    if (result == 1) {
        q->channel = id;
        q->link = link;
        q->incoming = 0;
    }
    return result;
}

static int media_operation(unsigned operation)
{
    return (operation >= BT_AVRCP_VOLUME_UP && operation <= BT_AVRCP_PAUSE) ||
           (operation >= BT_AVRCP_REWIND && operation <= BT_AVRCP_PREVIOUS);
}

/* Adapted from the Zephyr AVCTP single-packet header and AV/C command codec. */
static void avc_header(uint8_t *p, unsigned transaction, unsigned direction,
                       unsigned ctype, unsigned subunit, unsigned opcode)
{
    p[0] = (uint8_t)(transaction << 4 | direction);
    p[1] = PROFILE >> 8;
    p[2] = (uint8_t)PROFILE;
    p[3] = (uint8_t)ctype;
    p[4] = (uint8_t)subunit;
    p[5] = (uint8_t)opcode;
}

int bt_avrcp_send(struct bt_avrcp *q, enum bt_avrcp_operation operation, unsigned released, uint64_t deadline)
{
    if (!valid_lower(q) || q->closing || !q->completed || !media_operation(operation) ||
        released > 1 || deadline <= now(q))
        return -1;
    if (q->request_by || q->reply_length || q->tx_serial)
        return 0;
    const struct bt_l2cap_channel *c = channel(q);
    if (!c || c->state != BT_L2CAP_OPEN ||
        SS_STACK_LOAD(bt_avrcp.authorize, q->authorize)(q->context, q->link, BT_AVRCP_PSM, q->incoming) != 1)
        return -1;
    uint8_t frame[HEADER + 2];
    const uint8_t operand = (uint8_t)(operation | released << 7);
    avc_header(frame, q->next_label, 0, CONTROL, PANEL, PASS_THROUGH);
    frame[HEADER] = operand;
    frame[HEADER + 1] = 0;
    uint64_t id;
    const int result = bt_l2cap_send(q->lower, q->channel, frame, sizeof(frame), deadline, &id);
    if (result == 1) {
        q->tx_serial = id;
        q->operand = operand;
        q->request_by = deadline;
    }
    return result;
}

static void complete(struct bt_avrcp *q, enum bt_avrcp_status result)
{
    q->request_by = 0;
    q->next_label = (q->next_label + 1) & 0x0f;
    SS_STACK_LOAD(bt_avrcp.completed, q->completed)(q->context, q->operand & (RELEASE - 1), q->operand >> 7, result);
}

static void command(struct bt_avrcp *q, const uint8_t *p, size_t n, unsigned label)
{
    if ((p[1] << 8 | p[2]) != PROFILE) {
        q->reply[0] = (uint8_t)(label << 4 | AVCTP_RESPONSE | AVCTP_INVALID_PROFILE);
        q->reply[1] = p[1];
        q->reply[2] = p[2];
        q->reply_length = AVCTP_HEADER;
        return;
    }
    if (n < HEADER)
        return;
    unsigned result = BT_AVRCP_NOT_IMPLEMENTED;
    unsigned operands = 0;
    uint8_t *out = q->reply + HEADER;
    if (p[3] == CONTROL && p[4] == PANEL && p[5] == PASS_THROUGH && n == HEADER + 2 && !p[7]) {
        const unsigned operation = p[6] & (RELEASE - 1);
        const int handled = q->operate && media_operation(operation) ?
            SS_STACK_LOAD(bt_avrcp.operate, q->operate)(q->context, operation, p[6] >> 7) : 0;
        result = handled > 0 ? BT_AVRCP_ACCEPTED :
                 handled < 0 ? BT_AVRCP_REJECTED : BT_AVRCP_NOT_IMPLEMENTED;
        operands = 2;
        out[0] = p[6];
        out[1] = 0;
    }
    if (p[3] == STATUS && p[4] == UNIT && (p[5] == UNIT_INFO || p[5] == SUBUNIT_INFO) && n == HEADER + 5) {
        result = STABLE;
        operands = 5;
        out[0] = 7;
        out[1] = PANEL;
        /* No Bluetooth company ID assigned to this implementation. */
        out[2] = out[3] = out[4] = 0xff;
    }
    avc_header(q->reply, label, AVCTP_RESPONSE, result, p[4], p[5]);
    q->reply_length = (uint8_t)(HEADER + operands);
}

static void receive(struct bt_avrcp *q, const uint8_t *p, size_t n)
{
    if (n < AVCTP_HEADER || (p[0] & AVCTP_PACKET_TYPE))
        return;
    const unsigned label = p[0] >> 4;
    if (!(p[0] & AVCTP_RESPONSE)) {
        if (p[0] & AVCTP_INVALID_PROFILE)
            return;
        command(q, p, n, label);
        if (q->reply_length)
            q->reply_by = a733_deadline_after_saturating(now(q), q->response_us);
        return;
    }
    if (!q->request_by || label != q->next_label || (p[1] << 8 | p[2]) != PROFILE)
        return;
    if ((p[0] & AVCTP_INVALID_PROFILE) && n == AVCTP_HEADER) {
        complete(q, BT_AVRCP_NOT_IMPLEMENTED);
        return;
    }
    if ((p[0] & AVCTP_INVALID_PROFILE) || n != HEADER + 2 || p[4] != PANEL ||
        p[5] != PASS_THROUGH || p[6] != q->operand || p[7])
        return;
    if (p[3] == BT_AVRCP_ACCEPTED || p[3] == BT_AVRCP_REJECTED || p[3] == BT_AVRCP_NOT_IMPLEMENTED)
        complete(q, p[3]);
}

static const struct bt_l2cap_pdu *oldest_input(const struct bt_avrcp *q)
{
    const struct bt_l2cap_pdu *oldest = NULL;
    for (unsigned i = 0; i < BT_L2CAP_PDUS; ++i) {
        const struct bt_l2cap_pdu *p = &q->lower->rx[i];
        if (p->state == BT_L2CAP_RECEIVED && p->channel == q->channel &&
            (!oldest || p->serial < oldest->serial))
            oldest = p;
    }
    return oldest;
}

static int retire(struct bt_avrcp *q, unsigned closed)
{
    if (!q->tx_serial)
        return 1;
    const struct bt_l2cap_pdu *tx = bt_l2cap_tx_pdus_const(q->lower);
    const unsigned tx_count = bt_l2cap_tx_count(q->lower);
    for (unsigned i = 0; i < tx_count; ++i) {
        const struct bt_l2cap_pdu *p = &tx[i];
        if (p->state == BT_L2CAP_FREE || p->serial != q->tx_serial)
            continue;
        if (p->channel != q->channel || (p->state == BT_L2CAP_FAILED && (!closed || p->leases)))
            return fail(q);
        if (p->state == BT_L2CAP_COMPLETED || p->state == BT_L2CAP_FAILED) {
            if (bt_l2cap_release_result(q->lower, p->serial) != 1)
                return fail(q);
            q->tx_serial = 0;
        }
        return 1;
    }
    return fail(q);
}

int bt_avrcp_close(struct bt_avrcp *q, uint64_t deadline)
{
    if (!valid_lower(q) || q->closing || deadline <= now(q))
        return -1;
    q->closing = 1;
    q->close_by = deadline;
    q->reply_length = 0;
    q->reply_by = 0;
    return 1;
}

int bt_avrcp_pump(struct bt_avrcp *q)
{
    if (!valid_lower(q))
        return -1;
    if (!q->channel)
        return !q->closing;
    const struct bt_l2cap_channel *c = channel(q);
    if (!c || c->state == BT_L2CAP_QUARANTINED)
        return fail(q);
    const unsigned closed = c->state == BT_L2CAP_CLOSED;
    if (retire(q, closed) != 1)
        return -1;
    const struct bt_l2cap_pdu *input = oldest_input(q);
    if (closed) {
        if (input && bt_l2cap_release_receive(q->lower, input->serial) != 1)
            return fail(q);
        const int released = bt_l2cap_release_channel(q->lower, q->channel);
        if (released < 0)
            return fail(q);
        if (released == 1) {
            q->channel = q->link = 0;
            q->reply_length = 0;
            q->reply_by = 0;
            if (q->request_by)
                complete(q, BT_AVRCP_DISCONNECTED);
        }
        return q->channel || !q->closing;
    }
    const uint64_t at = now(q);
    if (q->closing) {
        if (at >= q->close_by)
            return fail(q);
        if (c->state == BT_L2CAP_OPEN && !q->tx_serial && bt_l2cap_close(q->lower, q->channel, q->close_by) < 0)
            return fail(q);
        return 1;
    }
    if (SS_STACK_LOAD(bt_avrcp.authorize, q->authorize)(q->context, q->link, BT_AVRCP_PSM, q->incoming) != 1 || (q->reply_by && at >= q->reply_by))
        return fail(q);
    if (q->request_by && at >= q->request_by) {
        complete(q, BT_AVRCP_TIMED_OUT);
        /* An expired label cannot be reused on this channel. */
        return bt_avrcp_close(q, a733_deadline_after_saturating(at, q->response_us));
    }
    if (c->state != BT_L2CAP_OPEN)
        return 1;
    if (input && !q->reply_length) {
        if (input->length >= 4)
            receive(q, input->bytes + 4, input->length - 4);
        if (bt_l2cap_release_receive(q->lower, input->serial) != 1)
            return fail(q);
    }
    if (q->reply_length && !q->tx_serial) {
        uint64_t id;
        const int result = bt_l2cap_send(q->lower, q->channel, q->reply, q->reply_length,
                                         q->reply_by, &id);
        if (result < 0)
            return fail(q);
        if (result == 1) {
            q->tx_serial = id;
            q->reply_length = 0;
            q->reply_by = 0;
        }
    }
    return 1;
}

uint64_t bt_avrcp_deadline(const struct bt_avrcp *q, uint64_t until)
{
    if (!q || q->faulted)
        return until;
    if (q->channel && q->closing)
        return q->close_by < until ? q->close_by : until;
    if (q->request_by && q->request_by < until)
        until = q->request_by;
    if (q->reply_by && q->reply_by < until)
        until = q->reply_by;
    return until;
}
