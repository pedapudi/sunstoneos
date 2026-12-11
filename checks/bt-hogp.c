/* ATT responses from two HID services, interpreted by the native GATT client and the HID SDK. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "bt_gatt.h"
#include "sunstone_hogp.h"

enum { LINK = 2 };
static struct bt_gatt gatt;
static struct ss_hogp client;
static struct ss_hogp_service services[2];
static struct ss_hogp_report reports[3];
static struct ss_hogp_event hid;
static struct ss_ble_event ble;
static unsigned maps;
static const uint8_t keyboard_map[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7,
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x75, 0x08, 0x95, 0x01,
    0x81, 0x01, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x15, 0x00, 0x25, 0x65, 0x75, 0x08,
    0x95, 0x06, 0x81, 0x00, 0xc0,
};
static const uint8_t mouse_map[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09,
    0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
    0x75, 0x05, 0x95, 0x01, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81,
    0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0, 0xc0,
};

int ss_ble_gatt(unsigned link, const struct ss_ble_gatt_op *op)
{
    assert(link == LINK);
    return bt_gatt_start(&gatt, op);
}

static void sent(const uint8_t *expected, size_t length)
{
    size_t sent_length = 0;
    const uint8_t *request = bt_gatt_request(&gatt, &sent_length);
    assert(request && sent_length == length && !memcmp(request, expected, length));
    bt_gatt_sent(&gatt);
}

static enum ss_hogp_event_type receive(const uint8_t *response, size_t length)
{
    enum ss_hogp_event_type result = SS_HOGP_NONE;
    int received = bt_gatt_response(&gatt, response, length, &ble);
    while (received == 1) {
        ble.link = LINK;
        assert(ss_hogp_event(&client, &ble, &hid) == SS_HOGP_NONE);
        received = bt_gatt_response(&gatt, response, length, &ble);
    }
    assert(received == 0);
    while (bt_gatt_response(&gatt, NULL, 0, &ble) == 1) {
        ble.link = LINK;
        result = ss_hogp_event(&client, &ble, &hid);
        if (result == SS_HOGP_MAP) {
            const int mouse = hid.service == 32;
            assert(hid.service == 1 || mouse);
            assert(hid.length == (mouse ? sizeof(mouse_map) : sizeof(keyboard_map)));
            assert(hid.data == ble.data);
            assert(!memcmp(hid.data, mouse ? mouse_map : keyboard_map, hid.length));
            ++maps;
        }
    }
    return result;
}

#define SEND(...) sent((const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__}))
#define RECV(...) receive((const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__}))

static void disconnect(void)
{
    const struct ss_ble_event end = {.type = SS_BLE_EVENT_DISCONNECTED, .link = LINK, .status = 0x13};
    assert(ss_hogp_event(&client, &end, &hid) == SS_HOGP_DISCONNECTED && hid.status == 0x13);
    assert(ss_hogp_event(&client, &end, &hid) == SS_HOGP_NONE);
    bt_gatt_init(&gatt, 23);
}

static void read_map(uint8_t handle, const uint8_t *map, size_t length)
{
    SEND(0x0a, handle, 0);
    uint8_t response[23] = {0x0b};
    size_t offset = 0;
    while (length - offset >= sizeof(response) - 1) {
        memcpy(response + 1, map + offset, sizeof(response) - 1);
        assert(receive(response, sizeof(response)) == SS_HOGP_NONE);
        offset += sizeof(response) - 1;
        SEND(0x0c, handle, 0, (uint8_t)offset, 0);
        response[0] = 0x0d;
    }
    memcpy(response + 1, map + offset, length - offset);
    assert(receive(response, length - offset + 1) == SS_HOGP_NONE);
}

static enum ss_hogp_event_type notify(uint8_t link, uint16_t handle, uint32_t dropped,
                                      const uint8_t *data, uint16_t length)
{
    ble = (struct ss_ble_event){.type = SS_BLE_EVENT_NOTIFICATION, .link = link, .handle = handle,
                                .security = SS_BLE_ENCRYPTED,
                                .dropped = dropped, .length = length};
    memcpy(ble.data, data, length);
    return ss_hogp_event(&client, &ble, &hid);
}

static void keyboard(void)
{
    SEND(0x08, 2, 0, 15, 0, 3, 0x28);
    assert(RECV(0x09, 7, 2, 0, 0x02, 3, 0, 0x4b, 0x2a, 4, 0, 0x12, 5, 0, 0x4d, 0x2a,
                9, 0, 0x0a, 10, 0, 0x4d, 0x2a) == SS_HOGP_NONE);
    SEND(0x08, 10, 0, 15, 0, 3, 0x28);
    assert(RECV(0x01, 0x08, 10, 0, 0x0a) == SS_HOGP_NONE);
    read_map(3, keyboard_map, sizeof(keyboard_map));
    /* The next declaration, including an output report, bounds this report's descriptor range. */
    SEND(0x04, 6, 0, 8, 0);
    assert(RECV(0x05, 1, 6, 0, 0x02, 0x29, 7, 0, 0x08, 0x29, 8, 0, 0x01, 0x29) == SS_HOGP_NONE);
    SEND(0x0a, 7, 0);
}

