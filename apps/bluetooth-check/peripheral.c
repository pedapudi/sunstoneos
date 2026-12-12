/* Returning BLE peripheral fixture. tools/bluetooth_central.py exercises its table through BlueZ. */
#include "peripheral.h"
#include "cases.h"
#include "sunstone_ble.h"
#include <string.h>

enum {
    GAP = 1, NAME_DECL, NAME_VALUE, APPEARANCE_DECL, APPEARANCE_VALUE,
    FIXTURE, LONG_DECL, LONG_VALUE, STORED_DECL, STORED_VALUE,
    DEFERRED_DECL, DEFERRED_VALUE, NOTIFY_DECL, NOTIFY_VALUE, NOTIFY_CCC,
    INDICATE_DECL, INDICATE_VALUE, INDICATE_CCC,
    EXACT_SERVICE, STREAM_WRITE_DECL, STREAM_WRITE_VALUE, STREAM_NOTIFY_DECL, STREAM_NOTIFY_VALUE, STREAM_NOTIFY_CCC,
    STREAM_READY_DECL, STREAM_READY_VALUE, STREAM_READY_CCC,
};
enum { LONG_BYTES = 300, SHORT_BYTES = 16 };
static uint8_t name[1], appearance[2], long_value[LONG_BYTES], stored[SHORT_BYTES];
static uint16_t name_length, appearance_length = sizeof(appearance), long_length, stored_length;
enum { ATT_STREAM_BYTES = 244, STREAM_BYTES = 65536, STREAM_COUNT = (STREAM_BYTES + ATT_STREAM_BYTES - 1) / ATT_STREAM_BYTES,
       EXACT_INTERVAL = 6, UPDATE_METHOD_PENDING = 0xff }; /* HCI interval units of 1.25 ms. */
static uint8_t stream_write[ATT_STREAM_BYTES];
static uint16_t stream_write_length;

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
    [EXACT_SERVICE - 1] = { .kind = SS_BLE_PRIMARY, .uuid_length = 16, .uuid = FIXTURE_UUID(8) },
    [STREAM_WRITE_DECL - 1] = DECLARATION,
    [STREAM_WRITE_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(9),
        .properties = SS_BLE_PROP_WRITE_COMMAND, .capacity = sizeof(stream_write),
        .length = &stream_write_length, .data = stream_write },
    [STREAM_NOTIFY_DECL - 1] = DECLARATION,
    [STREAM_NOTIFY_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(10),
        .properties = SS_BLE_PROP_NOTIFY },
    [STREAM_NOTIFY_CCC - 1] = CCC,
    [STREAM_READY_DECL - 1] = DECLARATION,
    [STREAM_READY_VALUE - 1] = { .kind = SS_BLE_VALUE, .uuid_length = 16, .uuid = FIXTURE_UUID(11),
        .properties = SS_BLE_PROP_INDICATE },
    [STREAM_READY_CCC - 1] = CCC,
};
/* The central fixture fills 64 data entries and tracks 256 unique advertisers. */
enum { ROLES = SS_BLE_CENTRAL | SS_BLE_PERIPHERAL, LINKS = 1, EVENTS = 64, SCAN_UNIQUE = 256, MTU = 247 };
SS_BLE_STORAGE(ROLES, LINKS, EVENTS, SCAN_UNIQUE, MTU, 0);
static uint8_t ss_ble_ccc_storage_[sizeof(attributes) / sizeof(attributes[0])];
/* Both declarations use the same storage. The ordinary fixture exposes
 * only the base GATT service, while the measured case adds its stream service. */
SS_BLE_DECLARATION_NAMED(bt_check_le_declaration, ROLES, LINKS, EVENTS, SCAN_UNIQUE, MTU,
                   attributes, EXACT_SERVICE - 1, ss_ble_ccc_storage_, 0, 0, 0, NULL, NULL, NULL);
SS_BLE_DECLARATION_NAMED(bt_check_le_measured_declaration, ROLES, LINKS, EVENTS, SCAN_UNIQUE, MTU,
                   attributes, sizeof(attributes) / sizeof(attributes[0]), ss_ble_ccc_storage_,
                   0, 0, 0, NULL, NULL, NULL);

