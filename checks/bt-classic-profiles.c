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
        .psm = psm, .state = BT_L2CAP_CONNECTING, .remote_mtu = SS_CLASSIC_L2CAP_MTU};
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
static uint8_t command_params[16];
static size_t command_length;
static uint64_t expected_deadline = 20000000;
static const uint8_t token[] = {0x12, 0x34, 0x56, 0x78};

int bt_hci_request(struct bt_hci *controller, uint16_t op, const uint8_t *p,
                   size_t bytes, uint64_t deadline)
{
    assert(controller == &hci && deadline == expected_deadline);
    if (op == 0x0c45) assert(bytes == 1 && p[0] == 2);
    else if (op == 0x0401) assert(bytes == 5 && !memcmp(p, "\x33\x8b\x9e\x01\x00", 5));
    else if (op == 0x0402) assert(!bytes);
    else if (op == 0x0419) assert(bytes == 10 && p[7] == 0);
    else assert(op == 0x041a && bytes == 6);
    command = op;
    command_length = bytes;
    if (bytes) memcpy(command_params, p, bytes);
    ++controller->command_tag;
    return 1;
}

static int inquiry_record(struct bt_classic_inquiry *q, const uint8_t *p, size_t length)
{
    const struct bt_h4_record packet = {.type = 4, .length = length, .tag = hci.command_tag,
        .storage = {.bytes = (uint8_t *)p, .capacity = length}};
    return bt_classic_inquiry_record(q, &packet);
}

static void inquiry_start(struct bt_classic_inquiry *q, const struct bt_classic_inquiry_config *cfg)
{
    memset(q, 0, sizeof(*q));
    assert(bt_classic_inquiry_init(q, &hci, cfg, expected_deadline) == 1);
    assert(bt_classic_inquiry_pump(q) == 1 && command == 0x0c45);
    assert(inquiry_record(q, (const uint8_t[]){0x0e, 4, 1, 0x45, 0x0c, 0}, 6) == 1);
    assert(bt_classic_inquiry_pump(q) == 1 && command == 0x0401);
    assert(inquiry_record(q, (const uint8_t[]){0x0f, 4, 0, 1, 1, 4}, 6) == 1);
    assert(q->state == BT_CLASSIC_INQUIRY_ACTIVE);
}

