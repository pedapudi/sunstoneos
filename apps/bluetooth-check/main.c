/* bluetooth-check: the application of the Bluetooth bring-up image (docs/designs/bluetooth-bringup.md). It waits until
 * the Bluetooth controller service is ready and runs a passive LE scan of DISCOVERY_MS with the OS's duplicate filter
 * (ss_bluetooth_scan_unique), counting reports by event type and address type and per responder. The session's one input names a peer for this run: an LE GATT service UUID, a
 * characteristic UUID in it and the characteristic's value (tools/bluetooth_peer.py advertises and serves them). The
 * application connects to the first advertiser whose advertising data lists that service, finds the service's handle
 * range (ATT Find By Type Value), reads the characteristic by its UUID (ATT Read By Type), compares the value with the
 * input, and disconnects. It finishes with the radio and Bluetooth status, the scan summary and the link summary. No
 * address, name or value leaves the application. The OS then closes UART1, shuts the module down and returns.
 * Its session grants the radio and bluetooth devices. */
#include "sunstone_app.h"
#include <string.h>

void bluetooth_check_main(const struct ss_grant *grant);
void bluetooth_check_init(void);

/* Linux's LE discovery length, DISCOV_LE_TIMEOUT (10,240 ms), and LE connection attempt bound, HCI_LE_CONN_TIMEOUT
 * (20 s, include/net/bluetooth/hci.h:448). */
#define DISCOVERY_MS 10240u
#define CONNECT_MS 20000u
/* Responders this application tells apart. More are counted in overflow, not dropped silently. */
#define RESPONDERS 256u
/* RSSI bins of 10 dB: below -90, -90 to -81, ..., -40 to -31, and -30 or stronger. */
#define BINS 8u
/* Reports per responder: 1, 2, 3 to 4, 5 to 8, 9 to 16, more than 16. */
#define REPEAT_BINS 6u
/* ATT (Core 5.4 Vol 3 Part F 3.4) and GATT (Vol 3 Part G 3.1, 4.4.2, 4.8.2). */
#define ATT_ERROR 0x01u
#define ATT_FIND_BY_TYPE_VALUE 0x06u
#define ATT_READ_BY_TYPE 0x08u
#define GATT_PRIMARY_SERVICE 0x2800u
/* ATT_MTU 23 (include/sunstone_app.h, ss_bluetooth_connect). */
#define MTU 23u

/* The run's input, written by tools/bluetooth_peer.py: UUIDs little-endian, as ATT carries them. */
struct peer_input {
    uint8_t service[16], characteristic[16], value[16];
};
struct scan_summary {
    uint32_t state, fault, status, reports, distinct, overflow, no_rssi;
    uint16_t histogram[BINS];           /* responders by strongest RSSI */
    uint16_t event_types[5];            /* reports by LE event type: ADV_IND, ADV_DIRECT_IND, ADV_SCAN_IND,
                                         * ADV_NONCONN_IND, SCAN_RSP */
    uint16_t address_types[4];          /* reports by address type: public, random, and the resolved forms */
    uint16_t repeats[REPEAT_BINS];      /* responders by their number of reports */
    uint16_t multi_type;                /* responders reported with more than one event type */
    uint16_t target_reports;            /* reports listing the run's service */
    uint16_t reserved;
};
/* found: an advertiser listed the service; connected: LE Connection Complete arrived; find_error and read_error: the
 * ATT error code, 0 for success, 0x100 for an unexpected response and 0x200 for a failed transaction. Times are
 * microseconds from the request to its result. */
struct link_summary {
    uint32_t found, address_type, connected, link_state, find_error, read_error;
    uint32_t service_start, service_end, value_handle, value_length, value_match, reserved;
    uint64_t connect_us, find_us, read_us, close_us;
};
struct bluetooth_check_result {
    struct ss_radio_status radio;
    struct ss_bluetooth_status bluetooth;
    struct scan_summary scan;
    struct link_summary link;
};
_Static_assert(sizeof(struct peer_input) == 48, "the input tools/bluetooth_peer.py writes");
_Static_assert(sizeof(struct ss_bluetooth_status) == 248, "the Bluetooth status layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct scan_summary) == 80, "the scan summary layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct link_summary) == 80, "the link summary layout of apps/bluetooth-check/host.py");
_Static_assert(sizeof(struct bluetooth_check_result) == 424, "bluetooth-check result size is the --result-bytes of its session");

static struct { uint8_t address[6], type, event_types; int8_t rssi; uint32_t reports; } seen[RESPONDERS];
/* The OS's duplicate filter for the scan: one 8-byte entry per responder this application tells apart. */
static uint64_t unique[RESPONDERS];
static struct { uint8_t address[6], type, found; } target;
static struct bluetooth_check_result result;

