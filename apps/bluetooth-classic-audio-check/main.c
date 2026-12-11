/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_app.h"
#include "sunstone_ble.h"
#include "sunstone_classic.h"

#include <string.h>

/* BR/EDR L2CAP Basic Mode's default MTU and the A2DP headers. SSP,
 * connection, configuration, one media result and disconnection must fit. */
enum { MEDIA_PAYLOAD_BYTES = 672 - SS_CLASSIC_AUDIO_HEADER, MEDIA_EVENTS = 6 };
/* One link holds two AVDTP channels, an AVRCP channel and a local SDP channel. */
SS_BLUETOOTH_CLASSIC_PROFILES(1, 4, 1, SS_CLASSIC_A2DP_SOURCE | SS_CLASSIC_A2DP_SINK |
                              SS_CLASSIC_AVRCP, MEDIA_EVENTS, MEDIA_PAYLOAD_BYTES);
/* One AVDTP response interval, two L2CAP channel closes and the ACL close. */
#define CLOSE_US (UINT64_C(6000000) + 3 * UINT64_C(1000000))
enum { CONFIGURATION_BYTES = 4, AVRCP_PLAY = 0x44 };

struct fixture_input {
    uint8_t uuid[16], profile, inquiry_periods;
};

struct fixture_result {
    uint32_t status, profile, connected, encrypted, bonded, restored, disconnected;
    uint32_t configuration, media_bytes, media_frames, transmitted, avrcp_commands;
    uint64_t elapsed_us, connected_us, media_us;
    uint8_t sbc_configuration[CONFIGURATION_BYTES];
    uint32_t configuration_payload;
};

_Static_assert(sizeof(struct fixture_input) == 18, "inquiry input");
_Static_assert(sizeof(struct fixture_result) == 80, "host result");

static uint64_t now(void)
{
    return ss_counter_ticks() / 24u;
}

void bluetooth_classic_audio_check_init(void)
{
    ss_main_task(2, 16384, SS_CORE(2));
}

static unsigned event_status(struct fixture_result *out, const struct ss_classic_event *event,
                             const uint8_t *fixture, size_t fixture_bytes, uint64_t started)
{
    const size_t compressed = fixture ? fixture_bytes - CONFIGURATION_BYTES : 0;
    switch (event->type) {
    case SS_CLASSIC_ENCRYPTED:
        if (event->status) return 3;
        ++out->encrypted;
        out->restored += event->restored;
        break;
    case SS_CLASSIC_BONDED:
        if (event->status || event->length != sizeof(struct ss_classic_bond)) return 4;
        ++out->bonded;
        break;
    case SS_CLASSIC_CONNECTED:
        if (event->status || !out->encrypted) return 5;
        ++out->connected;
        out->connected_us = now() - started;
        break;
    case SS_CLASSIC_AUDIO_CONFIG:
        out->configuration_payload = event->status;
        if (event->length == CONFIGURATION_BYTES)
            memcpy(out->sbc_configuration, event->data, CONFIGURATION_BYTES);
        if (!fixture || !out->connected || event->length != CONFIGURATION_BYTES ||
            memcmp(out->sbc_configuration, fixture, CONFIGURATION_BYTES)) return 6;
        if (out->profile == SS_CLASSIC_A2DP_SOURCE && event->status < compressed)
            return 7;
        ++out->configuration;
        break;
    case SS_CLASSIC_AUDIO_DATA:
        if (!fixture || !out->configuration || out->profile != SS_CLASSIC_A2DP_SINK ||
            event->status || !event->length || !event->restored ||
            event->length > compressed - out->media_bytes ||
            memcmp(event->data, fixture + CONFIGURATION_BYTES + out->media_bytes, event->length))
            return 8;
        out->media_bytes += (uint32_t)event->length;
        out->media_frames += event->restored;
        out->media_us = now() - started;
        break;
    case SS_CLASSIC_TRANSMITTED:
        if (event->status) return 9;
        ++out->transmitted;
        if (out->profile == SS_CLASSIC_A2DP_SOURCE) {
            out->media_bytes = (uint32_t)compressed;
            out->media_us = now() - started;
        }
        break;
    case SS_CLASSIC_AVRCP_COMMAND:
        if (event->status || event->length != 2 || event->data[0] != AVRCP_PLAY || event->data[1] > 1)
            return 10;
        ++out->avrcp_commands;
        break;
    case SS_CLASSIC_DISCONNECTED:
        if (event->status) return 11;
        ++out->disconnected;
        break;
    default:
        return 12;
    }
    return 0;
}

