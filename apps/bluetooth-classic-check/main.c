/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_app.h"
#include "sunstone_ble.h"
#include "sunstone_classic.h"

#include <string.h>

static const uint8_t serial_payload[] = {0x53, 0x75, 0x6e, 0x73, 0x74, 0x6f, 0x6e, 0x65};
static const uint8_t keyboard[] = {1, 0, 0, 4, 0, 0, 0, 0, 0};
static const uint8_t gamepad[] = {2, 1, 2, 0xfd};
enum { CLOSE_US = 5000000, LINK_CLOSE_US = 1000000, DEVICE_INITIATES_HID = 0x80, SPP_WINDOW = 32 };
/* One peer, two HID channels plus concurrent SDP, one saved identity, and a 32-frame
 * window (~32 KiB, ~120 ms at 3-DH5) for coalesced RX grants and controller-bounded TX. */
SS_BLUETOOTH_CLASSIC_PROFILES(1, 3, 1, SS_CLASSIC_HID | SS_CLASSIC_SPP, SPP_WINDOW, SS_CLASSIC_SPP_FRAME_MAX);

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

void bluetooth_classic_check_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
}

void bluetooth_classic_check_main(const struct ss_grant *grant)
{
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    struct speed_result speed = {0};
#endif
    struct fixture_result result = {0};
    const uint64_t started = now();
    if (!grant || !(grant->devices & SS_DEVICE_BLUETOOTH) || !grant->region_count ||
        grant->regions[0].bytes != sizeof(struct fixture_input) ||
        grant->finish_by_us <= started + CLOSE_US + LINK_CLOSE_US)
        ss_fail(1);
    const struct fixture_input *input = grant->regions[0].base;
    const uint64_t deadline = grant->finish_by_us - CLOSE_US;
    /* Leave the owner's one-second ACL retirement window before we stop
     * accepting its terminal event. */
    const uint64_t connect_by = deadline - LINK_CLOSE_US;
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
    if (grant->region_count > 1) {
        if (result.profile != SS_CLASSIC_SPP) ss_fail(2);
        if (grant->regions[1].bytes == sizeof(speed.expected)) {
            memcpy(&speed.expected, grant->regions[1].base, sizeof(speed.expected));
            if (!speed.expected) ss_fail(2);
            expected_serial = speed.expected;
        } else if (grant->regions[1].bytes == 2u * sizeof(speed.expected)) {
            uint32_t counts[2] = {0};
            memcpy(counts, grant->regions[1].base, sizeof(counts));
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

    const struct ss_classic_peer peer = {.allow_just_works = 1, .minimum_security = 2,
        .accept_hid_channels = (input->profile & DEVICE_INITIATES_HID) != 0};
    int requested = 0, closing = 0;
    while (!result.status && !result.disconnected &&
           now() < (closing ? grant->finish_by_us : deadline)) {
        struct ss_bluetooth_status controller = {0};
        if (ss_bluetooth_status(&controller) != 1 || controller.state == SS_BLUETOOTH_FAILED) {
            result.status = 3;
            result.failure_detail = controller.fault_detail;
            break;
        }
        if (!requested) {
            const uint64_t at = now();
            if (at >= connect_by) { result.status = 4; break; }
            requested = ss_classic_connect_discovered(input->uuid, input->inquiry_periods,
                &peer, (enum ss_classic_profile)result.profile, NULL, 0, 0, connect_by - at);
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
                        if (ss_classic_send(serial_payload, sizeof(serial_payload), deadline - now()) != 1)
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
                else if (event->status == SS_CLASSIC_INQUIRY_UNMATCHED && event->length == sizeof(result.inquiry))
                    memcpy(&result.inquiry, event->data, sizeof(result.inquiry));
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
            const uint64_t at = now();
            if (at >= deadline) { result.status = 9; break; }
            const uint32_t remaining = tx_stream - tx_queued;
            const uint32_t chunk = remaining < tx_mtu ? remaining : tx_mtu;
            stream_fill(tx_frame, tx_queued, chunk);
            const int sent = ss_classic_send(tx_frame, chunk, deadline - at);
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
        closing |= complete;
        if (!result.status && !result.disconnected) {
            ss_progress();
            ss_wait_until(closing ? grant->finish_by_us : deadline);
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
