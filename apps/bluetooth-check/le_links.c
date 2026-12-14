/* SPDX-License-Identifier: Apache-2.0 */
#include "cases.h"
#include "sunstone_app.h"
#include "sunstone_ble.h"

#include <string.h>

enum { BOARD_PEER, BLUEZ_PEER, PEERS };
/* Each concurrent ATT procedure can queue a value and its completion. */
SS_BLE_DECLARE_NAMED(bt_check_le_links_declaration, SS_BLE_CENTRAL, PEERS, 2 * PEERS, 0, 247);

enum { UUID_BYTES = 16, SEED_BYTES = 16, NONCE_BYTES = 12, READ_BYTES = 300, BLUEZ_WRITE_BYTES = 200 };
enum { NOT_REACHED = 0x200, BAD_EVENT = 0x201 };
enum { RADIO = 1, SCAN, CONNECT, SET_PARAMS, DISCOVER, READ, WRITE, DISCONNECT };
/* Linux LE general discovery, plus the link attempt bound used by the
 * existing peripheral fixture. The 5 s close reserve covers HCI and retirement. */
enum { SCAN_MS = 10240, CONNECT_MS = 8000, CLOSE_US = 5000000 };
enum { FIRST_INTERVAL = 6 }; /* Core Vol 4 Part E 7.8.12, in 1.25 ms units. */

struct peer_input {
    uint8_t service[UUID_BYTES], readable[UUID_BYTES], writable[UUID_BYTES], seed[SEED_BYTES];
};
struct fixture_input {
    uint8_t nonce[NONCE_BYTES];
    struct peer_input peer[PEERS];
};
struct peer_result {
    uint32_t scan, connect, discover, read, write, disconnected;
    uint32_t initial_interval, delivered_interval, latest_interval, updates;
    uint32_t request_min, request_max, requests, matching_bytes;
};
struct fixture_result {
    uint32_t error, peer, detail, peak, overlapping_rounds, frames_dropped, frames_overflow;
    uint32_t le_acl_bytes, le_acl_packets;
    struct peer_result links[PEERS];
    uint64_t overlap_us;
};

_Static_assert(sizeof(struct fixture_input) == 140, "host input size");
_Static_assert(sizeof(struct fixture_result) == 160, "host result size");

static struct fixture_result result;
static const struct fixture_input *input;
static struct ss_ble_event event;
static struct peer_state {
    unsigned link, open;
    uint16_t readable, writable;
} peers[PEERS];
static unsigned open_count;
static uint64_t overlap_started;

static uint64_t now(void)
{
    return ss_counter_ticks() / 24u;
}

static int problem(unsigned error, unsigned peer, unsigned detail)
{
    if (!result.error) {
        result.error = error;
        result.peer = peer;
        result.detail = detail;
    }
    return 0;
}

/* Set once the links close: a stop of the OS ends the run, and the close then has CLOSE_US of its own. */
static int closing;

static int wait_until(uint64_t until)
{
    if (now() >= until || (!closing && ss_stop_requested()))
        return 0;
    ss_progress();
    ss_wait_until(until);
    return 1;
}

/* Scan, connect and ATT each share the queue with live links' updates. */
static int next(uint64_t until)
{
    for (;;) {
        if (!ss_ble_event(&event)) {
            struct ss_bluetooth_status status;
            if (!ss_bluetooth_status(&status) || status.state == SS_BLUETOOTH_FAILED ||
                !wait_until(until))
                return 0;
            continue;
        }
        if (event.type != SS_BLE_EVENT_PARAM_REQUEST && event.type != SS_BLE_EVENT_PARAMS_UPDATED &&
            event.type != SS_BLE_EVENT_DISCONNECTED)
            return 1;
        for (unsigned i = 0; i < PEERS; ++i) {
            if (!peers[i].open || peers[i].link != event.link)
                continue;
            struct peer_result *r = &result.links[i];
            if (event.type == SS_BLE_EVENT_PARAMS_UPDATED) {
                r->latest_interval = event.params.interval_min;
                ++r->updates;
            } else if (event.type == SS_BLE_EVENT_PARAM_REQUEST) {
                r->request_min = event.params.interval_min;
                r->request_max = event.params.interval_max;
                ++r->requests;
                int answer;
                while (!(answer = ss_ble_param_reply(event.link, 1, NULL)) && wait_until(until)) {}
                if (answer != 1)
                    problem(SET_PARAMS, i, BAD_EVENT);
            } else {
                if (open_count == PEERS)
                    result.overlap_us = now() - overlap_started;
                --open_count;
                peers[i].open = 0;
                r->disconnected = event.status;
                return 1;
            }
        }
    }
}

