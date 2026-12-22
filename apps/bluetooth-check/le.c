/* bluetooth-check: the application of the Bluetooth bring-up image (docs/designs/bluetooth-bringup.md) and of step 1 of
 * the LE interface (docs/designs/bluetooth-le-api.md). The image shares one link with the peripheral fixture.
 *
 * Its input /input/peer names a peer for this run (tools/bluetooth_peer.py advertises and serves it): a GATT service
 * UUID; a readable characteristic and the 16-byte seed of its 300-byte value; a writable characteristic; and a
 * notifying characteristic with the number and length of the notifications the peer sends once subscribed. The
 * application scans for the service UUID with the OS's filters (unique reports, the UUID in the advertising data),
 * connects to the first advertiser, discovers the service, its characteristics and the notifying characteristic's
 * Client Characteristic Configuration descriptor, reads the readable value (a long read), writes a 200-byte value,
 * subscribes, and then reads no event until the OS has queued as many as the declaration allows and a second more: the
 * OS drops the peer's further notifications and counts them, and the UART never stops. It then takes every queued
 * notification, checks each one's sequence and content and the dropped count it carries, reads the value again to show
 * the link still serves, and disconnects. It finishes with the radio and Bluetooth status and a summary of the scan and the
 * link. No address, name or value leaves the application. The run has no deadline of its own beyond each operation's:
 * a stop of the OS before it completes parks it. */
#include "cases.h"
#include "peripheral.h"
#include "sunstone_ble.h"
#include <string.h>

/* The peripheral fixture declares 64 data events. */
#define EVENTS 64u
/* Linux's LE discovery length, DISCOV_LE_TIMEOUT (10,240 ms), and LE connection attempt bound, HCI_LE_CONN_TIMEOUT
 * (20 s, include/net/bluetooth/hci.h:448). A GATT operation ends within ATT's 30 s transaction timeout per request;
 * the bound below allows one more request's worth for a procedure of several. */
#define DISCOVERY_MS 10240u
#define CONNECT_MS 20000u
#define OPERATION_US 60000000u
/* The hold: how long after the ring is full the application still reads nothing, so that the controller holds data. */
#define HOLD_US 1000000u
/* The values: a 300-byte readable value needs a Read Blob after its first 246 bytes; the written value is 200 bytes. */
#define READ_BYTES 300u
#define WRITE_BYTES 200u
/* LE General Discovery's scan interval and window, Linux's DISCOV_LE_SCAN_INT and _WIN (11.25 ms; equal values scan
 * continuously). */
#define SCAN_SLOTS 0x0012u

/* The run's input, written by tools/bluetooth_peer.py: UUIDs little-endian, as ATT carries them. */
struct peer_input {
    uint8_t service[16], readable[16], seed[16], writable[16], notifying[16];
    uint16_t notifications, length;
    uint16_t stream;
    uint16_t held_interval;
    uint8_t reserved[8];
};
/* Scan: reports the application took, whether one came from the run's peer, and SCAN_DONE's status. */
struct scan_summary {
    uint32_t reports, found, address_type, done_status;
};
/* status fields: 0 ok, the HCI or ATT status, 0x100 malformed, 0x200 never reached. Times in microseconds. */
struct link_summary {
    uint32_t connect_status, connected, mtu, disconnect_reason;
    uint32_t service_found, characteristics, descriptors, discover_status;
    uint32_t read_status, read_length, read_match, write_status;
    uint32_t subscribe_status, notifications, in_order, content_ok;
    uint32_t hold_events, overflow, params_updated, param_requests;
    uint32_t dropped_reported, reread_status;
    uint16_t interval, latency, supervision, reserved;
    uint64_t connect_us, discover_us, read_us, write_us, subscribe_us, notify_us, close_us;
};
/* A 251-byte LL payload can carry a 247-byte ATT PDU after the L2CAP header.
 * Both notifications and Write Commands use three bytes of ATT overhead. */
enum { STREAM_BYTES = 65536, STREAM_CHUNK = 244, STREAM_COUNT = (STREAM_BYTES + STREAM_CHUNK - 1) / STREAM_CHUNK };
/* Core Vol 4 Part E 7.8.12. With zero latency, the 420 ms supervision
 * timeout must exceed twice the connection interval. */