static void inquiry_checks(void)
{
    uint8_t uuid[16] = {0};
    memcpy(uuid, token, sizeof(token));
    struct bt_classic_inquiry inquiry = {0};
    struct bt_classic_inquiry_config cfg = {.periods = 0, .filter = BT_CLASSIC_INQUIRY_FILTER_UUID};
    memcpy(cfg.uuid, uuid, sizeof(uuid));
    assert(bt_classic_inquiry_init(&inquiry, &hci, &cfg, 2000000) == -1);
    cfg.periods = 1;
    cfg.class_mask = 0x001f00u;
    cfg.class_value = 0x000400u;
    /* Invalid class filter mask/value and filter-all without criteria are rejected. */
    struct bt_classic_inquiry_config bad = {.periods = 1, .filter = BT_CLASSIC_INQUIRY_FILTER_ALL};
    assert(bt_classic_inquiry_init(&inquiry, &hci, &bad, 2000000) == -1);
    bad.filter = BT_CLASSIC_INQUIRY_FILTER_CLASS;
    bad.class_mask = 0;
    assert(bt_classic_inquiry_init(&inquiry, &hci, &bad, 2000000) == -1);
    bad.class_mask = 0x001f00u;
    bad.class_value = 0x002400u;
    assert(bt_classic_inquiry_init(&inquiry, &hci, &bad, 2000000) == -1);

    /* UUID-only filter, deduplication, RSSI improvements, and EIR names (shortened, complete, max-length). */
    cfg.filter = BT_CLASSIC_INQUIRY_FILTER_UUID;
    inquiry_start(&inquiry, &cfg);

    uint8_t extended[257] = {0x2f, 255, 1, 1, 0, 0, 0, 0, 2, 1, 0, 0x04, 0x04, 0x20, 0x34, 0x12, (uint8_t)-70};
    extended[17] = 17;
    extended[18] = 0x07; /* Complete List of 128-bit Service Class UUIDs. */
    memcpy(extended + 19, uuid, sizeof(uuid));
    extended[35] = 8;
    extended[36] = 0x08; /* Shortened Local Name: "Example" */
    memcpy(extended + 37, "Example", 7);
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1);
    const struct bt_classic_inquiry_device *dev = bt_classic_inquiry_next(&inquiry);
    assert(dev && dev->peer.address[0] == 1 && dev->peer.page_scan_mode == 1 && dev->peer.clock_offset == 0x9234);
    assert(dev->rssi == -70 && dev->flags == (BT_CLASSIC_INQUIRY_UUID | BT_CLASSIC_INQUIRY_RSSI |
                                              BT_CLASSIC_INQUIRY_NAME | BT_CLASSIC_INQUIRY_SHORT_NAME));
    assert(dev->name_length == 7 && !memcmp(dev->name, "Example", 7));
    assert(bt_classic_inquiry_ack(&inquiry, dev) == 1 && !bt_classic_inquiry_next(&inquiry));

    /* Identical or weaker duplicate is suppressed. */
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1 && !bt_classic_inquiry_next(&inquiry));
    extended[16] = (uint8_t)-75;
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1 && !bt_classic_inquiry_next(&inquiry));

    /* Invalid UTF-8 cannot replace a device's display name. */
    extended[36] = 0x09;
    extended[37] = 0xc0;
    extended[38] = 0xaf;
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1 && !bt_classic_inquiry_next(&inquiry));

    /* Stronger RSSI updates and republishes the same device without duplicating it. */
    extended[16] = (uint8_t)-50;
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1);
    dev = bt_classic_inquiry_next(&inquiry);
    assert(dev && inquiry.count == 1 && dev->rssi == -50);
    assert(dev->name_length == 7 && !memcmp(dev->name, "Example", 7));
    assert(bt_classic_inquiry_ack(&inquiry, dev) == 1 && !bt_classic_inquiry_next(&inquiry));

    /* Complete Local Name (0x09) replaces Shortened Local Name (0x08) and clears SHORT_NAME. */
    extended[35] = 19;
    extended[36] = 0x09;
    memcpy(extended + 37, "Example Headphones", 18);
    assert(inquiry_record(&inquiry, extended, sizeof(extended)) == 1);
    dev = bt_classic_inquiry_next(&inquiry);
    assert(dev && inquiry.count == 1 && dev->name_length == 18 && !memcmp(dev->name, "Example Headphones", 18));
    assert((dev->flags & (BT_CLASSIC_INQUIRY_NAME | BT_CLASSIC_INQUIRY_SHORT_NAME)) == BT_CLASSIC_INQUIRY_NAME);
    assert(bt_classic_inquiry_ack(&inquiry, dev) == 1 && !bt_classic_inquiry_next(&inquiry));

    /* Maximum-length EIR Complete Local Name (238 non-NUL bytes) with no NUL terminator. */
    struct bt_classic_inquiry max_eir = {0};
    struct bt_classic_inquiry_config all_cfg = {.periods = 1, .filter = 0};
    inquiry_start(&max_eir, &all_cfg);
    uint8_t full[257] = {0x2f, 255, 1, 2, 0, 0, 0, 0, 2, 1, 0, 0x04, 0x04, 0x20, 0x10, 0x00, (uint8_t)-42};
    full[17] = 239;
    full[18] = 0x09;
    memset(full + 19, 'A', 238);
    assert(inquiry_record(&max_eir, full, sizeof(full)) == 1);
    dev = bt_classic_inquiry_next(&max_eir);
    assert(dev && dev->name_length == 238 && dev->name[0] == 'A' && dev->name[237] == 'A');
    assert(bt_classic_inquiry_ack(&max_eir, dev) == 1);

    /* Cancel during inquiry, including cancel-raced-with-complete (0x0c). */
    bt_classic_inquiry_stop(&inquiry);
    assert(bt_classic_inquiry_pump(&inquiry) == 1 && command == 0x0402);
    assert(inquiry_record(&inquiry, (const uint8_t[]){0x0e, 4, 1, 2, 4, 0x0c}, 6) == 1);
    assert(inquiry.state == BT_CLASSIC_INQUIRY_CANCEL && bt_classic_inquiry_pump(&inquiry) == 0);
    assert(inquiry_record(&inquiry, (const uint8_t[]){1, 1, 0}, 3) == 1);
    assert(inquiry.state == BT_CLASSIC_INQUIRY_DONE);

    /* Headphones filter: UUID (Hands-Free 0x111e) OR Class of Device (Major Audio/Video 0x000400),
     * plus Remote Name Request after inquiry ends. */
    static const uint8_t hands_free[16] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0, 0, 0x80, 0, 0x10, 0, 0, 0x1e, 0x11, 0, 0};
    struct bt_classic_inquiry headset = {0};
    struct bt_classic_inquiry_config hp_cfg = {
        .periods = 1,
        .filter = BT_CLASSIC_INQUIRY_FILTER_UUID | BT_CLASSIC_INQUIRY_FILTER_CLASS,
        .resolve_names = 1,
        .class_mask = 0x001f00u,
        .class_value = 0x000400u,
    };
    memcpy(hp_cfg.uuid, hands_free, sizeof(hands_free));
    inquiry_start(&headset, &hp_cfg);

    /* 1. Nearby phone (Major Phone 0x000200, no Hands-Free UUID): filtered out. */
    uint8_t report[257] = {0x2f, 255, 1, 9, 0, 0, 0, 0, 2, 1, 0, 0x0c, 0x02, 0x5a, 0x34, 0x12, (uint8_t)-30};
    memcpy(report + 17, (const uint8_t[]){3, 0x09, 'p', 'h', 5, 0x03, 0x0b, 0x11, 0x0e, 0x11}, 10);
    assert(inquiry_record(&headset, report, sizeof(report)) == 1 && !headset.count && headset.uuid_reports == 1);

    /* 2. Headphones with 16-bit Hands-Free UUID (0x111e) and NO name in EIR (CoD Uncategorized): matches by UUID. */
    uint8_t hp1[257] = {0x2f, 255, 1, 1, 0, 0, 0, 0, 2, 1, 0, 0x00, 0x1f, 0x00, 0x34, 0x12, (uint8_t)-55};
    memcpy(hp1 + 17, (const uint8_t[]){3, 0x03, 0x1e, 0x11}, 4);
    assert(inquiry_record(&headset, hp1, sizeof(hp1)) == 1 && headset.count == 1);
    dev = bt_classic_inquiry_next(&headset);
    assert(dev && dev->peer.address[0] == 1 && (dev->flags & BT_CLASSIC_INQUIRY_UUID) &&
           !(dev->flags & BT_CLASSIC_INQUIRY_NAME));
    assert(bt_classic_inquiry_ack(&headset, dev) == 1);

    /* Standard RSSI results follow Core 5.4 Vol 4 Part E 5.2 and 7.7.33.
     * The second device is a computer, so only the first matches the audio filter. */
    const uint8_t rssi_pkt[] = {
        0x22, 29, 2,
        2, 0, 0, 0, 0, 2, 1, 0, 0x04, 0x04, 0x24, 0x56, 0x12, (uint8_t)-65,
        8, 0, 0, 0, 0, 2, 2, 0, 0x0c, 0x01, 0x00, 0x14, 0x23, (uint8_t)-40,
    };
    assert(inquiry_record(&headset, rssi_pkt, sizeof(rssi_pkt)) == 1 && headset.count == 2);
    dev = bt_classic_inquiry_next(&headset);
    assert(dev && !memcmp(dev->peer.address, "\x02\x00\x00\x00\x00\x02", 6));
    assert(dev->peer.page_scan_mode == 1 && dev->peer.clock_offset == 0x9256);
    assert(dev->flags == BT_CLASSIC_INQUIRY_RSSI && dev->rssi == -65);
    assert(bt_classic_inquiry_ack(&headset, dev) == 1);

    /* Each basic result has two reserved bytes and no RSSI (7.7.2). */
    const uint8_t basic_pkt[] = {
        0x02, 29, 2,
        3, 0, 0, 0, 0, 2, 1, 0, 0, 0x18, 0x04, 0x20, 0x78, 0x12,
        9, 0, 0, 0, 0, 2, 2, 0, 0, 0x0c, 0x01, 0x00, 0x57, 0x34,
    };
    assert(inquiry_record(&headset, basic_pkt, sizeof(basic_pkt)) == 1 && headset.count == 3);
    dev = bt_classic_inquiry_next(&headset);
    assert(dev && !memcmp(dev->peer.address, "\x03\x00\x00\x00\x00\x02", 6));
    assert(dev->peer.page_scan_mode == 1 && dev->peer.clock_offset == 0x9278 && !dev->flags);
    assert(bt_classic_inquiry_ack(&headset, dev) == 1);

    /* Decode every response in both standard formats and the RSSI format with
     * an extra legacy page scan mode (Linux inquiry_info_rssi_pscan). */
    const uint8_t legacy_rssi_pkt[] = {
        0x22, 31, 2,
        4, 0, 0, 0, 0, 2, 0, 0, 1, 0x08, 0x04, 0x22, 0x9a, 0x01, (uint8_t)-20,
        5, 0, 0, 0, 0, 2, 2, 0, 1, 0x28, 0x04, 0x20, 0xbc, 0x02, (uint8_t)-30,
    };
    inquiry_start(&max_eir, &all_cfg);
    assert(inquiry_record(&max_eir, rssi_pkt, sizeof(rssi_pkt)) == 1 && max_eir.count == 2);
    assert(inquiry_record(&max_eir, basic_pkt, sizeof(basic_pkt)) == 1 && max_eir.count == 4);
    assert(inquiry_record(&max_eir, legacy_rssi_pkt, sizeof(legacy_rssi_pkt)) == 1 && max_eir.count == 6);
    const struct {
        uint8_t address_first, repetitions, class_of_device[3], flags;
        uint16_t clock;
        int8_t rssi;
    } peers[] = {
        {2, 1, {0x04, 0x04, 0x24}, BT_CLASSIC_INQUIRY_RSSI, 0x9256, -65},
        {8, 2, {0x0c, 0x01, 0x00}, BT_CLASSIC_INQUIRY_RSSI, 0xa314, -40},
        {3, 1, {0x18, 0x04, 0x20}, 0, 0x9278, 0},
        {9, 2, {0x0c, 0x01, 0x00}, 0, 0xb457, 0},
        {4, 0, {0x08, 0x04, 0x22}, BT_CLASSIC_INQUIRY_RSSI, 0x819a, -20},
        {5, 2, {0x28, 0x04, 0x20}, BT_CLASSIC_INQUIRY_RSSI, 0x82bc, -30},
    };
    for (unsigned i = 0; i < sizeof(peers) / sizeof(*peers); ++i) {
        dev = bt_classic_inquiry_next(&max_eir);
        const uint8_t address[] = {peers[i].address_first, 0, 0, 0, 0, 2};
        assert(dev && !memcmp(dev->peer.address, address, sizeof(address)));
        assert(dev->peer.page_scan_mode == peers[i].repetitions && dev->peer.clock_offset == peers[i].clock);
        assert(!memcmp(dev->class_of_device, peers[i].class_of_device, sizeof(dev->class_of_device)));
        assert(dev->flags == peers[i].flags && dev->rssi == peers[i].rssi);
        assert(bt_classic_inquiry_ack(&max_eir, dev) == 1);
    }
    assert(!bt_classic_inquiry_next(&max_eir));
    assert(inquiry_record(&max_eir, legacy_rssi_pkt, sizeof(legacy_rssi_pkt) - 1) == -1);

    /* Inquiry Complete enters RNR_START: UUID match (addr 1) is queried first! */
    assert(inquiry_record(&headset, (const uint8_t[]){0x01, 1, 0}, 3) == 1);
    assert(headset.state == BT_CLASSIC_INQUIRY_RNR_START);
    assert(bt_classic_inquiry_pump(&headset) == 1 && command == 0x0419 && command_params[0] == 1);
    assert(inquiry_record(&headset, (const uint8_t[]){0x0f, 4, 0, 1, 0x19, 0x04}, 6) == 1);
    assert(headset.state == BT_CLASSIC_INQUIRY_RNR_WAIT);

    /* RNR Complete for addr 1: 248-byte non-NUL-terminated maximum-length name! */
    uint8_t rnr_done[257] = {0x07, 255, 0, 1, 0, 0, 0, 0, 2};
    memset(rnr_done + 9, 'Z', 248);
    assert(inquiry_record(&headset, rnr_done, sizeof(rnr_done)) == 1);
    assert(headset.state == BT_CLASSIC_INQUIRY_RNR_START);
    dev = bt_classic_inquiry_next(&headset);
    assert(dev && dev->peer.address[0] == 1 && dev->name_length == 248 && dev->name[247] == 'Z' &&
           (dev->flags & BT_CLASSIC_INQUIRY_NAME) && !(dev->flags & BT_CLASSIC_INQUIRY_SHORT_NAME));
    assert(bt_classic_inquiry_ack(&headset, dev) == 1 && !bt_classic_inquiry_next(&headset));

    /* Next RNR: addr 2 (has RSSI -65 > addr 3 without RSSI) fails with Page Timeout (0x04); search continues! */
    assert(bt_classic_inquiry_pump(&headset) == 1 && command == 0x0419 && command_params[0] == 2);
    assert(inquiry_record(&headset, (const uint8_t[]){0x0f, 4, 0, 1, 0x19, 0x04}, 6) == 1);
    uint8_t rnr_fail[257] = {0x07, 255, 0x04, 2, 0, 0, 0, 0, 2};
    assert(inquiry_record(&headset, rnr_fail, sizeof(rnr_fail)) == 1);
    assert(headset.state == BT_CLASSIC_INQUIRY_RNR_START && !bt_classic_inquiry_next(&headset));

    /* Next RNR: addr 3 gets a NUL-terminated UTF-8 name, then search finishes DONE. */
    assert(bt_classic_inquiry_pump(&headset) == 1 && command == 0x0419 && command_params[0] == 3);
    assert(inquiry_record(&headset, (const uint8_t[]){0x0f, 4, 0, 1, 0x19, 0x04}, 6) == 1);
    uint8_t rnr_ok[257] = {0x07, 255, 0, 3, 0, 0, 0, 0, 2};
    memcpy(rnr_ok + 9, "Studio Cans", 11);
    assert(inquiry_record(&headset, rnr_ok, sizeof(rnr_ok)) == 1);
    dev = bt_classic_inquiry_next(&headset);
    assert(dev && dev->peer.address[0] == 3 && dev->name_length == 11 && !memcmp(dev->name, "Studio Cans", 11));
    assert(bt_classic_inquiry_ack(&headset, dev) == 1);
    assert(bt_classic_inquiry_pump(&headset) == 1 && headset.state == BT_CLASSIC_INQUIRY_DONE);

    /* RNR Command Status refusal (0x0c) skips that device without faulting the search. */
    struct bt_classic_inquiry refuse_rnr = {0};
    inquiry_start(&refuse_rnr, &hp_cfg);
    assert(inquiry_record(&refuse_rnr, hp1, sizeof(hp1)) == 1);
    assert(bt_classic_inquiry_ack(&refuse_rnr, bt_classic_inquiry_next(&refuse_rnr)) == 1);
    assert(inquiry_record(&refuse_rnr, (const uint8_t[]){0x01, 1, 0}, 3) == 1);
    assert(bt_classic_inquiry_pump(&refuse_rnr) == 1 && command == 0x0419);
    assert(inquiry_record(&refuse_rnr, (const uint8_t[]){0x0f, 4, 0x0c, 1, 0x19, 0x04}, 6) == 1);
    assert(refuse_rnr.state == BT_CLASSIC_INQUIRY_RNR_START);
    assert(bt_classic_inquiry_pump(&refuse_rnr) == 1 && refuse_rnr.state == BT_CLASSIC_INQUIRY_DONE);

    /* Early cancel during RNR_WAIT sends Remote Name Request Cancel (0x041a) and waits for 0x07. */
    struct bt_classic_inquiry cancel_rnr = {0};
    for (unsigned race = 0; race < 2; ++race) {
        inquiry_start(&cancel_rnr, &hp_cfg);
        assert(inquiry_record(&cancel_rnr, hp1, sizeof(hp1)) == 1);
        assert(bt_classic_inquiry_ack(&cancel_rnr, bt_classic_inquiry_next(&cancel_rnr)) == 1);
        assert(inquiry_record(&cancel_rnr, (const uint8_t[]){0x01, 1, 0}, 3) == 1);
        assert(bt_classic_inquiry_pump(&cancel_rnr) == 1 && command == 0x0419);
        assert(inquiry_record(&cancel_rnr, (const uint8_t[]){0x0f, 4, 0, 1, 0x19, 0x04}, 6) == 1);
        bt_classic_inquiry_stop(&cancel_rnr);
        assert(bt_classic_inquiry_pump(&cancel_rnr) == 1 && command == 0x041a && command_params[0] == 1);
        assert(cancel_rnr.state == BT_CLASSIC_INQUIRY_RNR_CANCEL);
        const uint8_t cancel_ack[] = {0x0e, 10, 1, 0x1a, 0x04, race ? 0x12 : 0, 1, 0, 0, 0, 0, 2};
        const uint8_t rnr_done[257] = {0x07, 255, race ? 0 : 0x02, 1, 0, 0, 0, 0, 2};
        if (!race) {
            assert(inquiry_record(&cancel_rnr, cancel_ack, sizeof(cancel_ack)) == 1);
            assert(cancel_rnr.state == BT_CLASSIC_INQUIRY_RNR_CANCEL);
            assert(inquiry_record(&cancel_rnr, rnr_done, sizeof(rnr_done)) == 1);
        } else {
            assert(inquiry_record(&cancel_rnr, rnr_done, sizeof(rnr_done)) == 1);
            assert(cancel_rnr.state == BT_CLASSIC_INQUIRY_RNR_CANCEL);
            assert(inquiry_record(&cancel_rnr, cancel_ack, sizeof(cancel_ack)) == 1);
        }
        assert(cancel_rnr.state == BT_CLASSIC_INQUIRY_DONE);
    }

    /* Inquiry can use enough of the request budget to skip even the first name request. */
    struct bt_classic_inquiry short_budget = {0};
    inquiry_start(&short_budget, &hp_cfg);
    assert(inquiry_record(&short_budget, hp1, sizeof(hp1)) == 1);
    assert(inquiry_record(&short_budget, (const uint8_t[]){0x01, 1, 0}, 3) == 1);
    hci.transport.now = expected_deadline - 1000000;
    assert(bt_classic_inquiry_pump(&short_budget) == 1 && short_budget.state == BT_CLASSIC_INQUIRY_DONE);
    assert(command == 0x0401);
    hci.transport.now = 0;

    /* FILTER_ALL requires both UUID and Class of Device. */
    struct bt_classic_inquiry both = {0};
    hp_cfg.filter = BT_CLASSIC_INQUIRY_FILTER_UUID | BT_CLASSIC_INQUIRY_FILTER_CLASS | BT_CLASSIC_INQUIRY_FILTER_ALL;
    hp_cfg.resolve_names = 0;
    inquiry_start(&both, &hp_cfg);
    /* hp1 has Hands-Free UUID but CoD 0x001f00 (not Audio/Video) -> rejected. */
    assert(inquiry_record(&both, hp1, sizeof(hp1)) == 1 && !both.count);
    /* Setting CoD to Audio/Video (0x240404) satisfies both -> accepted. */
    hp1[11] = 0x04; hp1[12] = 0x04; hp1[13] = 0x24;
    assert(inquiry_record(&both, hp1, sizeof(hp1)) == 1 && both.count == 1);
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