static int target(unsigned index)
{
    if (event.type != SS_BLE_EVENT_SCAN_REPORT || event.address_type > 1)
        return 0;
    if (index == BLUEZ_PEER)
        return event.event_type == 0; /* Filtered by the run's random service UUID. */
    /* The native fixture's scan response puts its random nonce in
     * 128-bit Service Data. The SDK filter only matches UUID lists. */
    return event.event_type == 4 && event.length == 30 && event.data[0] == 29 &&
           event.data[1] == 0x21 && !memcmp(event.data + 2, input->peer[index].service, UUID_BYTES) &&
           !memcmp(event.data + 2 + UUID_BYTES, input->nonce, NONCE_BYTES);
}

static int open_peer(unsigned index, uint64_t until)
{
    struct ss_ble_scan scan = {.interval = 0x12, .window = 0x12, .min_rssi = -128,
                              .duration_ms = SCAN_MS};
    scan.active = index == BOARD_PEER;
    if (!scan.active) {
        scan.uuid_length = UUID_BYTES;
        memcpy(scan.uuid, input->peer[index].service, UUID_BYTES);
    }
    if (ss_ble_scan(&scan) != 1)
        return problem(SCAN, index, BAD_EVENT);
    uint8_t address[6], address_type = 0;
    int found = 0;
    struct peer_result *r = &result.links[index];
    while (next(until)) {
        if (event.type == SS_BLE_EVENT_SCAN_DONE) {
            r->scan = event.status;
            break;
        }
        if (event.type == SS_BLE_EVENT_DISCONNECTED)
            return problem(SCAN, index, event.status);
        if (!found && target(index)) {
            memcpy(address, event.address, sizeof(address));
            address_type = event.address_type;
            found = 1;
            if (ss_ble_scan_stop() != 1)
                return problem(SCAN, index, BAD_EVENT);
        }
    }
    if (!found || r->scan)
        return problem(SCAN, index, r->scan ? r->scan : BAD_EVENT);

    const struct ss_ble_params requested = {.interval_min = FIRST_INTERVAL, .interval_max = FIRST_INTERVAL,
                                           .supervision = 0x2a};
    struct peer_state *peer = &peers[index];
    const int posted = ss_ble_connect(address_type, address, &requested, CONNECT_MS, &peer->link);
    memset(address, 0, sizeof(address));
    if (posted != 1)
        return problem(CONNECT, index, BAD_EVENT);
    while (next(until)) {
        if (event.type == SS_BLE_EVENT_DISCONNECTED)
            return problem(CONNECT, index, event.status);
        if (event.type != SS_BLE_EVENT_CONNECTED || event.link != peer->link)
            continue;
        r->connect = event.status;
        if (event.status)
            return problem(CONNECT, index, event.status);
        r->initial_interval = event.initial_interval;
        r->delivered_interval = r->latest_interval = event.params.interval_min;
        peer->open = 1;
        result.peak = ++open_count;
        if (open_count == PEERS)
            overlap_started = now();
        return 1;
    }
    return problem(CONNECT, index, NOT_REACHED);
}

static uint8_t write_byte(unsigned peer, unsigned i)
{
    const unsigned mask = peer == BOARD_PEER ? 29u * i + 1u : 13u * i + 7u;
    return (uint8_t)(input->peer[peer].seed[i % SEED_BYTES] ^ mask);
}

static int post(unsigned step, unsigned peer)
{
    struct ss_ble_gatt_op op = {.kind = SS_BLE_DISCOVER_CHARACTERISTICS, .start = 1, .end = 0xffff};
    const struct peer_state *state = &peers[peer];
    uint8_t written[BLUEZ_WRITE_BYTES];
    if (step == READ)
        op = (struct ss_ble_gatt_op){.kind = SS_BLE_READ, .handle = state->readable};
    else if (step == WRITE) {
        const unsigned length = peer == BOARD_PEER ? SEED_BYTES : BLUEZ_WRITE_BYTES;
        for (unsigned i = 0; i < length; ++i)
            written[i] = write_byte(peer, i);
        op = (struct ss_ble_gatt_op){.kind = SS_BLE_WRITE, .handle = state->writable,
                                    .length = (uint16_t)length, .data = written};
    }
    /* Posting copies writes to the owner mailbox. */
    return state->open && ss_ble_gatt(state->link, &op) == 1;
}