enum { STREAM = 1, STREAM_EXACT = 2, MIN_INTERVAL = 6, SUPERVISION = 42 };
enum { MAX_HELD_INTERVAL = SUPERVISION * 4 - 1 };
struct receive_latency {
    uint64_t count, total_ticks, max_ticks, first_ticks, last_ticks, payload_bytes;
};
struct stream_summary {
    struct ss_ble_transport transport;
    uint16_t initial_interval, latest_interval, request_min, request_max;
    uint32_t requested_bytes, command_bytes, commands, command_status;
    uint64_t command_us;
};
struct interval_summary {
    uint32_t start_generation, end_generation;
    uint16_t peer_refusals, start_interval, end_interval, update_interval, update_status;
    uint16_t start_latency, end_latency, update_latency;
    uint8_t requested, started, closed, reply_failed, command_status;
    uint16_t requested_interval;
};
/* RX per-event inter-packet pacing (2.5 ms = 60,000 ticks at 24 MHz splits
 * within-event 2M packets from inter-event gaps) and TX NOCP/credit stalls. */
enum { LE_EVENT_GAP_TICKS = 60000u };
struct pacing_summary {
    uint64_t rx_in_event_sum_ticks, rx_in_event_max_ticks;
    uint64_t rx_gap_sum_ticks, rx_gap_max_ticks;
    uint32_t rx_events, rx_in_event_count, rx_gap_count, rx_burst_max;
    uint32_t tx_nocp_events, tx_nocp_packets, tx_credit_stalls, tx_slot_stalls;
};
struct bluetooth_check_result {
    struct ss_radio_status radio;
    struct ss_bluetooth_status bluetooth;
    struct scan_summary scan;
    struct link_summary link;
    struct ss_bluetooth_measurement measurement;
    struct receive_latency scan_latency, notification_latency;
    struct stream_summary stream;
    struct interval_summary exact;
    struct pacing_summary pacing;
};
_Static_assert(sizeof(struct peer_input) == 96, "the input tools/bluetooth_peer.py writes");
_Static_assert(sizeof(struct ss_bluetooth_status) == 216, "the Bluetooth status layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct scan_summary) == 16, "the scan summary layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct link_summary) == 152, "the link summary layout of apps/bluetooth-check/host.py");
_Static_assert(offsetof(struct bluetooth_check_result, measurement) == 400, "ordinary Bluetooth result size");
_Static_assert(offsetof(struct bluetooth_check_result, stream) == 712, "original Bluetooth measurement result size");
_Static_assert(offsetof(struct bluetooth_check_result, exact) == 776, "Bluetooth stream result size");
_Static_assert(offsetof(struct bluetooth_check_result, pacing) == 808, "Bluetooth exact interval result size");
_Static_assert(sizeof(struct bluetooth_check_result) == 872, "Bluetooth exact interval with pacing result size");

static struct bluetooth_check_result result;
static struct ss_ble_event event;
static const struct peer_input *in;
static unsigned link;
static uint16_t expected_seq;
static int measured;
static uint32_t timing_generation, rx_cur_burst;
static uint16_t current_latency;
static uint64_t rx_prev_ticks;
/* The peer's address, kept only from its report to the connection request. */
static struct { uint8_t address[6], type; } target;