static void nominal(void)
{
    assert(ss_hogp_start(&client, LINK, services, 2, reports, 3) == 1);
    SEND(0x06, 1, 0, 0xff, 0xff, 0, 0x28, 0x12, 0x18);
    assert(RECV(0x07, 1, 0, 15, 0, 32, 0, 39, 0) == SS_HOGP_NONE);
    SEND(0x06, 40, 0, 0xff, 0xff, 0, 0x28, 0x12, 0x18);
    assert(RECV(0x01, 0x06, 40, 0, 0x0a) == SS_HOGP_NONE);
    keyboard();
    assert(RECV(0x0b, 1, 1) == SS_HOGP_NONE);
    SEND(0x12, 6, 0, 1, 0);
    const uint8_t key_report[] = {0, 0, 4, 0, 0, 0, 0, 0};
    assert(notify(LINK, 5, 0, key_report, sizeof(key_report)) == SS_HOGP_INPUT);
    assert(hid.service == 1 && hid.report_id == 1 && hid.data[2] == 4 && hid.length == sizeof(key_report));
    assert(RECV(0x13) == SS_HOGP_NONE);
    SEND(0x08, 33, 0, 39, 0, 3, 0x28);
    assert(RECV(0x09, 7, 33, 0, 0x02, 34, 0, 0x4b, 0x2a, 35, 0, 0x12, 36, 0, 0x4d, 0x2a) == SS_HOGP_NONE);
    SEND(0x08, 36, 0, 39, 0, 3, 0x28);
    assert(RECV(0x01, 0x08, 36, 0, 0x0a) == SS_HOGP_NONE);
    read_map(34, mouse_map, sizeof(mouse_map));
    SEND(0x04, 37, 0, 39, 0);
    assert(RECV(0x05, 1, 37, 0, 0x08, 0x29, 38, 0, 0x02, 0x29) == SS_HOGP_NONE);
    SEND(0x04, 39, 0, 39, 0);
    assert(RECV(0x01, 0x04, 39, 0, 0x0a) == SS_HOGP_NONE);
    SEND(0x0a, 37, 0);
    assert(RECV(0x0b, 1, 1) == SS_HOGP_NONE);
    SEND(0x12, 38, 0, 1, 0);
    assert(RECV(0x13) == SS_HOGP_READY);
    const uint8_t motion[] = {1, 5, 0xfd};
    assert(notify(LINK + 1, 36, 10, motion, sizeof(motion)) == SS_HOGP_NONE);
    assert(notify(LINK, 8, 4, motion, sizeof(motion)) == SS_HOGP_NONE);
    assert(notify(LINK, 36, 2, motion, sizeof(motion)) == SS_HOGP_INPUT);
    assert(hid.service == 32 && hid.report_id == 1 && hid.length == sizeof(motion) && hid.dropped == 6);
    assert(hid.data == ble.data && !memcmp(hid.data, motion, sizeof(motion)));
    assert(notify(LINK, 5, 0, key_report, sizeof(key_report)) == SS_HOGP_INPUT && !hid.dropped);
    ble.security = SS_BLE_OPEN;
    assert(ss_hogp_event(&client, &ble, &hid) == SS_HOGP_NONE);
    disconnect();
    assert(notify(LINK, 5, 0, key_report, sizeof(key_report)) == SS_HOGP_NONE);
}

static void bad_reference(void)
{
    assert(ss_hogp_start(&client, LINK, services, 2, reports, 3) == 1);
    SEND(0x06, 1, 0, 0xff, 0xff, 0, 0x28, 0x12, 0x18);
    assert(RECV(0x07, 1, 0, 15, 0) == SS_HOGP_NONE);
    SEND(0x06, 16, 0, 0xff, 0xff, 0, 0x28, 0x12, 0x18);
    assert(RECV(0x01, 0x06, 16, 0, 0x0a) == SS_HOGP_NONE);
    keyboard();
    assert(RECV(0x0b, 1) == SS_HOGP_ERROR && hid.status == SS_HOGP_MALFORMED);
    assert(gatt.state == BT_GATT_IDLE);
    disconnect();
}

static void service_capacity(void)
{
    assert(ss_hogp_start(&client, LINK, services, 1, reports, 3) == 1);
    SEND(0x06, 1, 0, 0xff, 0xff, 0, 0x28, 0x12, 0x18);
    assert(RECV(0x07, 1, 0, 15, 0, 32, 0, 39, 0) == SS_HOGP_NONE);
    SEND(0x06, 40, 0, 0xff, 0xff, 0, 0x28, 0x12, 0x18);
    assert(RECV(0x01, 0x06, 40, 0, 0x0a) == SS_HOGP_ERROR && hid.status == SS_HOGP_NO_SPACE);
    disconnect();
}

int main(void)
{
    bt_gatt_init(&gatt, 23);
    nominal();
    nominal();
    bad_reference();
    service_capacity();
    assert(maps == 5);
    puts("HID discovery, long maps, input subscriptions, reports, reconnect and refusals passed.");
}
