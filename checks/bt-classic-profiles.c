/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_hid_host.h"
#include "bt_classic_inquiry.h"
#include "bt_spp.h"

#include <assert.h>
#include <string.h>

static struct bt_hci hci;
static struct bt_acl acl = {.hci = &hci};
static struct bt_l2cap_channel channels[3];
static struct bt_l2cap l2cap = {.acl = &acl, .channels = channels, .channel_count = 3,
                               .timeout_us = 1000000, .state = BT_L2CAP_ACTIVE};
static unsigned opened, closed, released, received, announced, unplugged, ended, defer;
static uint16_t expected_n1 = 48, expected_receive_mtu;
static unsigned expected_tx_slots;
static struct bt_rfcomm_rx_slot spp_receive[8];
static struct bt_rfcomm_buffer spp_transmit[12];
static uint8_t sent[4];
static unsigned send_state = BT_L2CAP_COMPLETED;

static const uint64_t link = 9;
static const uint8_t descriptor[] = {0x05, 0x01, 0x09, 0x06};

const struct bt_sdp_record *bt_sdp_record(const struct bt_sdp *sdp, unsigned i)
{
    return sdp && sdp->status == BT_SDP_COMPLETE && i < sdp->records ? &sdp->record[i] : NULL;
}

const struct bt_sdp_attribute *bt_sdp_attribute(const struct bt_sdp *sdp, unsigned index, uint16_t id)
{
    const struct bt_sdp_record *record = bt_sdp_record(sdp, index);
    if (record) {
        for (unsigned i = 0; i < record->attributes; ++i)
            if (sdp->attribute[i].id == id) return &sdp->attribute[i];
    }
    return NULL;
}

int bt_l2cap_storage_disjoint(const struct bt_l2cap *q, const void *p, size_t n)
{
    assert(q == &l2cap && p && n);
    return 1;
}

int bt_l2cap_open(struct bt_l2cap *q, uint64_t owner, uint16_t psm, uint64_t deadline,
                  uint64_t *id)
{
    assert(q == &l2cap && owner == link && deadline > hci.transport.now && opened < 2);
    assert(psm == (opened ? 0x13 : 0x11));
    if (opened) assert(channels[0].state == BT_L2CAP_OPEN);
    *id = opened + 1;
    channels[opened++] = (struct bt_l2cap_channel){.generation = *id, .link = owner,
        .psm = psm, .state = BT_L2CAP_CONNECTING};
    return 1;
}

int bt_l2cap_close(struct bt_l2cap *q, uint64_t id, uint64_t deadline)
{
    assert(q == &l2cap && deadline > hci.transport.now);
    assert(id == 2 - closed++ && channels[id - 1].state == BT_L2CAP_OPEN);
    channels[id - 1].state = BT_L2CAP_CLOSED;
    return 1;
}

int bt_l2cap_release_channel(struct bt_l2cap *q, uint64_t id)
{
    assert(q == &l2cap && id == 2 - released++ && channels[id - 1].state == BT_L2CAP_CLOSED);
    channels[id - 1] = (struct bt_l2cap_channel){0};
    return 1;
}

int bt_l2cap_send(struct bt_l2cap *q, uint64_t id, const uint8_t *p, size_t n,
                  uint64_t deadline, uint64_t *serial)
{
    assert(q == &l2cap && id == 2 && deadline > hci.transport.now && n <= sizeof(sent));
    memcpy(sent, p, n);
    *serial = 9;
    q->tx[0] = (struct bt_l2cap_pdu){.serial = *serial, .state = send_state};
    return 1;
}

int bt_l2cap_release_result(struct bt_l2cap *q, uint64_t serial)
{
    assert(q == &l2cap && serial == q->tx[0].serial && q->tx[0].state == send_state);
    q->tx[0].state = BT_L2CAP_FREE;
    return 1;
}

int bt_l2cap_release_receive(struct bt_l2cap *q, uint64_t serial)
{
    assert(q == &l2cap && serial == q->rx[0].serial && q->rx[0].state == BT_L2CAP_RECEIVED);
    q->rx[0].state = BT_L2CAP_FREE;
    return 1;
}