static uint64_t now(void) { return ss_counter_ticks() / 24; }
static void wait(uint64_t until)
{
    ss_progress();
    if (now() >= until) ss_fail(4);
    ss_wait_until(until);
}
/* The values both sides derive from the seed. */
static uint8_t read_byte(unsigned i) { return (uint8_t)(in->seed[i % 16] ^ (i * 29u)); }
static uint8_t write_byte(unsigned i) { return (uint8_t)(in->seed[i % 16] ^ (i * 13u + 7u)); }
static uint8_t note_byte(unsigned seq, unsigned i) { return (uint8_t)(in->seed[i % 16] + seq); }
static void measure_receive(struct receive_latency *sample, const struct ss_ble_event *e)
{
    const uint64_t received = e->received_ticks;
    const uint64_t taken = ss_counter_ticks();
    if (!received || received > taken || received < sample->last_ticks) ss_fail(8);
    const uint64_t elapsed = taken - received;
    if (!sample->count) sample->first_ticks = received;
    sample->last_ticks = received;
    ++sample->count;
    sample->total_ticks += elapsed;
    if (elapsed > sample->max_ticks) sample->max_ticks = elapsed;
    sample->payload_bytes += e->length;
}
static unsigned stream_size(unsigned sequence)
{
    if (sequence >= STREAM_COUNT) return 0;
    const unsigned left = STREAM_BYTES - sequence * STREAM_CHUNK;
    return left < STREAM_CHUNK ? left : STREAM_CHUNK;
}
/* A notification: sequence number, then the content; counted whenever it arrives. */
static void notification(const struct ss_ble_event *e)
{
    if (measured) {
        measure_receive(&result.notification_latency, e);
        if (!rx_prev_ticks) {
            result.pacing.rx_events = 1;
            rx_cur_burst = 1;
            result.pacing.rx_burst_max = 1;
        } else {
            const uint64_t gap = e->received_ticks - rx_prev_ticks;
            if (gap >= LE_EVENT_GAP_TICKS) {
                ++result.pacing.rx_events;
                ++result.pacing.rx_gap_count;
                result.pacing.rx_gap_sum_ticks += gap;
                if (gap > result.pacing.rx_gap_max_ticks) result.pacing.rx_gap_max_ticks = gap;
                rx_cur_burst = 1;
            } else {
                ++result.pacing.rx_in_event_count;
                result.pacing.rx_in_event_sum_ticks += gap;
                if (gap > result.pacing.rx_in_event_max_ticks) result.pacing.rx_in_event_max_ticks = gap;
                ++rx_cur_burst;
                if (rx_cur_burst > result.pacing.rx_burst_max) result.pacing.rx_burst_max = rx_cur_burst;
            }
        }
        rx_prev_ticks = e->received_ticks;
    }
    struct link_summary *l = &result.link;
    ++l->notifications;
    l->dropped_reported += e->dropped;
    if (e->length < 2) return;
    const unsigned seq = (unsigned)(e->data[0] | e->data[1] << 8);
    unsigned length = in->length;
    if (in->stream) length = stream_size(seq);
    if (e->length != length) return;
    if (seq == expected_seq) ++l->in_order;
    expected_seq = (uint16_t)(seq + 1);
    unsigned ok = 1;
    for (unsigned i = 2; i < e->length; ++i) ok &= e->data[i] == note_byte(seq, i);
    l->content_ok += ok;
}
/* Events any wait may meet: parameter changes, peer parameter requests and notifications. */
static int background(const struct ss_ble_event *e)
{
    switch (e->type) {
    case SS_BLE_EVENT_PARAMS_UPDATED:
        ++result.link.params_updated;
        result.stream.latest_interval = e->params.interval_min;
        current_latency = e->params.latency;
        timing_generation = e->token;
        return 1;
    case SS_BLE_EVENT_PARAM_REQUEST:
        ++result.link.param_requests;
        result.stream.request_min = e->params.interval_min;
        result.stream.request_max = e->params.interval_max;
        if (in->stream == STREAM_EXACT) {
            const uint16_t held = result.exact.requested_interval;
            const int accept = e->params.interval_min == held && e->params.interval_max == held &&
                !e->params.latency;
            if (ss_ble_param_reply(e->link, accept, NULL) != 1)
                result.exact.reply_failed = 1;
            else if (!accept)
                ++result.exact.peer_refusals;
            return 1;
        }
        while (!ss_ble_param_reply(e->link, 1, 0)) wait(now() + 1000);
        return 1;
    case SS_BLE_EVENT_TRANSPORT:
        if (e->link == link && e->length == sizeof(result.stream.transport)) {
            memcpy(&result.stream.transport, e->data, sizeof(result.stream.transport));
            timing_generation = e->token;
        }
        return 1;
    case SS_BLE_EVENT_NOTIFICATION:
        notification(e);
        return 1;
    default:
        return 0;
    }
}
static void disconnected(const struct ss_ble_event *e)
{
    result.link.disconnect_reason = e->status;
    result.stream.latest_interval = e->params.interval_min;
    result.exact.end_interval = e->params.interval_min;
    result.exact.end_latency = e->params.latency;
    result.exact.end_generation = e->token;
    result.exact.closed = 1;
}
/* The next event that is not a background one; until bounds the wait. */
static const struct ss_ble_event *next(uint64_t until)
{
    for (;;) {
        while (ss_ble_event(&event) == 1)
            if (!background(&event)) return &event;
        struct ss_bluetooth_status s;
        if (ss_bluetooth_status(&s) != 1 || s.state == SS_BLUETOOTH_FAILED) return 0;
        wait(until);
    }
}
static void scan(uint64_t until)
{
    struct ss_ble_scan s = {.unique = 1, .uuid_length = 16, .min_rssi = -128, .interval = SCAN_SLOTS,
                            .window = SCAN_SLOTS, .duration_ms = DISCOVERY_MS};
    memcpy(s.uuid, in->service, 16);
    int r;
    while (!(r = ss_ble_scan(&s))) wait(until);
    if (r < 0) return;
    for (const struct ss_ble_event *e; (e = next(until));) {
        if (e->type == SS_BLE_EVENT_SCAN_DONE) { result.scan.done_status = e->status; return; }
        if (e->type != SS_BLE_EVENT_SCAN_REPORT) continue;
        if (measured) measure_receive(&result.scan_latency, e);
        ++result.scan.reports;
        /* Connectable undirected advertising from the peer: the first one ends the scan. */
        if (!result.scan.found && e->event_type == 0 && e->address_type <= 1) {
            result.scan.found = 1;
            result.scan.address_type = target.type = e->address_type;
            memcpy(target.address, e->address, 6);
            if (ss_ble_scan_stop() != 1) ss_fail(7);
        }
    }
}
static struct { uint16_t start, end, readable, writable, notifying, cccd, command; } handles;
static void service(const struct ss_ble_event *e)
{
    if (e->type == SS_BLE_EVENT_GATT_SERVICE && !handles.start) {
        handles.start = e->handle; handles.end = e->end_handle; result.link.service_found = 1;
    }
}
static void characteristic(const struct ss_ble_event *e)
{
    if (e->type != SS_BLE_EVENT_GATT_CHARACTERISTIC || e->uuid_length != 16) return;
    ++result.link.characteristics;
    if (!memcmp(e->uuid, in->readable, 16)) handles.readable = e->value_handle;
    if (!memcmp(e->uuid, in->writable, 16)) handles.writable = e->value_handle;
    if (!memcmp(e->uuid, in->notifying, 16)) handles.notifying = e->value_handle;
    if (in->stream && (e->properties & SS_BLE_PROP_WRITE_COMMAND) && e->uuid[0] == (in->writable[0] ^ 1u) &&
        !memcmp(e->uuid + 1, in->writable + 1, 15))
        handles.command = e->value_handle;
}
static void descriptor(const struct ss_ble_event *e)
{
    if (e->type != SS_BLE_EVENT_GATT_DESCRIPTOR) return;
    ++result.link.descriptors;
    /* The Client Characteristic Configuration descriptor, 0x2902, in the Bluetooth Base UUID or as 16 bits. */
    const int cccd = e->uuid_length == 2 ? (e->uuid[0] == 0x02 && e->uuid[1] == 0x29)
                                         : (e->uuid[12] == 0x02 && e->uuid[13] == 0x29 && e->uuid[0] == 0xfb);
    if (cccd && !handles.cccd) handles.cccd = e->handle;
}
static void value(const struct ss_ble_event *e)
{
    if (e->type != SS_BLE_EVENT_GATT_VALUE) return;
    static unsigned reads;
    result.link.read_length = e->length;
    unsigned ok = e->length == READ_BYTES;
    for (unsigned i = 0; ok && i < e->length; ++i) ok = e->data[i] == read_byte(i);
    /* The second read, after the notifications, must match as well. */
    result.link.read_match = reads++ ? result.link.read_match & ok : ok;
}
/* One GATT operation: its events go to the handler of its kind (direct calls, so that no application function's address
 * is taken), the result is GATT_DONE's status (0x200 when the link ended). */