enum { NOT_REACHED = 0x200 };
enum fixture_error {
    FIXTURE_OK, FIXTURE_TIMEOUT, FIXTURE_SET, FIXTURE_ADVERTISE,
    FIXTURE_CONNECT, FIXTURE_PARAM_REPLY, FIXTURE_GATT_REPLY, FIXTURE_UPDATE,
    FIXTURE_TIMING, FIXTURE_STREAM,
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
struct peripheral_exact {
    uint64_t write_first_ticks, write_last_ticks, notify_us;
    uint32_t writes, write_matches, write_bytes, notifications, notify_bytes;
    uint32_t start_generation, end_generation;
    uint16_t initial_interval, initial_latency, start_interval, start_latency, end_interval, end_latency;
    uint16_t update_interval, update_latency, update_status, tx_octets, rx_octets;
    uint8_t tx_phy, rx_phy, update_method, started, closed, method_status;
};
static struct {
    struct peripheral_result peripheral;
    struct peripheral_exact exact;
} exact_result;
_Static_assert(sizeof(struct bluetooth_peripheral_exact_input) == 32, "exact peer input");
_Static_assert(sizeof(exact_result) == 400, "exact peripheral decoder result size");
static struct ss_ble_params parameters;
static struct ss_ble_transport transport;
static uint32_t generation;
static unsigned exact_mode, ready_ccc, ready_confirmed, stream_ccc, notify_in_flight;
static uint64_t notify_started_at;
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

static unsigned stream_length(unsigned sequence)
{
    if (sequence >= STREAM_COUNT) return 0;
    const unsigned remaining = STREAM_BYTES - sequence * ATT_STREAM_BYTES;
    return remaining < ATT_STREAM_BYTES ? remaining : ATT_STREAM_BYTES;
}

static uint8_t stream_byte(unsigned sequence, unsigned index, unsigned tag)
{
    if (index < 2) return (uint8_t)(sequence >> (index * 8u));
    return payload_byte(sequence + tag, index);
}

static void take_exact_event(void)
{
    struct peripheral_exact *s = &exact_result.exact;
    switch (event.type) {
    case SS_BLE_EVENT_CONNECTED:
        s->initial_interval = event.initial_interval;
        s->initial_latency = event.initial_latency;
        /* Fall through to the values in effect when the SDK published CONNECTED. */
        __attribute__((fallthrough));
    case SS_BLE_EVENT_PARAMS_UPDATED:
        parameters = event.params;
        generation = event.token;
        break;
    case SS_BLE_EVENT_TRANSPORT:
        if (event.length == sizeof(transport)) {
            memcpy(&transport, event.data, sizeof(transport));
            s->tx_phy = transport.tx_phy;
            s->rx_phy = transport.rx_phy;
            s->tx_octets = transport.length.tx_octets;
            s->rx_octets = transport.length.rx_octets;
        }
        generation = event.token;
        break;
    case SS_BLE_EVENT_PARAM_UPDATE_DONE:
        s->update_status = event.status;
        if (event.offset) s->update_method = (uint8_t)event.offset;
        s->method_status = event.event_type;
        s->update_interval = event.params.interval_min;
        s->update_latency = event.params.latency;
        if (event.token >= generation) {
            parameters = event.params;
            generation = event.token;
        }
        if (s->update_status || s->method_status || s->update_interval != EXACT_INTERVAL || s->update_latency)
            result.summary.error = FIXTURE_TIMING;
        break;
    case SS_BLE_EVENT_DISCONNECTED:
        s->closed = 1;
        s->end_interval = event.params.interval_min;
        s->end_latency = event.params.latency;
        s->end_generation = event.token;
        break;
    case SS_BLE_EVENT_SUBSCRIBED:
        if (event.handle == STREAM_READY_VALUE) ready_ccc = event.status & 2;
        if (event.handle == STREAM_NOTIFY_VALUE) stream_ccc = event.status & 1;
        break;
    case SS_BLE_EVENT_INDICATED:
        if (event.handle != STREAM_READY_VALUE) break;
        if (event.status) result.summary.error = FIXTURE_STREAM;
        else ready_confirmed = 1;
        break;
    case SS_BLE_EVENT_WRITTEN:
        if (event.handle == STREAM_WRITE_VALUE) {
            const unsigned sequence = s->writes++;
            const unsigned length = stream_length(sequence);
            unsigned match = s->started && length && event.length == length;
            for (unsigned i = 0; match && i < length; ++i)
                match = event.data[i] == stream_byte(sequence, i, 7);
            if (!match) {
                result.summary.error = FIXTURE_STREAM;
                break;
            }
            ++s->write_matches;
            s->write_bytes += length;
            if (sequence == 0) s->write_first_ticks = event.received_ticks;
            s->write_last_ticks = event.received_ticks;
        }
        break;
    case SS_BLE_EVENT_NOTIFIED:
        if (event.handle != STREAM_NOTIFY_VALUE) break;
        if (event.status || !notify_in_flight) result.summary.error = FIXTURE_STREAM;
        else {
            s->notify_bytes += stream_length(s->notifications++);
            notify_in_flight = 0;
            if (s->notifications == STREAM_COUNT) s->notify_us = now() - notify_started_at;
        }
        break;
    default:
        break;
    }
    if (s->started && generation != s->start_generation) result.summary.error = FIXTURE_TIMING;
}

static void send_exact(uint64_t until)
{
    if (!result.summary.connected) return;
    struct peripheral_exact *s = &exact_result.exact;
    if (!s->started && !s->update_method && (parameters.interval_min != EXACT_INTERVAL || parameters.latency)) {
        if (!transport.tx_phy || transport.peer_status == SS_BLE_TRANSPORT_PENDING ||
            transport.phy_status == SS_BLE_TRANSPORT_PENDING || transport.length_status == SS_BLE_TRANSPORT_PENDING)
            return;
        const struct ss_ble_params wanted = {.interval_min = EXACT_INTERVAL, .interval_max = EXACT_INTERVAL,
                                             .supervision = parameters.supervision};
        const uint64_t current = now();
        if (current >= until || until - current < 1000) return;
        const uint32_t remaining_ms = (uint32_t)((until - current) / 1000);
        /* Two supervision periods for the HCI path and the Core's minimum initial RTX for an LE signalling retry. */
        const uint32_t exchange_ms = 20u * wanted.supervision + 1000u;
        const int posted = ss_ble_update_params(expected_link, &wanted,
                                                remaining_ms < exchange_ms ? remaining_ms : exchange_ms);
        if (posted < 0) result.summary.error = FIXTURE_TIMING;
        if (posted == 1) s->update_method = UPDATE_METHOD_PENDING;
        return;
    }
    if (!s->started) {
        if (parameters.interval_min != EXACT_INTERVAL || parameters.latency || !ready_ccc || !stream_ccc ||
            (s->update_method && s->update_status) || transport.tx_phy != 2 || transport.rx_phy != 2 ||
            transport.length.tx_octets != 251 || transport.length.rx_octets != 251) return;
        uint8_t ready[SHORT_BYTES];
        payload(ready, sizeof(ready), 6);
        const int posted = ss_ble_indicate(expected_link, STREAM_READY_VALUE, ready, sizeof(ready));
        if (posted < 0) result.summary.error = FIXTURE_STREAM;
        if (posted == 1) {
            s->started = 1;
            s->start_interval = parameters.interval_min;
            s->start_latency = parameters.latency;
            s->start_generation = generation;
        }
        return;
    }
    if (!ready_confirmed || s->write_bytes != STREAM_BYTES || !stream_ccc || notify_in_flight) return;
    const unsigned length = stream_length(s->notifications);
    if (!length) return;
    uint8_t bytes[ATT_STREAM_BYTES];
    for (unsigned i = 0; i < length; ++i) bytes[i] = stream_byte(s->notifications, i, 8);
    const int posted = ss_ble_notify(expected_link, STREAM_NOTIFY_VALUE, bytes, (uint16_t)length);
    if (posted < 0) result.summary.error = FIXTURE_STREAM;
    if (posted == 1) {
        notify_in_flight = 1;
        if (!s->notifications) notify_started_at = now();
    }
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
        {
            int accept = 1;
            if (exact_mode) accept = event.params.interval_min == EXACT_INTERVAL &&
                event.params.interval_max == EXACT_INTERVAL && !event.params.latency;
            if (ss_ble_param_reply(event.link, accept, 0) != 1) s->error = FIXTURE_PARAM_REPLY;
        }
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
    unsigned service = FIXTURE;
    if (exact_mode) service = EXACT_SERVICE;
    memcpy(adv.data + 5, attributes[service - 1].uuid, 16);
    memcpy(adv.scan_response + 2, attributes[service - 1].uuid, 16);
    memcpy(adv.scan_response + 18, input->nonce, sizeof(input->nonce));
    started = now();
    if (ss_ble_advertise(&adv) != 1) {
        s->error = FIXTURE_ADVERTISE;
        return;
    }
    while (now() < until) {
        while (ss_ble_event(&event) == 1) {
            take_event();
            if (exact_mode) take_exact_event();
        }
        if (s->disconnect_reason != NOT_REACHED || s->error) break;
        if (exact_mode) send_exact(until);
        else send_updates();
        if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
        if (result.bluetooth.state == SS_BLUETOOTH_FAILED || s->error) break;
        wait(until);
    }
    if (s->disconnect_reason == NOT_REACHED) {
        if (!s->error && result.bluetooth.state == SS_BLUETOOTH_READY) s->error = FIXTURE_TIMEOUT;
        if (s->connected) {
            (void)ss_ble_disconnect(expected_link);
            if (exact_mode) {
                /* The application kept two seconds for an HCI command and two for disconnection. */
                const uint64_t retire_by = until + 4000000u;
                while (s->disconnect_reason == NOT_REACHED && now() < retire_by) {
                    while (ss_ble_event(&event) == 1) {
                        take_event();
                        take_exact_event();
                    }
                    if (s->disconnect_reason == NOT_REACHED && now() < retire_by) wait(retire_by);
                }
            }
        } else (void)ss_ble_advertise_stop();
    }
}

_Noreturn void bluetooth_check_peripheral(const struct ss_grant *grant)
{
    /* Keep 5 s for any in-flight HCI command (2 s), disconnection (2 s) and result publication. */
    const uint64_t ready_until = grant->finish_by_us - 5000000u;
    input = grant->regions[0].base;
    exact_mode = grant->regions[0].bytes == sizeof(struct bluetooth_peripheral_exact_input);
    if (exact_mode) {
        if (((const struct bluetooth_peripheral_exact_input *)input)->exact != 1) ss_fail(6);
        exact_result.exact.update_status = NOT_REACHED;
        exact_result.exact.method_status = 0xff;
    }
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
    if (exact_mode) {
        exact_result.peripheral = result;
        ss_finish(&exact_result, sizeof(exact_result));
    }
    ss_finish(&result, sizeof(result));
}