int bt_rfcomm_begin_with_buffers(struct bt_rfcomm *q, struct bt_rfcomm_registry *r, const struct bt_sdp *s,
                                 unsigned record, unsigned endpoint, uint16_t mtu, uint16_t receive_mtu,
                                 struct bt_rfcomm_rx_slot *receive, unsigned receive_count,
                                 struct bt_rfcomm_buffer *transmit, unsigned transmit_count, uint64_t deadline)
{
    assert(q && r && s && record == 0 && endpoint == 2 && mtu == expected_n1 &&
           receive_mtu == expected_receive_mtu && receive == spp_receive && receive_count == 8 &&
           transmit == (expected_tx_slots ? spp_transmit : NULL) && transmit_count == expected_tx_slots &&
           deadline == 100u);
    return 1;
}

static int publish(void *context, enum bt_hid_host_event type, const uint8_t *bytes, size_t n)
{
    assert(context == &hci);
    if (type == BT_HID_HOST_REPORT) {
        assert(n == 2 && bytes[0] == 1 && bytes[1] == 7);
        if (defer) return 0;
        ++received;
    } else {
        assert(!bytes && !n);
        if (type == BT_HID_HOST_CONNECTED) ++announced;
        if (type == BT_HID_HOST_UNPLUG) ++unplugged;
        if (type == BT_HID_HOST_DISCONNECTED) ++ended;
    }
    return 1;
}

static void put(struct bt_sdp *s, unsigned index, uint16_t id, const uint8_t *p, size_t n)
{
    s->attribute[index] = (struct bt_sdp_attribute){id, s->length, n};
    memcpy(s->bytes + s->length, p, n);
    s->length += n;
    ++s->record[0].attributes;
}

static void input(struct bt_hid_host *host, unsigned channel, unsigned transaction, size_t n)
{
    l2cap.rx[0] = (struct bt_l2cap_pdu){.channel = channel, .serial = 7, .length = 4 + n,
        .state = BT_L2CAP_RECEIVED, .bytes = {0, 0, 0, 0, transaction, 1, 7}};
    assert(bt_hid_host_pump(host) == (defer ? 0 : 1));
}

static unsigned command;
static const uint8_t token[] = {0x12, 0x34, 0x56, 0x78};

int bt_hci_request(struct bt_hci *controller, uint16_t op, const uint8_t *p,
                   size_t bytes, uint64_t deadline)
{
    assert(controller == &hci && deadline == 2000000);
    if (op == 0x0c45) assert(bytes == 1 && p[0] == 2);
    else if (op == 0x0401) assert(bytes == 5 && !memcmp(p, "\x33\x8b\x9e\x01\x00", 5));
    else assert(op == 0x0402 && !bytes);
    command = op;
    ++controller->command_tag;
    return 1;
}

static int inquiry_record(struct bt_classic_inquiry *q, const uint8_t *p, size_t length)
{
    const struct bt_h4_record packet = {.type = 4, .length = length, .tag = hci.command_tag,
        .storage = {.bytes = (uint8_t *)p, .capacity = length}};
    return bt_classic_inquiry_record(q, &packet);
}