static uint32_t gatt(const struct ss_ble_gatt_op *op, uint64_t *us)
{
    const uint64_t t = now(), until = t + OPERATION_US;
    int r;
    while (!(r = ss_ble_gatt(link, op))) wait(until);
    if (r < 0) return 0x200;
    for (const struct ss_ble_event *e; (e = next(until));) {
        if (e->type == SS_BLE_EVENT_GATT_DONE) { if (us) *us = now() - t; return e->status; }
        if (e->type == SS_BLE_EVENT_DISCONNECTED) { disconnected(e); return 0x200; }
        switch (op->kind) {
        case SS_BLE_DISCOVER_SERVICES: service(e); break;
        case SS_BLE_DISCOVER_CHARACTERISTICS: characteristic(e); break;
        case SS_BLE_DISCOVER_DESCRIPTORS: descriptor(e); break;
        case SS_BLE_READ: value(e); break;
        default: break;
        }
    }
    return 0x200;
}
static void wait_transport(uint64_t until)
{
    /* A valid request can leave the current data length unchanged. Allow
     * one supervision period for each direction before starting the burst. */
    const uint64_t settle = now() + 20000u * result.link.supervision;
    if (until > settle) until = settle;
    const struct ss_ble_transport *s = &result.stream.transport;
    while (now() < until) {
        while (ss_ble_event(&event) == 1)
            if (!background(&event) && event.type == SS_BLE_EVENT_DISCONNECTED) { disconnected(&event); return; }
        if (s->tx_phy && s->peer_status != SS_BLE_TRANSPORT_PENDING &&
            s->phy_status != SS_BLE_TRANSPORT_PENDING && s->length_status != SS_BLE_TRANSPORT_PENDING &&
            (s->length_status || s->length.tx_octets > 27 || s->length.rx_octets > 27))
            return;
        if (now() < until) wait(until);
    }
}
static int exact_interval(uint64_t until)
{
    struct interval_summary *s = &result.exact;
    const uint16_t held = s->requested_interval;
    if (result.stream.latest_interval != held || current_latency) {
        const struct ss_ble_params wanted = {
            .interval_min = held, .interval_max = held,
            .supervision = result.link.supervision,
        };
        /* The requested instant must be at least six connection events
         * ahead. Keep two supervision periods for the complete exchange. */
        const uint64_t start = now();
        const uint64_t settle = start + 20000u * wanted.supervision;
        if (until > settle) until = settle;
        const uint32_t timeout_ms = until > start ? (uint32_t)((until - start) / 1000u) : 0;
        s->requested = 1;
        if (!timeout_ms || ss_ble_update_params(link, &wanted, timeout_ms) != 1) return 0;
        while (now() < until) {
            while (ss_ble_event(&event) == 1) {
                if (background(&event)) continue;
                if (event.type == SS_BLE_EVENT_DISCONNECTED) { disconnected(&event); return 0; }
                if (event.type != SS_BLE_EVENT_PARAM_UPDATE_DONE) continue;
                s->update_status = event.status;
                s->update_interval = event.params.interval_min;
                s->update_latency = event.params.latency;
                s->command_status = event.event_type;
                if (event.token >= timing_generation) {
                    result.stream.latest_interval = s->update_interval;
                    current_latency = s->update_latency;
                    timing_generation = event.token;
                }
            }
            if (s->update_status != 0x200) break;
            if (now() < until) wait(until);
        }
        if (s->update_status == 0x200) s->update_status = SS_BLE_PARAM_UPDATE_TIMEOUT;
        if (s->update_status || s->command_status || s->update_interval != held || s->update_latency)
            return 0;
    }
    const struct ss_ble_transport *transport = &result.stream.transport;
    s->start_interval = result.stream.latest_interval;
    s->start_latency = current_latency;
    s->start_generation = timing_generation;
    s->started = s->start_interval == held && !s->start_latency && !s->reply_failed &&
        transport->tx_phy == 2 && transport->rx_phy == 2 &&
        transport->length.tx_octets == 251 && transport->length.rx_octets == 251;
    return s->started;
}
static void write_stream(uint64_t until)
{
    struct stream_summary *s = &result.stream;
    struct ss_ble_tx_pacing before = {0}, after = {0};
    (void)ss_ble_tx_pacing(&before);
    const uint64_t started = now();
    uint8_t packet[STREAM_CHUNK];
    for (unsigned seq = 0; seq < STREAM_COUNT; ++seq) {
        if (now() >= until) break;
        const unsigned length = stream_size(seq);
        packet[0]=(uint8_t)seq;packet[1]=(uint8_t)(seq>>8);
        for (unsigned i = 2; i < length; ++i) packet[i] = note_byte(seq, i);
        const struct ss_ble_gatt_op op = {.kind = SS_BLE_WRITE_COMMAND, .handle = handles.command,
                                         .length = (uint16_t)length, .data = packet};
        s->command_status = gatt(&op, 0);
        if (s->command_status) break;
        ++s->commands;
        s->command_bytes += length;
    }
    s->command_us = now() - started;
    if (ss_ble_tx_pacing(&after) == 1) {
        result.pacing.tx_nocp_events = after.nocp_events - before.nocp_events;
        result.pacing.tx_nocp_packets = after.nocp_packets - before.nocp_packets;
        result.pacing.tx_credit_stalls = after.credit_stalls - before.credit_stalls;
        result.pacing.tx_slot_stalls = after.slot_stalls - before.slot_stalls;
    }
}
static void exchange(uint64_t until)
{
    struct link_summary *l = &result.link;
    struct ss_ble_gatt_op op = {.kind = SS_BLE_DISCOVER_SERVICES, .start = 1, .end = 0xffff, .uuid_length = 16};
    memcpy(op.uuid, in->service, 16);
    uint64_t t = now();
    l->discover_status = gatt(&op, 0);
    if (l->discover_status || !handles.start) return;
    op = (struct ss_ble_gatt_op){.kind = SS_BLE_DISCOVER_CHARACTERISTICS, .start = handles.start, .end = handles.end};
    if ((l->discover_status = gatt(&op, 0))) return;
    if (!handles.notifying || handles.notifying >= handles.end) { l->discover_status = 0x100; return; }
    op = (struct ss_ble_gatt_op){.kind = SS_BLE_DISCOVER_DESCRIPTORS, .start = (uint16_t)(handles.notifying + 1),
                                 .end = handles.end};
    if ((l->discover_status = gatt(&op, 0))) return;
    l->discover_us = now() - t;
    if (!handles.readable || !handles.writable || !handles.cccd) { l->discover_status = 0x100; return; }
    op = (struct ss_ble_gatt_op){.kind = SS_BLE_READ, .handle = handles.readable};
    l->read_status = gatt(&op, &l->read_us);
    static uint8_t written[WRITE_BYTES];
    for (unsigned i = 0; i < WRITE_BYTES; ++i) written[i] = write_byte(i);
    op = (struct ss_ble_gatt_op){.kind = SS_BLE_WRITE, .handle = handles.writable, .length = WRITE_BYTES, .data = written};
    l->write_status = gatt(&op, &l->write_us);
    if (in->stream) {
        if (!handles.command) return;
        wait_transport(until);
        if (in->stream == STREAM_EXACT && (result.exact.closed || !exact_interval(until))) return;
        write_stream(until);
        if (result.stream.command_bytes != STREAM_BYTES) return;
    }
    /* Subscribe: notifications on in the Client Characteristic Configuration (Vol 3 Part G 3.3.3.3). */
    static const uint8_t notify[2] = {0x01, 0x00};
    op = (struct ss_ble_gatt_op){.kind = SS_BLE_WRITE, .handle = handles.cccd, .length = 2, .data = notify};
    l->subscribe_status = gatt(&op, &l->subscribe_us);
    if (l->subscribe_status) return;
    t = now();
    struct ss_bluetooth_status s;
    if (!measured) {
        /* The hold: no event taken until the ring holds as many as declared and a second has passed. */
        uint64_t full_at = 0;
        for (;;) {
            if (ss_bluetooth_status(&s) != 1) ss_fail(3);
            if (!full_at && s.events_max >= EVENTS) full_at = now();
            if ((full_at && now() >= full_at + HOLD_US) || now() >= until) break;
            wait(full_at ? full_at + HOLD_US : now() + 50000);
        }
        l->hold_events = s.events_max;
    }
    /* Then every queued notification, until each of the peer's is received or counted as dropped. */
    for (;;) {
        if (ss_bluetooth_status(&s) != 1) ss_fail(3);
        if (l->notifications + s.frames_overflow >= in->notifications) break;
        if (ss_ble_event(&event) == 1) {
            if (background(&event)) continue;
            if (event.type == SS_BLE_EVENT_DISCONNECTED) { disconnected(&event); return; }
            continue;
        }
        if (now() >= until) break;
        wait(until);
    }
    l->notify_us = now() - t;
    l->overflow = s.frames_overflow;
    op = (struct ss_ble_gatt_op){.kind = SS_BLE_READ, .handle = handles.readable};
    l->reread_status = gatt(&op, 0);
}
static void connect_and_exchange(uint64_t until)
{
    struct link_summary *l = &result.link;
    if (!result.scan.found) return;
    const uint64_t t = now();
    int r;
    const uint16_t held = in->stream == STREAM_EXACT ? result.exact.requested_interval : MIN_INTERVAL;
    const struct ss_ble_params fast = {.interval_min = held, .interval_max = held, .supervision = SUPERVISION};
    const struct ss_ble_params *params = measured ? &fast : NULL;
    while (!(r = ss_ble_connect(target.type, target.address, params, CONNECT_MS, &link))) wait(until);
    memset(&target, 0, sizeof(target));
    if (r < 0) return;
    const struct ss_ble_event *e = next(until);
    if (!e || e->type != SS_BLE_EVENT_CONNECTED) return;
    l->connect_status = e->status;
    if (e->status) return;
    l->connect_us = now() - t;
    l->connected = 1;
    l->mtu = e->mtu;
    l->interval = e->params.interval_min; l->latency = e->params.latency; l->supervision = e->params.supervision;
    result.stream.initial_interval = e->initial_interval;
    result.stream.latest_interval = l->interval;
    current_latency = l->latency;
    timing_generation = e->token;
    exchange(until);
    const uint64_t c = now();
    if (ss_ble_disconnect(link) == 1)
        for (const struct ss_ble_event *d; (d = next(until));)
            if (d->type == SS_BLE_EVENT_DISCONNECTED) { disconnected(d); break; }
    l->close_us = now() - c;
}
static void ready_controller(struct ss_radio_status *radio, struct ss_bluetooth_status *bluetooth)
{
    for (;;) {
        ss_radio_status(radio);
        if (radio->failed || !ss_bluetooth_status(bluetooth) ||
            bluetooth->state == SS_BLUETOOTH_FAILED) ss_fail(3);
        if (radio->done && bluetooth->state == SS_BLUETOOTH_READY) break;
        wait(UINT64_MAX);
    }
    if (bluetooth->fault || bluetooth->restarts) ss_fail(9);
}

