/* SPDX-License-Identifier: Apache-2.0 */
#include "bt_hid_host.h"
#include "bt_spp.h"

#include <assert.h>
#include <string.h>

static struct bt_hci hci;
static struct bt_acl acl = {.hci = &hci};
static struct bt_l2cap_channel channels[2];
static struct bt_l2cap l2cap = {.acl = &acl, .channels = channels, .channel_count = 2,
                               .timeout_us = 1000000, .state = BT_L2CAP_ACTIVE};
static unsigned opened, closed, released, received, announced, unplugged, ended, defer;
static uint8_t sent[4];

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
    q->tx[0] = (struct bt_l2cap_pdu){.serial = *serial, .state = BT_L2CAP_COMPLETED};
    return 1;
}

int bt_l2cap_release_result(struct bt_l2cap *q, uint64_t serial)
{
    assert(q == &l2cap && serial == q->tx[0].serial && q->tx[0].state == BT_L2CAP_COMPLETED);
    q->tx[0].state = BT_L2CAP_FREE;
    return 1;
}

int bt_l2cap_release_receive(struct bt_l2cap *q, uint64_t serial)
{
    assert(q == &l2cap && serial == q->rx[0].serial && q->rx[0].state == BT_L2CAP_RECEIVED);
    q->rx[0].state = BT_L2CAP_FREE;
    return 1;
}

int bt_rfcomm_begin(struct bt_rfcomm *q, struct bt_rfcomm_registry *r, const struct bt_sdp *s,
                    unsigned record, unsigned endpoint, uint16_t mtu, uint64_t deadline)
{
    assert(q && r && s && record == 0 && endpoint == 2 && mtu == 48 && deadline == 100u);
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

    discovery.service_uuid = BT_SPP_SERVICE;
    discovery.record[0].endpoints = 3;
    discovery.record[0].endpoint[0] = (struct bt_sdp_endpoint){3, 31};
    discovery.record[0].endpoint[1] = (struct bt_sdp_endpoint){1, 5};
    discovery.record[0].endpoint[2] = (struct bt_sdp_endpoint){3, 5};
    struct bt_rfcomm serial = {0};
    struct bt_rfcomm_registry registry = {0};
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, 100) == 1);
    discovery.record[0].endpoints = 2;
    assert(bt_spp_begin(&serial, &registry, &discovery, 48, 100) == -1);
    return 0;
}
