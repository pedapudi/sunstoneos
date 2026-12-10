/* Returning BLE peripheral fixture. tools/bluetooth_central.py exercises its table through BlueZ. */
#include "peripheral.h"
#include "sunstone_ble.h"
#include <string.h>

enum {
    GAP = 1, NAME_DECL, NAME_VALUE, APPEARANCE_DECL, APPEARANCE_VALUE,
    FIXTURE, LONG_DECL, LONG_VALUE, STORED_DECL, STORED_VALUE,
    DEFERRED_DECL, DEFERRED_VALUE, NOTIFY_DECL, NOTIFY_VALUE, NOTIFY_CCC,
    INDICATE_DECL, INDICATE_VALUE, INDICATE_CCC,
};
enum { LONG_BYTES = 300, SHORT_BYTES = 16 };
static uint8_t name[1], appearance[2], long_value[LONG_BYTES], stored[SHORT_BYTES];
static uint16_t name_length, appearance_length = sizeof(appearance), long_length, stored_length;

/* The fixture UUID family is a7b8f017-9229-4da4-a703-469d2617f0xx. ATT sends the low byte first. */
#define FIXTURE_UUID(id) { id, 0xf0, 0x17, 0x26, 0x9d, 0x46, 0x03, 0xa7, 0xa4, 0x4d, 0x29, 0x92, 0x17, 0xf0, 0xb8, 0xa7 }
#define DECLARATION { .kind = SS_BLE_CHARACTERISTIC }
#define CCC { .kind = SS_BLE_CCC }
#define GAP_VALUE(id, bytes, len) { .kind = SS_BLE_VALUE, .uuid_length = 2, .uuid = { id, 0x2a }, \
    .properties = SS_BLE_PROP_READ, .capacity = sizeof(bytes), .length = &len, .data = bytes }
static const struct ss_ble_attribute attributes[] = {
    [GAP - 1] = { .kind = SS_BLE_PRIMARY, .uuid_length = 2, .uuid = { 0x00, 0x18 } },
    [NAME_DECL - 1] = DECLARATION,
    [NAME_VALUE - 1] = GAP_VALUE(0x00, name, name_length),
    [APPEARANCE_DECL - 1] = DECLARATION,
    [APPEARANCE_VALUE - 1] = GAP_VALUE(0x01, appearance, appearance_length),
    [FIXTURE - 1] = { .kind = SS_BLE_PRIMARY, .uuid_length = 16, .uuid = FIXTURE_UUID(1) },
    [LONG_DECL - 1] = DECLARATION,
    [LONG_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(2),
        .properties = SS_BLE_PROP_READ, .capacity = sizeof(long_value), .length = &long_length, .data = long_value },
    [STORED_DECL - 1] = DECLARATION,
    [STORED_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(3),
        .properties = SS_BLE_PROP_READ | SS_BLE_PROP_WRITE,
        .capacity = sizeof(stored), .length = &stored_length, .data = stored },
    [DEFERRED_DECL - 1] = DECLARATION,
    [DEFERRED_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(4),
        .properties = SS_BLE_PROP_READ | SS_BLE_PROP_WRITE, .deferred = 1, .capacity = SHORT_BYTES },
    [NOTIFY_DECL - 1] = DECLARATION,
    [NOTIFY_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(5),
        .properties = SS_BLE_PROP_NOTIFY },
    [NOTIFY_CCC - 1] = CCC,
    [INDICATE_DECL - 1] = DECLARATION,
    [INDICATE_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(6),
        .properties = SS_BLE_PROP_INDICATE },
    [INDICATE_CCC - 1] = CCC,
};
/* The central fixture fills 64 data entries and tracks 256 unique advertisers. */
SS_BLE_DECLARE_SERVER(SS_BLE_CENTRAL | SS_BLE_PERIPHERAL, 1, 64, 256, 247, attributes);

enum { NOT_REACHED = 0x200 };
enum fixture_error {
    FIXTURE_OK, FIXTURE_TIMEOUT, FIXTURE_SET, FIXTURE_ADVERTISE,
    FIXTURE_CONNECT, FIXTURE_PARAM_REPLY, FIXTURE_GATT_REPLY, FIXTURE_UPDATE,
};
struct peripheral_summary {
    uint32_t advertise_start, advertise_done, connected, initial_mtu;
    uint32_t writes, write_matches, deferred_reads, deferred_writes;
    uint32_t deferred_write_matches, notify_ccc, indicate_ccc, notify_status;
    uint32_t indicate_status, disconnect_reason, error, params_updated;
    uint64_t advertise_us, connect_us, exchange_us;
};
struct peripheral_result {
    struct ss_radio_status radio;
    struct ss_bluetooth_status bluetooth;
    struct peripheral_summary summary;
};
_Static_assert(sizeof(struct bluetooth_peripheral_input) == 28, "tools/bluetooth_central.py input size");
_Static_assert(sizeof(struct peripheral_summary) == 88, "apps/bluetooth-check/host.py summary size");
_Static_assert(sizeof(struct peripheral_result) == 320, "peripheral session result size");