static const struct ss_ble_scan request = {.interval = SCAN_SLOTS, .window = SCAN_SLOTS,
                                           .min_rssi = -128, .duration_ms = 100};

static uint64_t transmitted(void)
{
    struct ss_bluetooth_measurement sample;
    if (!ss_bluetooth_measurement(&sample)) ss_fail(8);
    return sample.tx_bytes;
}

void bt_check_le_credit(void)
{
    struct {
        struct ss_radio_status radio;
        struct ss_bluetooth_status bluetooth;
        uint64_t elapsed_us[2], tx_bytes[2];
        uint32_t status[2];
    } out = {0};
    ready_controller(&out.radio, &out.bluetooth);
    uint64_t before = transmitted();
    for (unsigned i = 0; i < 2; ++i) {
        if (ss_ble_measure_filtered_scan(i == 0) != (i == 1)) ss_fail(15);
        const uint64_t start = now();
        if (ss_ble_scan(&request) != 1) ss_fail(10);
        /* Allow 2 s per command plus scheduling and the second scan's 100 ms. */
        const uint64_t until = start + (i ? 7000000 : 5000000);
        while (!ss_ble_event(&event)) wait(until);
        if (event.type != SS_BLE_EVENT_SCAN_DONE) ss_fail(12);
        out.elapsed_us[i] = now() - start;
        out.status[i] = event.status;
        const uint64_t after = transmitted();
        out.tx_bytes[i] = after - before;
        before = after;
        if (!ss_bluetooth_status(&out.bluetooth) || out.bluetooth.state != SS_BLUETOOTH_READY ||
            out.bluetooth.fault || out.bluetooth.restarts) ss_fail(11);
        /* H4 command type, opcode, length and seven parameters. */
        if (!i && (event.status != 0x1f || out.tx_bytes[i] != 11)) ss_fail(13);
    }
    ss_finish(&out, sizeof(out));
}