static int complete(const struct fixture_result *out, size_t bytes)
{
    switch (out->profile) {
    case SS_CLASSIC_A2DP_SOURCE:
        return out->configuration == 1 && out->transmitted == 1 && out->media_bytes == bytes - CONFIGURATION_BYTES;
    case SS_CLASSIC_A2DP_SINK:
        return out->configuration == 1 && out->media_frames && out->media_bytes == bytes - CONFIGURATION_BYTES;
    case SS_CLASSIC_AVRCP:
        return out->transmitted == 2;
    default:
        return 0;
    }
}

void bluetooth_classic_audio_check_main(const struct ss_grant *grant)
{
    struct fixture_result out = {0};
    const uint64_t started = now();
    if (!grant || !(grant->devices & SS_DEVICE_BLUETOOTH) || !grant->region_count ||
        grant->regions[0].bytes != sizeof(struct fixture_input) ||
        grant->finish_by_us <= started + CLOSE_US)
        ss_fail(1);
    const struct fixture_input *input = grant->regions[0].base;
    out.profile = input->profile;
    const uint8_t *fixture = NULL;
    size_t fixture_bytes = 0;
    if (out.profile == SS_CLASSIC_A2DP_SOURCE || out.profile == SS_CLASSIC_A2DP_SINK) {
        if (grant->region_count != 2 || grant->regions[1].bytes <= CONFIGURATION_BYTES ||
            grant->regions[1].bytes > CONFIGURATION_BYTES + MEDIA_PAYLOAD_BYTES)
            ss_fail(2);
        fixture = grant->regions[1].base;
        fixture_bytes = grant->regions[1].bytes;
    } else if (out.profile != SS_CLASSIC_AVRCP || grant->region_count != 1) {
        ss_fail(2);
    }

    struct ss_classic_peer peer = {.allow_just_works = 1, .minimum_security = 2};
    if (out.profile == SS_CLASSIC_A2DP_SOURCE)
        memcpy(peer.source_sbc_endpoint, fixture, sizeof(peer.source_sbc_endpoint));
    const uint64_t run_by = grant->finish_by_us - CLOSE_US;
    int requested = 0, closing = 0;
    unsigned submitted = 0;
    while (!out.status && !out.disconnected) {
        uint64_t at = now();
        const uint64_t deadline = closing ? grant->finish_by_us : run_by;
        if (at >= deadline) break;
        struct ss_bluetooth_status controller;
        if (ss_bluetooth_status(&controller) != 1 || controller.state == SS_BLUETOOTH_FAILED) {
            out.status = 13;
            break;
        }
        if (!requested) {
            requested = ss_classic_connect_discovered(input->uuid, input->inquiry_periods, &peer,
                (enum ss_classic_profile)out.profile, NULL, 0, 0, deadline - at);
            if (requested < 0) {
                out.status = 14;
                break;
            }
        }
        const struct ss_classic_event *event;
        while (requested && (event = ss_classic_event()) != NULL) {
            out.status = event_status(&out, event, fixture, fixture_bytes, started);
            if (ss_classic_event_release(event) != 1) out.status = 15;
            if (out.status) break;
        }
        if (out.status || out.disconnected) break;

        at = now();
        if (at >= deadline) break;
        if (!closing && out.profile == SS_CLASSIC_A2DP_SOURCE && out.configuration && !submitted) {
            const int r = ss_classic_send(fixture + CONFIGURATION_BYTES, fixture_bytes - CONFIGURATION_BYTES,
                                          deadline - at);
            if (r < 0) out.status = 16;
            if (r == 1) ++submitted;
        }
        if (!closing && out.profile == SS_CLASSIC_AVRCP && out.connected && submitted < 2 &&
            out.transmitted == submitted) {
            const uint8_t command[] = {AVRCP_PLAY, (uint8_t)submitted};
            const int r = ss_classic_send(command, sizeof(command), deadline - at);
            if (r < 0) out.status = 16;
            if (r == 1) ++submitted;
        }
        if (!out.status && !closing && complete(&out, fixture_bytes)) {
            if (ss_classic_disconnect(CLOSE_US) != 1) out.status = 17;
            else closing = 1;
        }
        if (!out.status) {
            ss_progress();
            ss_wait_until(closing ? grant->finish_by_us : run_by);
        }
    }
    if (!out.status && (out.encrypted != 1 || out.connected != 1 || out.disconnected != 1 ||
        out.bonded != 1 || out.restored || !complete(&out, fixture_bytes)))
        out.status = 18;
    out.elapsed_us = now() - started;
    ss_finish(&out, sizeof(out));
}