static struct peripheral_result result = {
    .summary = { .advertise_start = NOT_REACHED, .advertise_done = NOT_REACHED, .notify_status = NOT_REACHED,
        .indicate_status = NOT_REACHED, .disconnect_reason = NOT_REACHED },
};
static struct ss_ble_event event;
static const struct bluetooth_peripheral_input *input;
static unsigned expected_link, notify_pending, indicate_pending;
static uint64_t started, connected_at;

static uint64_t now(void) { return ss_counter_ticks() / 24; }

static void wait(uint64_t until)
{
    if (ss_live() < 0) ss_fail(1);
    ss_progress();
    ss_wait_until(until);
}

/* Distinct seed transforms distinguish the four short-value operations from one another. */
static uint8_t payload_byte(unsigned tag, unsigned i)
{
    return (uint8_t)(input->seed[i % sizeof(input->seed)] ^ (29u * i + tag));
}

static void payload(uint8_t *bytes, unsigned length, unsigned tag)
{
    for (unsigned i = 0; i < length; ++i) bytes[i] = payload_byte(tag, i);
}

static int matches(unsigned tag)
{
    if (event.length != SHORT_BYTES) return 0;
    for (unsigned i = 0; i < SHORT_BYTES; ++i)
        if (event.data[i] != payload_byte(tag, i)) return 0;
    return 1;
}

static void access_deferred(void)
{
    struct peripheral_summary *s = &result.summary;
    unsigned length = 0;
    uint8_t bytes[SHORT_BYTES], status = 0;
    if (event.type == SS_BLE_EVENT_READ_REQUEST) {
        ++s->deferred_reads;
        if (event.offset > SHORT_BYTES) status = 0x07; /* Invalid Offset */
        else {
            length = SHORT_BYTES - event.offset;
            for (unsigned i = 0; i < length; ++i) bytes[i] = payload_byte(3, i + event.offset);
        }
    } else {
        ++s->deferred_writes;
        if (matches(2)) ++s->deferred_write_matches;
        else status = event.length == SHORT_BYTES ? 0x13 : 0x0d; /* Value Not Allowed or Invalid Attribute Value Length */
    }
    if (ss_ble_gatt_reply(event.link, event.token, status, length ? bytes : NULL, (uint16_t)length) != 1)
        s->error = FIXTURE_GATT_REPLY;
}

static void take_event(void)
{
    struct peripheral_summary *s = &result.summary;
    switch (event.type) {
    case SS_BLE_EVENT_ADV_STARTED:
        s->advertise_start = event.status;
        s->advertise_us = now() - started;
        if (event.status) s->error = FIXTURE_ADVERTISE;
        break;
    case SS_BLE_EVENT_ADV_DONE:
        s->advertise_done = event.status;
        if (event.status) s->error = FIXTURE_ADVERTISE;
        break;
    case SS_BLE_EVENT_CONNECTED:
        if (event.status || event.event_type != SS_BLE_PERIPHERAL) {
            s->error = FIXTURE_CONNECT;
            break;
        }
        expected_link = event.link;
        connected_at = now();
        s->connect_us = connected_at - started;
        s->connected = 1;
        s->initial_mtu = event.mtu;
        break;
    case SS_BLE_EVENT_DISCONNECTED:
        if (!s->connected || event.link != expected_link) break;
        s->disconnect_reason = event.status;
        s->exchange_us = now() - connected_at;
        break;
    case SS_BLE_EVENT_PARAMS_UPDATED:
        ++s->params_updated;
        break;
    case SS_BLE_EVENT_PARAM_REQUEST:
        if (ss_ble_param_reply(event.link, 1, 0) != 1) s->error = FIXTURE_PARAM_REPLY;
        break;
    case SS_BLE_EVENT_WRITTEN:
        if (event.handle == STORED_VALUE) {
            ++s->writes;
            if (matches(1)) ++s->write_matches;
        }
        break;
    case SS_BLE_EVENT_READ_REQUEST:
    case SS_BLE_EVENT_WRITE_REQUEST:
        if (event.handle == DEFERRED_VALUE) access_deferred();
        break;
    case SS_BLE_EVENT_SUBSCRIBED:
        if (event.handle == NOTIFY_VALUE && (event.status & 1)) {
            s->notify_ccc = event.status;
            notify_pending = 1;
        }
        if (event.handle == INDICATE_VALUE && (event.status & 2)) {
            s->indicate_ccc = event.status;
            indicate_pending = 1;
        }
        break;
    case SS_BLE_EVENT_NOTIFIED:
        if (event.handle == NOTIFY_VALUE) s->notify_status = event.status;
        break;
    case SS_BLE_EVENT_INDICATED:
        if (event.handle == INDICATE_VALUE) s->indicate_status = event.status;
        break;
    default:
        break;
    }
}