void bluetooth_check_init(void)
{
    ss_main_task(2, 4096, SS_CORE(2));
}
static uint64_t now(void) { return ss_counter_ticks() / 24; }
static void wait(uint64_t until)
{
    if (ss_live() < 0) ss_fail(1);
    ss_progress();
    if (now() >= until) ss_fail(4);
    ss_wait_until(until);
}
/* Whether the advertising data lists the 128-bit service UUID: AD types 0x06 (incomplete) and 0x07 (complete list of
 * 128-bit service UUIDs, Core Specification Supplement 1.1). */
static int lists(const struct ss_bluetooth_report *r, const uint8_t uuid[16])
{
    for (unsigned at = 0; at + 1 < r->data_length;) {
        const unsigned length = r->data[at], type = r->data[at + 1];
        if (!length || at + 1 + length > r->data_length) return 0;
        if (type == 0x06 || type == 0x07)
            for (unsigned u = at + 2; u + 16 <= at + 1 + length; u += 16)
                if (!memcmp(r->data + u, uuid, 16)) return 1;
        at += 1 + length;
    }
    return 0;
}
static void take(struct scan_summary *s, unsigned *count, const struct peer_input *in)
{
    struct ss_bluetooth_report r;
    while (ss_bluetooth_report(&r) == 1) {
        ++s->reports;
        if (r.rssi == 127) ++s->no_rssi;
        if (r.event_type < 5) ++s->event_types[r.event_type];
        if (r.address_type < 4) ++s->address_types[r.address_type];
        if (in && lists(&r, in->service)) {
            ++s->target_reports;
            /* Connectable undirected advertising only: the run's peer advertises with ADV_IND. */
            if (!target.found && r.event_type == 0 && r.address_type <= 1) {
                memcpy(target.address, r.address, 6);
                target.type = r.address_type;
                target.found = 1;
            }
        }
        unsigned i = 0;
        while (i < *count && (memcmp(seen[i].address, r.address, 6) || seen[i].type != r.address_type)) ++i;
        if (i == *count) {
            if (*count == RESPONDERS) { ++s->overflow; continue; }
            memcpy(seen[i].address, r.address, 6);
            seen[i].type = r.address_type;
            seen[i].rssi = r.rssi;
            ++*count;
        } else if (r.rssi != 127 && (seen[i].rssi == 127 || r.rssi > seen[i].rssi)) {
            seen[i].rssi = r.rssi;
        }
        ++seen[i].reports;
        if (r.event_type < 8) seen[i].event_types |= (uint8_t)(1u << r.event_type);
    }
}
static void discover(struct scan_summary *s, const struct peer_input *in, uint64_t until)
{
    int started;
    while (!(started = ss_bluetooth_scan_unique(SS_BLUETOOTH_LE_PASSIVE, DISCOVERY_MS, unique, sizeof(unique))))
        wait(until);
    if (started < 0) { s->state = SS_BLUETOOTH_SCAN_FAILED; return; }
    unsigned count = 0;
    struct ss_bluetooth_status status;
    for (;;) {
        take(s, &count, in);
        if (ss_bluetooth_status(&status) != 1) ss_fail(3);
        if (status.scan_state != SS_BLUETOOTH_SCAN_RUNNING) break;
        wait(until);
    }
    take(s, &count, in);
    s->state = status.scan_state;
    s->fault = status.scan_fault;
    s->status = status.scan_status;
    s->distinct = count;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t n = seen[i].reports;
        unsigned bin = n <= 1 ? 0 : n == 2 ? 1 : n <= 4 ? 2 : n <= 8 ? 3 : n <= 16 ? 4 : 5;
        ++s->repeats[bin];
        if (seen[i].event_types & (seen[i].event_types - 1)) ++s->multi_type;
        if (seen[i].rssi == 127) continue;
        int b = (seen[i].rssi + 100) / 10;
        if (b < 0) b = 0;
        if (b > (int)BINS - 1) b = BINS - 1;
        ++s->histogram[b];
    }
}
static uint32_t link_state(void)
{
    struct ss_bluetooth_status status;
    if (ss_bluetooth_status(&status) != 1) ss_fail(3);
    return status.link_state;
}
/* One ATT transaction: the response length, or -1 when it failed. */
static int transact(const uint8_t *request, size_t n, uint8_t response[MTU], uint64_t until)
{
    int r;
    while (!(r = ss_bluetooth_att_request(request, n))) wait(until);
    if (r < 0) return -1;
    while (!(r = ss_bluetooth_att_response(response, MTU))) wait(until);
    return r;
}
static uint32_t att_error(const uint8_t *response, int n, unsigned request)
{
    if (n < 0) return 0x200;
    if (n == 5 && response[0] == ATT_ERROR && response[1] == request) return response[4];
    return 0x100;
}
static void exchange(const struct peer_input *in, struct link_summary *l, uint64_t until)
{
    uint8_t request[MTU], response[MTU];
    /* Find By Type Value: the primary service declaration whose value is the service UUID, over all handles. */
    request[0] = ATT_FIND_BY_TYPE_VALUE;
    request[1] = 0x01; request[2] = 0x00; request[3] = 0xff; request[4] = 0xff;
    request[5] = (uint8_t)GATT_PRIMARY_SERVICE; request[6] = (uint8_t)(GATT_PRIMARY_SERVICE >> 8);
    memcpy(request + 7, in->service, 16);
    uint64_t t = now();
    int n = transact(request, 23, response, until);
    l->find_us = now() - t;
    if (n >= 5 && response[0] == ATT_FIND_BY_TYPE_VALUE + 1 && (n - 1) % 4 == 0) {
        l->service_start = (uint32_t)(response[1] | response[2] << 8);
        l->service_end = (uint32_t)(response[3] | response[4] << 8);
    } else {
        l->find_error = att_error(response, n, ATT_FIND_BY_TYPE_VALUE);
        return;
    }
    /* Read By Type with the characteristic UUID over the service's range: GATT's Read Using Characteristic UUID. */
    request[0] = ATT_READ_BY_TYPE;
    request[1] = (uint8_t)l->service_start; request[2] = (uint8_t)(l->service_start >> 8);
    request[3] = (uint8_t)l->service_end; request[4] = (uint8_t)(l->service_end >> 8);
    memcpy(request + 5, in->characteristic, 16);
    t = now();
    n = transact(request, 21, response, until);
    l->read_us = now() - t;
    if (n >= 4 && response[0] == ATT_READ_BY_TYPE + 1 && response[1] >= 2 && 2 + response[1] <= n) {
        l->value_handle = (uint32_t)(response[2] | response[3] << 8);
        l->value_length = response[1] - 2u;
        l->value_match = l->value_length == sizeof(in->value) && !memcmp(response + 4, in->value, sizeof(in->value));
    } else {
        l->read_error = att_error(response, n, ATT_READ_BY_TYPE);
    }
    memset(response, 0, sizeof(response));
}
static void connect_and_read(const struct peer_input *in, struct link_summary *l, uint64_t until)
{
    l->found = target.found;
    if (!target.found) return;
    l->address_type = target.type;
    int r;
    while (!(r = ss_bluetooth_connect(target.type, target.address, CONNECT_MS))) wait(until);
    memset(&target, 0, sizeof(target));
    if (r < 0) return;
    uint32_t state;
    while ((state = link_state()) == SS_BLUETOOTH_LINK_CONNECTING) wait(until);
    l->connected = state == SS_BLUETOOTH_LINK_CONNECTED;
    if (!l->connected) return;
    exchange(in, l, until);
    const uint64_t t = now();
    if (link_state() == SS_BLUETOOTH_LINK_CONNECTED && ss_bluetooth_disconnect() != 1) ss_fail(5);
    while ((state = link_state()) == SS_BLUETOOTH_LINK_CONNECTED || state == SS_BLUETOOTH_LINK_CLOSING) wait(until);
    l->close_us = now() - t;
}
void bluetooth_check_main(const struct ss_grant *grant)
{
    if (!grant || !grant->finish_by_us || !(grant->devices & SS_DEVICE_BLUETOOTH)) ss_fail(2);
    if (grant->region_count < 1 || grant->regions[0].bytes != sizeof(struct peer_input)) ss_fail(6);
    const struct peer_input *in = grant->regions[0].base;
    const uint64_t until = grant->finish_by_us;
    for (;;) {
        if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
        ss_radio_status(&result.radio);
        /* A failed radio ends the check: the Bluetooth service then reports its radio fault. */
        if (result.bluetooth.state != SS_BLUETOOTH_STARTING) break;
        wait(until);
    }
    if (result.bluetooth.state == SS_BLUETOOTH_READY) {
        discover(&result.scan, in, until);
        connect_and_read(in, &result.link, until);
        result.link.link_state = link_state();
    }
    /* The radio station reports done once its stage limit is reached; the snapshot follows the link. */
    do {
        ss_radio_status(&result.radio);
        if (!result.radio.done) wait(until);
    } while (!result.radio.done);
    if (ss_bluetooth_status(&result.bluetooth) != 1) ss_fail(3);
    memset(seen, 0, sizeof(seen)); /* the responders' addresses stay inside this run */
    ss_finish(&result, sizeof(result));
}
