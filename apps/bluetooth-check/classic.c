/* SPDX-License-Identifier: Apache-2.0 */
#include "cases.h"
#include "sunstone_app.h"
#include "sunstone_ble.h"
#include "sunstone_classic.h"

#include <string.h>

static const uint8_t serial_payload[] = {0x53, 0x75, 0x6e, 0x73, 0x74, 0x6f, 0x6e, 0x65};
static const uint8_t keyboard[] = {1, 0, 0, 4, 0, 0, 0, 0, 0};
static const uint8_t gamepad[] = {2, 1, 2, 0xfd};
enum { CLOSE_US = 5000000, DEVICE_INITIATES_HID = 0x80, SPP_WINDOW = 32 };
/* One peer, two HID channels plus concurrent SDP, one saved identity, and a 32-frame
 * window (~32 KiB, ~120 ms at 3-DH5) for coalesced RX grants and controller-bounded TX. */
SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX_NAMED(bt_check_classic_declaration,
    1, 3, 0, 1, SS_CLASSIC_HID | SS_CLASSIC_SPP, SPP_WINDOW, SPP_WINDOW, SS_CLASSIC_SPP_FRAME_MAX);

struct fixture_input {
    uint8_t uuid[16], profile, inquiry_periods;
};
struct fixture_result {
    uint32_t status, profile, connected, encrypted, restored, bonded;
    uint32_t descriptor, keyboard, gamepad, serial_in, serial_out, disconnected;
    uint32_t failure_event, failure_detail;
    uint64_t elapsed_us, connected_us, data_us;
    struct ss_classic_pairing_trace pairing;
    struct ss_classic_inquiry_trace inquiry;
};
_Static_assert(sizeof(struct fixture_result) == 96, "host result layout");

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
struct speed_result {
    struct fixture_result app;
    uint32_t expected, first_bytes;
    uint64_t request_us, first_us;
    struct ss_bluetooth_measurement before, after;
    struct ss_classic_spp_measurement spp;
    struct ss_classic_tx_diag tx_diag;
};
_Static_assert(offsetof(struct speed_result, tx_diag) == 632, "host tx_diag offset");
_Static_assert(sizeof(struct speed_result) == 960, "host measurement layout");

static uint8_t stream_byte(uint32_t index)
{
    const uint32_t bits = (index * UINT32_C(2654435761)) ^ ((index >> 8) * UINT32_C(2246822519));
    return (uint8_t)(bits >> 24);
}

static int stream_matches(const uint8_t *data, uint32_t start, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i)
        if (data[i] != stream_byte(start + (uint32_t)i)) return 0;
    return 1;
}

static void stream_fill(uint8_t *data, uint32_t start, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i)
        data[i] = stream_byte(start + (uint32_t)i);
}
#endif

static uint64_t now(void)
{
    return ss_counter_ticks() / 24u;
}