static void send_updates(void)
{
    uint8_t bytes[SHORT_BYTES];
    int sent;
    if (notify_pending) {
        payload(bytes, sizeof(bytes), 4);
        sent = ss_ble_notify(expected_link, NOTIFY_VALUE, bytes, sizeof(bytes));
        if (sent < 0) result.summary.error = FIXTURE_UPDATE;
        if (sent) notify_pending = 0;
    }
    if (indicate_pending) {
        payload(bytes, sizeof(bytes), 5);
        sent = ss_ble_indicate(expected_link, INDICATE_VALUE, bytes, sizeof(bytes));
        if (sent < 0) result.summary.error = FIXTURE_UPDATE;
        if (sent) indicate_pending = 0;
    }
}

static void advertise(uint64_t until)
{
    static uint8_t value[LONG_BYTES];
    struct peripheral_summary *s = &result.summary;
    payload(value, sizeof(value), 0);
    if (ss_ble_gatt_set(LONG_VALUE, value, sizeof(value)) != 1) {
        s->error = FIXTURE_SET;
        return;
    }
    const uint16_t interval_100_ms = 160; /* 100 ms / 0.625 ms */
    /* Flags and the complete 128-bit service list. The scan response carries the nonce as 128-bit Service Data
     * (Core Specification Supplement Part A §§1.1, 1.3 and 1.11). */
    struct ss_ble_advertising adv = { .interval_min = interval_100_ms, .interval_max = interval_100_ms,
        .connectable = 1, .length = 21, .data = { 2, 0x01, 0x06, 17, 0x07 },
        .scan_length = 30, .scan_response = { 29, 0x21 } };
    memcpy(adv.data + 5, attributes[FIXTURE - 1].uuid, 16);
    memcpy(adv.scan_response + 2, attributes[FIXTURE - 1].uuid, 16);
    memcpy(adv.scan_response + 18, input->nonce, sizeof(input->nonce));
    started = now();
    if (ss_ble_advertise(&adv) != 1) {
        s->error = FIXTURE_ADVERTISE;
        return;
    }
    while (now() < until) {
        while (ss_ble_event(&event) == 1) take_event();
        if (s->disconnect_reason != NOT_REACHED || s->error) break;
        send_updates();
        if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
        if (result.bluetooth.state == SS_BLUETOOTH_FAILED || s->error) break;
        wait(until);
    }
    if (s->disconnect_reason == NOT_REACHED) {
        if (!s->error && result.bluetooth.state == SS_BLUETOOTH_READY) s->error = FIXTURE_TIMEOUT;
        if (s->connected) (void)ss_ble_disconnect(expected_link);
        else (void)ss_ble_advertise_stop();
    }
}

_Noreturn void bluetooth_check_peripheral(const struct ss_grant *grant)
{
    /* Keep 5 s for any in-flight HCI command (2 s), disconnection (2 s) and result publication. */
    const uint64_t ready_until = grant->finish_by_us - 5000000u;
    input = grant->regions[0].base;
    for (;;) {
        if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
        if (result.bluetooth.state != SS_BLUETOOTH_STARTING) break;
        if (now() >= ready_until) {
            result.summary.error = FIXTURE_TIMEOUT;
            break;
        }
        wait(ready_until);
    }
    if (result.bluetooth.state == SS_BLUETOOTH_READY) {
        /* One 10.24 s discovery window plus the host's 24 s connect and exchange bound. */
        const uint64_t exercise_until = now() + 34240000u;
        advertise(exercise_until < ready_until ? exercise_until : ready_until);
    }
    memset(&event, 0, sizeof(event));
    for (;;) {
        ss_radio_status(&result.radio);
        if (result.radio.done) break;
        wait(grant->finish_by_us);
    }
    if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
    ss_finish(&result, sizeof(result));
}