/* Keep the first scan's terminal event queued until the owner restarts.
 * Taking it earlier could wake the owner and hide a missing deadline. */
void bt_check_le_restart(void)
{
    struct {
        struct ss_radio_status radio;
        struct ss_bluetooth_status bluetooth;
        uint64_t start_us, rescan_us;
        uint32_t failed_scan, fresh_scan;
    } out = {0};
    ready_controller(&out.radio, &out.bluetooth);
    ss_ble_fail_scan_disable_once();
    out.start_us = now();
    if (ss_ble_scan(&request) != 1) ss_fail(10);
    /* Three commands at 2 s each, 100 ms scan, 1 s backoff and 10 s
     * identification leave 900 ms for teardown, port setup and scheduling. */
    const uint64_t until = out.start_us + 18000000;
    for (;;) {
        wait(until);
        if (!ss_bluetooth_status(&out.bluetooth) || out.bluetooth.state == SS_BLUETOOTH_FAILED) ss_fail(11);
        if (out.bluetooth.state == SS_BLUETOOTH_READY && out.bluetooth.restarts) break;
    }
    do {
        if (ss_ble_event(&event) != 1) ss_fail(12);
    } while (event.type == SS_BLE_EVENT_SCAN_REPORT);
    if (event.type != SS_BLE_EVENT_SCAN_DONE || event.status != 0x1f) ss_fail(12);
    out.failed_scan = event.status;
    const uint64_t start = now();
    if (ss_ble_scan(&request) != 1) ss_fail(13);
    for (;;) {
        if (!ss_ble_event(&event)) { wait(start + 7000000); continue; }
        if (event.type == SS_BLE_EVENT_SCAN_REPORT) continue;
        if (event.type != SS_BLE_EVENT_SCAN_DONE) ss_fail(14);
        out.fresh_scan = event.status;
        out.rescan_us = now() - start;
        break;
    }
    if (!ss_bluetooth_status(&out.bluetooth)) ss_fail(3);
    ss_finish(&out, sizeof(out));
}