static int consume(unsigned step, unsigned peer, unsigned *complete)
{
    const struct peer_input *in = &input->peer[peer];
    struct peer_state *state = &peers[peer];
    struct peer_result *r = &result.links[peer];
    if (step == DISCOVER && event.type == SS_BLE_EVENT_GATT_CHARACTERISTIC && event.uuid_length == UUID_BYTES) {
        if (!memcmp(event.uuid, in->readable, UUID_BYTES))
            state->readable = event.value_handle;
        if (!memcmp(event.uuid, in->writable, UUID_BYTES))
            state->writable = event.value_handle;
    } else if (step == READ && event.type == SS_BLE_EVENT_GATT_VALUE) {
        if (event.length != READ_BYTES || event.handle != state->readable || r->matching_bytes)
            return problem(step, peer, BAD_EVENT);
        for (unsigned i = 0; i < READ_BYTES; ++i)
            if (event.data[i] != (uint8_t)(in->seed[i % SEED_BYTES] ^ (29u * i)))
                return problem(step, peer, BAD_EVENT);
        r->matching_bytes = event.length;
    } else if (event.type == SS_BLE_EVENT_GATT_DONE) {
        uint32_t *status = step == DISCOVER ? &r->discover : step == READ ? &r->read : &r->write;
        *status = event.status;
        if (event.status)
            return problem(step, peer, event.status);
        if ((step == DISCOVER && (!state->readable || !state->writable)) ||
            (step == READ && r->matching_bytes != READ_BYTES))
            return problem(step, peer, BAD_EVENT);
        *complete |= 1u << peer;
    }
    return 1;
}

static int exchange(unsigned step, uint64_t until)
{
    for (unsigned i = 0; i < PEERS; ++i)
        if (!post(step, i))
            return problem(step, i, BAD_EVENT);
    ++result.overlapping_rounds;
    unsigned complete = 0;
    while (complete != (1u << PEERS) - 1u && next(until)) {
        if (event.type == SS_BLE_EVENT_DISCONNECTED)
            return problem(step, PEERS, event.status);
        for (unsigned i = 0; i < PEERS; ++i)
            if (peers[i].link == event.link && !(complete & (1u << i)) && !consume(step, i, &complete))
                return 0;
    }
    return complete == (1u << PEERS) - 1u || problem(step, PEERS, NOT_REACHED);
}

void bt_check_le_links_run(const struct bt_check_input *in)
{
    if (in->peer_bytes != sizeof(*input))
        ss_fail(1);
    /* The run has no deadline of its own beyond each operation's: it ends when it completes or the OS stops. */
    const uint64_t until = UINT64_MAX;
    input = in->peer;
    for (unsigned i = 0; i < PEERS; ++i) {
        struct peer_result *r = &result.links[i];
        r->scan = r->connect = r->discover = r->read = r->write = r->disconnected = NOT_REACHED;
    }

    struct ss_bluetooth_status status = {0};
    while (ss_bluetooth_status(&status) && status.state == SS_BLUETOOTH_STARTING && wait_until(until)) {}
    if (!ss_bluetooth_status(&status) || status.state != SS_BLUETOOTH_READY)
        problem(RADIO, PEERS, status.fault_detail);
    else if (open_peer(BOARD_PEER, until) && open_peer(BLUEZ_PEER, until) &&
             exchange(DISCOVER, until) && exchange(READ, until))
        (void)exchange(WRITE, until);

    for (unsigned i = 0; i < PEERS; ++i)
        if (peers[i].open && ss_ble_disconnect(peers[i].link) != 1)
            problem(DISCONNECT, i, BAD_EVENT);
    closing = 1;
    const uint64_t close_by = now() + CLOSE_US;
    while (open_count && next(close_by)) {}
    if (open_count)
        problem(DISCONNECT, PEERS, NOT_REACHED);
    memset(&event, 0, sizeof(event));
    if (ss_bluetooth_status(&status)) {
        result.le_acl_bytes = status.le_acl_length;
        result.le_acl_packets = status.le_acl_packets;
        result.frames_dropped = status.frames_dropped;
        result.frames_overflow = status.frames_overflow;
    }
    ss_finish(&result, sizeof(result));
}