void bt_check_classic_run(const struct bt_check_input *in)
{
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    struct speed_result speed = {0};
#endif
    struct fixture_result result = {0};
    const uint64_t started = now();
    if (in->peer_bytes != sizeof(struct fixture_input))
        ss_fail(1);
    const struct fixture_input *input = in->peer;
    /* The run has no deadline of its own beyond each operation's: it ends when it completes, or the OS's stop parks it.
     * Once complete, the link has CLOSE_US to close. */
    const uint64_t deadline = UINT64_MAX;
    uint64_t close_by = UINT64_MAX;
    uint32_t expected_serial = sizeof(serial_payload);
    uint32_t expected_tx = sizeof(serial_payload);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    uint32_t tx_stream = 0, tx_queued = 0, tx_mtu = 0;
    uint32_t tx_inflight[SPP_WINDOW] = {0};
    unsigned tx_head = 0, tx_tail = 0;
    static uint8_t tx_frame[SS_CLASSIC_SPP_FRAME_MAX];
#endif
    if (input->profile != SS_CLASSIC_HID && input->profile != SS_CLASSIC_SPP &&
        input->profile != (SS_CLASSIC_HID | DEVICE_INITIATES_HID))
        ss_fail(2);
    result.profile = input->profile & ~DEVICE_INITIATES_HID;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    /* /input/expected: the byte count the peer sends, or two counts of which one is zero (received, sent). */
    if (in->second_bytes) {
        if (result.profile != SS_CLASSIC_SPP) ss_fail(2);
        if (in->second_bytes == sizeof(speed.expected)) {
            memcpy(&speed.expected, in->second, sizeof(speed.expected));
            if (!speed.expected) ss_fail(2);
            expected_serial = speed.expected;
        } else if (in->second_bytes == 2u * sizeof(speed.expected)) {
            uint32_t counts[2] = {0};
            memcpy(counts, in->second, sizeof(counts));
            if ((counts[0] != 0) == (counts[1] != 0)) ss_fail(2);
            if (counts[0]) {
                speed.expected = counts[0];
                expected_serial = counts[0];
            } else {
                speed.expected = counts[1];
                tx_stream = counts[1];
                expected_tx = counts[1];
            }
        } else {
            ss_fail(2);
        }
    }
#endif

    struct ss_classic_peer peer = {.allow_just_works = 1, .minimum_security = 2,
        .accept_hid_channels = (input->profile & DEVICE_INITIATES_HID) != 0};
    struct ss_classic_discovery disc = {.periods = input->inquiry_periods, .filter = SS_CLASSIC_FILTER_UUID};
    memcpy(disc.uuid, input->uuid, sizeof(disc.uuid));
    int requested = 0, discovered = 0, found = 0, closing = 0;
    int8_t best_rssi = INT8_MIN;
    while (!result.status && !result.disconnected && (!closing || now() < close_by)) {
        struct ss_bluetooth_status controller = {0};
        if (ss_bluetooth_status(&controller) != 1 || controller.state == SS_BLUETOOTH_FAILED) {
            result.status = 3;
            result.failure_detail = controller.fault_detail;
            break;
        }
        if (!requested) {
            requested = discovered ?
                ss_classic_connect(&peer, (enum ss_classic_profile)result.profile, NULL, 0, 0, deadline) :
                ss_classic_discover(&disc, deadline);
            if (requested < 0) { result.status = 4; break; }
        }
        while (requested == 1) {
            const struct ss_classic_event *event = ss_classic_event();
            if (!event) break;
            if (event->status) {
                result.status = 5;
                result.failure_event = event->type;
                result.failure_detail = event->status;
            }
            switch (event->type) {
            case SS_CLASSIC_DISCOVERED:
                if (event->length >= sizeof(struct ss_classic_discovered)) {
                    struct ss_classic_discovered d = {0};
                    memcpy(&d, event->data, sizeof(d));
                    if (!found || ((d.flags & SS_CLASSIC_FOUND_RSSI) && d.rssi > best_rssi)) {
                        memcpy(peer.address, d.address, sizeof(peer.address));
                        peer.page_scan_mode = d.page_scan_mode;
                        peer.clock_offset = d.clock_offset;
                        best_rssi = d.rssi;
                        found = 1;
                    }
                }
                break;
            case SS_CLASSIC_DISCOVERY_DONE:
                if (event->length == sizeof(result.inquiry))
                    memcpy(&result.inquiry, event->data, sizeof(result.inquiry));
                if (!found) {
                    result.status = 5;
                    result.failure_event = SS_CLASSIC_DISCOVERY_DONE;
                    result.failure_detail = 0x102u;
                    ++result.disconnected;
                } else {
                    discovered = 1;
                    requested = 0;
                }
                break;
            case SS_CLASSIC_ENCRYPTED:
                ++result.encrypted;
                result.restored += event->restored;
                break;
            case SS_CLASSIC_BONDED:
                if (event->length != sizeof(struct ss_classic_bond)) result.status = 6;
                ++result.bonded;
                break;
            case SS_CLASSIC_HID_DESCRIPTOR:
                if (!event->length) result.status = 7;
                result.descriptor += (uint32_t)event->length;
                break;
            case SS_CLASSIC_CONNECTED:
                if (!result.encrypted) result.status = 8;
                ++result.connected;
                result.connected_us = now() - started;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                if (speed.expected) {
                    if (ss_bluetooth_measurement(&speed.before) != 1) {
                        result.status = 16;
                        break;
                    }
                    speed.request_us = now() - started;
                }
#endif
                if (result.profile == SS_CLASSIC_SPP) {
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                    if (tx_stream) {
                        const size_t mtu = ss_classic_tx_mtu();
                        if (!mtu || mtu > sizeof(tx_frame)) result.status = 9;
                        else tx_mtu = (uint32_t)mtu;
                    } else
#endif
                        if (ss_classic_send(serial_payload, sizeof(serial_payload), UINT64_MAX) != 1)
                            result.status = 9;
                }
                break;
            case SS_CLASSIC_HID_REPORT:
                if (event->length == sizeof(keyboard) && !memcmp(event->data, keyboard, sizeof(keyboard)))
                    ++result.keyboard;
                else if (event->length == sizeof(gamepad) && !memcmp(event->data, gamepad, sizeof(gamepad)))
                    ++result.gamepad;
                else
                    result.status = 10;
                result.data_us = now() - started;
                break;
            case SS_CLASSIC_SPP_DATA:
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                if (speed.expected && !tx_stream) {
                    if (!event->length || event->length > expected_serial - result.serial_in ||
                        !stream_matches(event->data, result.serial_in, event->length)) {
                        result.status = 11;
                        break;
                    }
                    result.data_us = now() - started;
                    if (!result.serial_in) {
                        speed.first_bytes = (uint32_t)event->length;
                        speed.first_us = result.data_us;
                    }
                    result.serial_in += (uint32_t)event->length;
                    break;
                }
#endif
                if (event->length != sizeof(serial_payload) ||
                    memcmp(event->data, serial_payload, sizeof(serial_payload)))
                    result.status = 11;
                result.serial_in += (uint32_t)event->length;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                if (!tx_stream)
#endif
                    result.data_us = now() - started;
                break;
            case SS_CLASSIC_TRANSMITTED:
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                if (tx_stream) {
                    if (tx_head == tx_tail) { result.status = 9; break; }
                    const uint32_t chunk = tx_inflight[tx_tail++ % SPP_WINDOW];
                    result.data_us = now() - started;
                    if (!result.serial_out) {
                        speed.first_bytes = chunk;
                        speed.first_us = result.data_us;
                    }
                    result.serial_out += chunk;
                    break;
                }
#endif
                result.serial_out += sizeof(serial_payload);
                break;
            case SS_CLASSIC_DISCONNECTED:
                ++result.disconnected;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                if (speed.expected && !event->status &&
                    (ss_classic_spp_measurement(&speed.spp) != 1 ||
                     ss_classic_tx_diag(&speed.tx_diag) != 1))
                    result.status = 16;
#endif
                if (event->length == sizeof(result.pairing))
                    memcpy(&result.pairing, event->data, sizeof(result.pairing));
                else if (event->length)
                    result.status = 16;
                break;
            default:
                result.status = 12;
                break;
            }
            if (ss_classic_event_release(event) != 1) result.status = 13;
            if (result.status) break;
        }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        while (!result.status && tx_stream && tx_mtu && result.connected && !closing &&
               tx_queued < tx_stream && tx_head - tx_tail < SPP_WINDOW) {
            const uint32_t remaining = tx_stream - tx_queued;
            const uint32_t chunk = remaining < tx_mtu ? remaining : tx_mtu;
            stream_fill(tx_frame, tx_queued, chunk);
            const int sent = ss_classic_send(tx_frame, chunk, UINT64_MAX);
            if (sent < 0) { result.status = 9; break; }
            if (!sent) break;
            tx_inflight[tx_head++ % SPP_WINDOW] = chunk;
            tx_queued += chunk;
        }
#endif
        const int complete = result.profile == SS_CLASSIC_HID ?
            result.descriptor && result.keyboard && result.gamepad :
            result.serial_in == expected_serial && result.serial_out == expected_tx;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        if (complete && !closing && speed.expected && ss_bluetooth_measurement(&speed.after) != 1)
            result.status = 16;
#endif
        if (complete && !closing && ss_classic_disconnect(CLOSE_US) != 1)
            result.status = 14;
        if (complete && !closing) close_by = now() + CLOSE_US;
        closing |= complete;
        if (!result.status && !result.disconnected) {
            ss_progress();
            ss_wait_until(closing ? close_by : deadline);
        }
    }
    if (!result.status && (!result.disconnected || !result.encrypted || !result.bonded ||
        (result.profile == SS_CLASSIC_HID && (!result.descriptor || !result.keyboard || !result.gamepad)) ||
        (result.profile == SS_CLASSIC_SPP && (result.serial_in != expected_serial ||
                                            result.serial_out != expected_tx))))
        result.status = 15;
    result.elapsed_us = now() - started;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    if (speed.expected) {
        speed.app = result;
        ss_finish(&speed, sizeof(speed));
    }
#endif
    ss_finish(&result, sizeof(result));
}