void bt_check_le_run(const struct bt_check_input *input, int report_measurement)
{
    if (input->peer_bytes == sizeof(struct bluetooth_peripheral_input))
        bluetooth_check_peripheral(input->peer, input->peer_bytes);
    if (report_measurement && input->peer_bytes == sizeof(struct bluetooth_peripheral_exact_input))
        bluetooth_check_peripheral(input->peer, input->peer_bytes);
    if (input->peer_bytes != sizeof(struct peer_input)) ss_fail(6);
    in = input->peer;
    measured = report_measurement;
    if (!measured && in->stream) ss_fail(6);
    if ((in->stream == STREAM || in->stream == STREAM_EXACT) &&
        in->notifications == STREAM_COUNT && in->length == STREAM_CHUNK) {
        result.stream.requested_bytes = STREAM_BYTES;
        result.stream.command_status = 0x200;
        result.exact.update_status = 0x200;
        result.exact.command_status = 0xff;
        if (in->stream == STREAM_EXACT) {
            const uint16_t held = in->held_interval ? in->held_interval : MIN_INTERVAL;
            if (held < MIN_INTERVAL || held > MAX_HELD_INTERVAL) ss_fail(6);
            result.exact.requested_interval = held;
        }
    } else if (in->stream) ss_fail(6);
    /* Every step starts as not reached, so a run that stops early never reads as a success. */
    struct link_summary *l = &result.link;
    l->connect_status = l->discover_status = l->read_status = l->write_status = l->subscribe_status = 0x200;
    l->reread_status = 0x200;
    result.scan.done_status = 0x200;
    const uint64_t until = UINT64_MAX;
    for (;;) {
        if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
        /* A failed radio ends the check: the Bluetooth service then reports its radio fault. */
        if (result.bluetooth.state != SS_BLUETOOTH_STARTING) break;
        wait(until);
    }
    if (result.bluetooth.state == SS_BLUETOOTH_READY) {
        scan(until);
        connect_and_exchange(until);
    }
    memset(&event, 0, sizeof(event)); /* the peer's address and values stay inside this run */
    memset(&target, 0, sizeof(target));
    /* result.radio stays zero: the case does not use the Wi-Fi station. */
    if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
    const size_t bytes = in->stream == STREAM_EXACT ? sizeof(result) :
        in->stream == STREAM ? offsetof(struct bluetooth_check_result, exact) :
        report_measurement ? offsetof(struct bluetooth_check_result, stream) :
        offsetof(struct bluetooth_check_result, measurement);
    if ((report_measurement || in->stream) && result.bluetooth.state == SS_BLUETOOTH_READY &&
        !ss_bluetooth_measurement(&result.measurement)) ss_fail(8);
    ss_finish(&result, bytes);
}