static void inquiry_checks(void)
{
    uint8_t uuid[16] = {0};
    memcpy(uuid, token, sizeof(token));
    struct bt_classic_inquiry inquiry = {0};
    assert(bt_classic_inquiry_init(&inquiry, &hci, uuid, 0, 2000000) == -1);
    assert(bt_classic_inquiry_init(&inquiry, &hci, uuid, 1, 2000000) == 1);
    assert(bt_classic_inquiry_pump(&inquiry) == 1 && command == 0x0c45);
    assert(inquiry_record(&inquiry, (const uint8_t[]){0x0e, 4, 1, 0x45, 0x0c, 0}, 6) == 1);
    assert(bt_classic_inquiry_pump(&inquiry) == 1 && command == 0x0401);
    assert(inquiry_record(&inquiry, (const uint8_t[]){0x0f, 4, 0, 1, 1, 4}, 6) == 1);

    uint8_t extended[257] = {0x2f, 255, 1, 1, 2, 3, 4, 5, 6, 1, 0, 0, 0, 0, 0x34, 0x12, (uint8_t)-70};
    extended[17] = 17;
    extended[18] = 0x07; /* Complete List of 128-bit Service Class UUIDs. */
    memcpy(extended + 19, uuid, sizeof(uuid));
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1);
    assert(inquiry.matched && inquiry.peer.page_scan_mode == 1 && inquiry.peer.clock_offset == 0x9234);
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1 && inquiry.matched);
    /* Several devices answer: the strongest signal is the peer, whatever the order. */
    extended[3] = 9; extended[16] = (uint8_t)-71;
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1 && inquiry.peer.address[0] == 1);
    extended[3] = 7; extended[16] = (uint8_t)-40;
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1 && inquiry.matched && inquiry.peer.address[0] == 7);
    extended[3] = 9; extended[16] = (uint8_t)-41;
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1 && inquiry.peer.address[0] == 7);

    /* A headset lists Hands-Free (0x111e) after its other 16-bit services; the request names its 128-bit form. */
    static const uint8_t hands_free[16] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0, 0, 0x80, 0, 0x10, 0, 0, 0x1e, 0x11, 0, 0};
    struct bt_classic_inquiry headset = {.hci = &hci, .state = BT_CLASSIC_INQUIRY_ACTIVE};
    memcpy(headset.uuid, hands_free, sizeof(hands_free));
    uint8_t report[257] = {0x2f, 255, 1, 1, 2, 3, 4, 5, 6, 1, 0, 0, 0, 0, 0x34, 0x12};
    memcpy(report + 17, (const uint8_t[]){3, 0x09, 'h', 's', 5, 0x03, 0x0b, 0x11, 0x0e, 0x11}, 10);
    assert(inquiry_record(&headset, report, sizeof(report)) == 1 && !headset.matched && headset.uuid_reports == 1);
    memcpy(report + 25, (const uint8_t[]){0x1e, 0x11}, 2);
    assert(inquiry_record(&headset, report, sizeof(report)) == 1 && headset.matched && headset.uuid_reports == 2);
    memcpy(report + 21, (const uint8_t[]){5, 0x05, 0x1e, 0x11, 0, 0}, 6);
    assert(inquiry_record(&headset, report, sizeof(report)) == 1 && headset.matched && headset.uuid_reports == 3);
    report[25] = 1; /* Another 32-bit service with the same low half. */
    headset.matched = 0;
    assert(inquiry_record(&headset, report, sizeof(report)) == 1 && !headset.matched);

    bt_classic_inquiry_stop(&inquiry);
    assert(bt_classic_inquiry_pump(&inquiry) == 1 && command == 0x0402);
    assert(inquiry_record(&inquiry, (const uint8_t[]){0x0e, 4, 1, 2, 4, 0x0c}, 6) == 1);
    assert(inquiry.state == BT_CLASSIC_INQUIRY_CANCEL && bt_classic_inquiry_pump(&inquiry) == 0);
    assert(inquiry_record(&inquiry, (const uint8_t[]){1, 1, 0}, 3) == 1);
    assert(inquiry.state == BT_CLASSIC_INQUIRY_DONE);
}

int main(void)
{
    static const uint8_t control[] = {0x35,13, 0x35,6, 0x19,1,0, 9,0,0x11, 0x35,3, 0x19,0,0x11};
    static const uint8_t interrupt[] = {0x35,15, 0x35,13, 0x35,6, 0x19,1,0, 9,0,0x13, 0x35,3, 0x19,0,0x11};
    static const uint8_t descriptors[] = {0x35,10, 0x35,8, 8,0x22, 0x25,4, 0x05,0x01,0x09,0x06};
    struct bt_sdp discovery = {.l2cap = &l2cap, .link = link, .service_uuid = BT_HID_SERVICE,
        .records = 1, .status = BT_SDP_COMPLETE, .record = {{.matches_class = 1}}};
    put(&discovery, 0, 4, control, sizeof(control));
    put(&discovery, 1, 0x000d, interrupt, sizeof(interrupt));
    put(&discovery, 2, 0x0206, descriptors, sizeof(descriptors));

    const uint8_t *bytes;
    size_t size;
    assert(bt_hid_host_descriptor(&discovery, 0, &bytes, &size) == 1);
    assert(size == sizeof(descriptor) && !memcmp(bytes, descriptor, size));
    --discovery.length;
    assert(bt_hid_host_descriptor(&discovery, 0, &bytes, &size) == 0);
    ++discovery.length;
    discovery.bytes[sizeof(control) + 11] = 0x11;
    assert(bt_hid_host_descriptor(&discovery, 0, &bytes, &size) == 0);
    discovery.bytes[sizeof(control) + 11] = 0x13;

    struct bt_hid_host host = {0};
    assert(bt_hid_host_begin(&host, &discovery, 0, 1000000, publish, &hci) == 1);
    assert(bt_hid_host_pump(&host) == 0 && opened == 1);
    channels[0].state = BT_L2CAP_OPEN;
    assert(bt_hid_host_pump(&host) == 1 && opened == 2);
    channels[1].state = BT_L2CAP_OPEN;
    assert(bt_hid_host_pump(&host) == 1 && announced == 1);

    defer = 1;
    input(&host, 2, 0xa1, 3);
    assert(!received && l2cap.rx[0].state == BT_L2CAP_RECEIVED);
    defer = 0;
    assert(bt_hid_host_pump(&host) == 1 && received == 1);
    input(&host, 1, 0xa1, 3);
    input(&host, 2, 0xa2, 3);
    assert(received == 1 && l2cap.rx[0].state == BT_L2CAP_FREE);

    uint8_t staging[4];
    assert(bt_hid_host_output(&host, (const uint8_t[]){1, 2}, 2, staging, sizeof(staging), 100) == 1);
    assert(sent[0] == 0xa2 && sent[1] == 1 && sent[2] == 2 && host.output == 9);
    assert(bt_hid_host_pump(&host) == 1 && !host.output);
    input(&host, 1, 0x15, 1);
    assert(unplugged == 1);
    while (bt_hid_host_pump(&host) == 1) {}
    assert(host.state == BT_HID_HOST_CLOSED && closed == 2 && released == 2 && ended == 1);

    host = (struct bt_hid_host){0};
    assert(bt_hid_host_listen(&host, &l2cap, link, 1000000, publish, &hci) == 1);
    channels[2] = (struct bt_l2cap_channel){.generation = 3, .link = link + 1,
        .psm = BT_HID_CONTROL_PSM, .state = BT_L2CAP_OPEN};
    assert(bt_hid_host_admit(&host, link + 1, BT_HID_CONTROL_PSM) == 0);
    assert(bt_hid_host_admit(&host, link, BT_HID_INTERRUPT_PSM) == 0);
    assert(bt_hid_host_admit(&host, link, 3) == 0);
    assert(bt_hid_host_admit(&host, link, BT_HID_CONTROL_PSM) == 1);
    channels[0] = (struct bt_l2cap_channel){.generation = 1, .link = link,
        .psm = BT_HID_CONTROL_PSM, .state = BT_L2CAP_CONFIGURING};
    assert(bt_hid_host_admit(&host, link, BT_HID_CONTROL_PSM) == 0);
    assert(bt_hid_host_admit(&host, link, BT_HID_INTERRUPT_PSM) == 1);
    channels[0].state = BT_L2CAP_OPEN;
    channels[1] = (struct bt_l2cap_channel){.generation = 2, .link = link,
        .psm = BT_HID_INTERRUPT_PSM, .state = BT_L2CAP_OPEN};
    assert(bt_hid_host_admit(&host, link, BT_HID_INTERRUPT_PSM) == 0);
    defer = 1;
    input(&host, 2, 0xa1, 3);
    assert(l2cap.rx[0].state == BT_L2CAP_RECEIVED && !host.control && !host.interrupt);
    assert(announced == 1 && received == 1 && opened == 2);
    --discovery.length;
    assert(bt_hid_host_begin(&host, &discovery, 0, 1000000, publish, &hci) == -1);
    ++discovery.length;
    assert(bt_hid_host_begin(&host, &discovery, 0, 1000000, publish, &hci) == 1);
    defer = 0;
    assert(bt_hid_host_pump(&host) == 1 && announced == 2 && received == 1 && opened == 2);
    assert(host.control == 1 && host.interrupt == 2);
    assert(bt_hid_host_pump(&host) == 1 && received == 2);
    closed = released = 0;
    assert(bt_hid_host_close(&host, 1000000) == 1);
    assert(!bt_hid_host_admit(&host, link, BT_HID_CONTROL_PSM));
    while (bt_hid_host_pump(&host) == 1) {}
    assert(host.state == BT_HID_HOST_CLOSED && closed == 2 && released == 2 && ended == 2);
    assert(channels[2].state == BT_L2CAP_OPEN);

    host = (struct bt_hid_host){0};
    assert(bt_hid_host_listen(&host, &l2cap, link, 1000000, publish, &hci) == 1);
    channels[0] = (struct bt_l2cap_channel){.generation = 1, .link = link,
        .psm = BT_HID_CONTROL_PSM, .state = BT_L2CAP_OPEN};
    closed = released = 1; /* Only control was attached. */
    assert(bt_hid_host_close(&host, 1000000) == 1);
    while (bt_hid_host_pump(&host) == 1) {}
    assert(host.state == BT_HID_HOST_CLOSED && closed == 2 && released == 2 && ended == 3);
    assert(announced == 2 && received == 2);

    /* The link ends with a report under way: its result is a failure, and the host still closes. */
    host = (struct bt_hid_host){0};
    opened = closed = released = 0;
    discovery.service_uuid = BT_HID_SERVICE;
    assert(bt_hid_host_begin(&host, &discovery, 0, 1000000, publish, &hci) == 1);
    channels[0].state = BT_L2CAP_OPEN;
    assert(bt_hid_host_pump(&host) == 1);
    channels[1].state = BT_L2CAP_OPEN;
    assert(bt_hid_host_pump(&host) == 1 && host.state == BT_HID_HOST_OPEN);
    send_state = BT_L2CAP_FAILED;
    assert(bt_hid_host_output(&host, (const uint8_t[]){1, 2}, 2, staging, sizeof(staging), 100) == 1);
    channels[0].state = channels[1].state = BT_L2CAP_CLOSED;
    while (bt_hid_host_pump(&host) == 1) {}
    assert(host.state == BT_HID_HOST_CLOSED && !host.output && !closed && released == 2);

    discovery.service_uuid = BT_SPP_SERVICE;
    discovery.record[0].endpoints = 3;
    discovery.record[0].endpoint[0] = (struct bt_sdp_endpoint){3, 31};
    discovery.record[0].endpoint[1] = (struct bt_sdp_endpoint){1, 5};
    discovery.record[0].endpoint[2] = (struct bt_sdp_endpoint){3, 5};
    struct bt_rfcomm serial = {0};
    struct bt_rfcomm_registry registry = {.l2cap = &l2cap};
    acl.capacity = 6;
    expected_tx_slots = 0;
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, spp_receive, 8, NULL, 0, 100) == 1);
    /* Declared transmit window larger than 4 (12) is capped by controller ACL buffers (6, then 9). */
    expected_tx_slots = 6;
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, spp_receive, 8, spp_transmit, 12, 100) == 1);
    acl.capacity = 9;
    expected_tx_slots = 9;
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, spp_receive, 8, spp_transmit, 12, 100) == 1);
    expected_tx_slots = 4;
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, spp_receive, 8, spp_transmit, 4, 100) == 1);
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, spp_receive, 8, spp_transmit, 0, 100) == -1);
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, spp_receive, 8, NULL, 4, 100) == -1);
    expected_tx_slots = 9;
    struct bt_h4_record records[2] = {
        {.storage.capacity = 1025}, {.storage.capacity = 1025}
    };
    hci.transport.records = records;
    hci.transport.count = 2;
    l2cap.local_mtu = 672;
    acl.mtu = 1021;
    expected_n1 = 1019;
    expected_receive_mtu = 1017;
    assert(bt_spp_begin(&serial, &registry, &discovery, expected_n1, spp_receive, 8, spp_transmit, 12, 100) == 1);
    records[1].storage.capacity = 900;
    expected_receive_mtu = 892;
    assert(bt_spp_begin(&serial, &registry, &discovery, expected_n1, spp_receive, 8, spp_transmit, 12, 100) == 1);
    expected_n1 = 700;
    expected_receive_mtu = 705;
    assert(bt_spp_begin(&serial, &registry, &discovery, expected_n1, spp_receive, 8, spp_transmit, 12, 100) == 1);
    acl.mtu = 128;
    expected_receive_mtu = 0;
    assert(bt_spp_begin(&serial, &registry, &discovery, expected_n1, spp_receive, 8, spp_transmit, 12, 100) == 1);
    acl.mtu = 1100;
    records[0].storage.capacity = records[1].storage.capacity = 1104;
    expected_n1 = 1019;
    expected_receive_mtu = 1024;
    assert(bt_spp_begin(&serial, &registry, &discovery, expected_n1, spp_receive, 8, spp_transmit, 12, 100) == 1);
    hci.transport.records = NULL;
    hci.transport.count = 0;
    discovery.record[0].endpoints = 2;
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, spp_receive, 8, spp_transmit, 12, 100) == -1);
    inquiry_checks();
    return 0;
}
