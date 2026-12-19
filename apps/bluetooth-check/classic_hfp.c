/* SPDX-License-Identifier: Apache-2.0 */
#include "cases.h"
#include "sunstone_app.h"
#include "sunstone_classic.h"

#include <string.h>

/* One encryption event, bond and profile open, then a stream of audio
 * events: an mSBC frame (240 bytes) every 7.5 ms, a CVSD packet every 3.75 ms.
 * The queue holds 24 of them, 90 ms of wideband audio, so the task's wakeups
 * need not keep pace frame by frame; a full queue drops audio and the owner
 * marks the drop. */
/* Two channels: the gateway listens for the peer's RFCOMM connection while
 * it serves, and its SDP server answers the peer's query. */
SS_BLUETOOTH_CLASSIC_SYNC_PROFILES_TX_NAMED(bt_check_classic_hfp_declaration,
    1, 2, 1, 1, SS_CLASSIC_HFP_AG, 24, 6, UINT8_MAX);

enum { TONE_HZ = 500, PERIODS = 32, VOICE = SS_CLASSIC_HFP_VOICE_RECOGNITION, OUTAGES = 3 };
/* Budget one response interval each for SCO, RFCOMM/L2CAP and ACL close. */
#define CLOSE_US ((UINT64_C(2) + 2 + 1 + 1) * UINT64_C(1000000))

/* The peer's inquiry UUID and duration, its Hands-Free RFCOMM channel, the
 * gateway's hfp_features for this run, and how many times the peer ends the
 * connection after a capture (tools/bluetooth_hfp_peer.py --reconnect), or
 * ANOTHER: after the capture the application releases the headset, then finds,
 * pairs and captures from one that has no key (--another). */
#define ANOTHER 0x80u
struct fixture_input {
    uint8_t uuid[16], inquiry_periods, rfcomm_channel, features, reconnects;
};
/* The tone fields are the last capture's; first_* the first capture's when the
 * run has two (voice recognition: one per activation). With reconnects, each
 * connection captures once; outage_status is the status of each
 * DISCONNECTED the gateway reported while it reconnected, with OUTAGE_ACCEPTED
 * set when the gateway accepted the peer's next connection rather than
 * paging (CONNECTED's restored SS_CLASSIC_ACCEPTED), outage_ms the time
 * from that event to the next CONNECTED, and restored the ENCRYPTED events
 * that reused the run's link key (one per reconnection attempt).
 * extra_outages counts the ends the peer did not script (a loss before the
 * first connection, or during a capture) that the gateway recovered from;
 * such a connection captures again. */
#define OUTAGE_ACCEPTED 0x80000000u
struct fixture_result {
    uint32_t status, failure_detail, encrypted, bonded, connected, disconnected;
    uint32_t packets, loss_packets, samples, mean_absolute, tone_per_mille;
    uint32_t features, rate, voice_on, voice_off, captures, loss_markers, dropped;
    uint32_t first_mean_absolute, first_tone_per_mille;
    uint32_t reconnects, outages, restored, outage_status[OUTAGES], outage_ms[OUTAGES], extra_outages;
    uint64_t elapsed_us;
};
struct tone {
    int32_t in_phase, quadrature;
    uint32_t absolute;
    uint8_t low, partial;
};
_Static_assert(sizeof(struct fixture_input) == 20, "inquiry input");
_Static_assert(sizeof(struct fixture_result) == 128, "host result");

static uint64_t now(void)
{
    return ss_counter_ticks() / 24u;
}

static unsigned magnitude(int32_t value)
{
    return (unsigned)(value < 0 ? -value : value);
}

static void receive(struct fixture_result *out, struct tone *tone,
                    const struct ss_classic_event *event)
{
    const unsigned period = out->rate / TONE_HZ, samples = period * PERIODS;
    ++out->packets;
    if (event->status) {
        ++out->loss_packets;
        if (!event->length) {
            ++out->loss_markers;
            out->dropped += event->restored;
        }
        /* Start a new contiguous observation after a lost packet or frame. */
        *tone = (struct tone){0};
        out->samples = 0;
        return;
    }
    for (size_t i = 0; i < event->length && out->samples < samples; ++i) {
        if (!tone->partial) {
            tone->low = event->data[i];
            tone->partial = 1;
            continue;
        }
        tone->partial = 0;
        const int32_t value = (int16_t)(tone->low | (unsigned)event->data[i] << 8);
        const unsigned phase = out->samples++ % period;
        tone->in_phase += phase < period / 2 ? value : -value;
        tone->quadrature += (phase + period / 4) % period < period / 2 ? value : -value;
        tone->absolute += magnitude(value);
    }
    if (out->samples == samples) {
        out->mean_absolute = tone->absolute / samples;
        out->tone_per_mille = tone->absolute ?
            (uint32_t)((uint64_t)(magnitude(tone->in_phase) + magnitude(tone->quadrature)) * 1000u / tone->absolute) : 0;
    }
}

void bt_check_classic_hfp_run(const struct bt_check_input *in)
{
    const uint64_t started = now();
    if (in->peer_bytes != sizeof(struct fixture_input)) ss_fail(1);

    const struct fixture_input *input = in->peer;
    const unsigned another = input->reconnects == ANOTHER, rounds = 1u + another;
    const unsigned reconnects = another ? 0 : input->reconnects;
    if (!input->rfcomm_channel || reconnects > OUTAGES ||
        (input->reconnects && (input->features & VOICE)) ||
        (input->features & ~(SS_CLASSIC_HFP_WIDEBAND | SS_CLASSIC_HFP_VOICE_RECOGNITION))) ss_fail(1);
    struct ss_classic_peer policy = {.allow_just_works = 1, .minimum_security = 2,
                                     .hfp_rfcomm_channel = input->rfcomm_channel,
                                     .hfp_features = input->features};
    struct ss_classic_discovery disc = {.periods = input->inquiry_periods, .filter = SS_CLASSIC_FILTER_UUID};
    memcpy(disc.uuid, input->uuid, sizeof(disc.uuid));
    /* Without voice recognition one capture per connection ends the run; with
     * it, two activations: the application ends the first (+BVRA: 0) and the
     * peer starts the second, which reopens the audio connection. */
    const unsigned wanted = input->features & VOICE ? 2 : rounds + reconnects;
    /* The run has no deadline of its own beyond each operation's: it ends when it completes, or the OS's stop parks
     * it. Once complete, the link has CLOSE_US to close. */
    uint64_t close_by = UINT64_MAX;
    struct fixture_result out = {.features = input->features, .reconnects = input->reconnects};
    struct tone tone = {0};
    int requested = 0, discovered = 0, found = 0, closing = 0, capturing = 0, ending = 0, linked = 0, captured = 0, timing = 0;
    int8_t best_rssi = INT8_MIN;
    uint64_t outage_at = 0;
    while (!out.status && out.disconnected < rounds) {
        const uint64_t at = now();
        const uint64_t deadline = closing ? close_by : UINT64_MAX;
        if (at >= deadline) break;
        struct ss_bluetooth_status controller = {0};
        if (ss_bluetooth_status(&controller) != 1 || controller.state == SS_BLUETOOTH_FAILED) {
            out.status = 2;
            out.failure_detail = controller.fault_detail;
            break;
        }
        if (!requested) {
            requested = discovered ?
                ss_classic_connect(&policy, SS_CLASSIC_HFP_AG, NULL, 0, 0, UINT64_MAX) :
                ss_classic_discover(&disc, UINT64_MAX);
            if (requested < 0) {
                out.status = 3;
                break;
            }
        }
        const struct ss_classic_event *event;
        while (requested && (event = ss_classic_event()) != NULL) {
            switch (event->type) {
            case SS_CLASSIC_DISCOVERED:
                if (event->length >= sizeof(struct ss_classic_discovered)) {
                    struct ss_classic_discovered d = {0};
                    memcpy(&d, event->data, sizeof(d));
                    if (!found || ((d.flags & SS_CLASSIC_FOUND_RSSI) && d.rssi > best_rssi)) {
                        memcpy(policy.address, d.address, sizeof(policy.address));
                        policy.page_scan_mode = d.page_scan_mode;
                        policy.clock_offset = d.clock_offset;
                        best_rssi = d.rssi;
                        found = 1;
                    }
                }
                break;
            case SS_CLASSIC_DISCOVERY_DONE:
                if (event->status) {
                    out.status = 8;
                    out.failure_detail = event->status;
                } else if (!found && out.disconnected) {
                    requested = 0; /* The peer is still removing its key. */
                } else if (!found) {
                    out.status = 8;
                    out.failure_detail = 0x102u;
                } else {
                    discovered = 1;
                    requested = 0;
                }
                break;
            case SS_CLASSIC_ENCRYPTED:
                /* A headset's first encryption bonds; its later ones reuse that key. */
                if (event->status || linked || event->restored > 1 ||
                    (!event->restored && out.encrypted != out.disconnected)) out.status = 4;
                else if (event->restored) ++out.restored;
                else ++out.encrypted;
                break;
            case SS_CLASSIC_BONDED:
                if (event->status || event->length != sizeof(struct ss_classic_bond)) out.status = 5;
                else ++out.bonded;
                break;
            case SS_CLASSIC_CONNECTED:
                if (event->status || linked || event->restored > SS_CLASSIC_ACCEPTED || out.encrypted != out.disconnected + 1 ||
                    out.restored < out.outages) out.status = 6;
                else {
                    if (timing) {
                        out.outage_ms[out.outages - 1] = (uint32_t)((now() - outage_at) / 1000u);
                        if (event->restored) out.outage_status[out.outages - 1] |= OUTAGE_ACCEPTED;
                    }
                    ++out.connected;
                    linked = 1;
                    captured = timing = 0;
                }
                break;
            case SS_CLASSIC_HFP_VOICE:
                /* Only with voice recognition, alternating on and off. */
                if (!(input->features & VOICE) || !linked || event->status > 1 ||
                    event->status != (out.voice_on == out.voice_off)) out.status = 13;
                else if (event->status) ++out.voice_on;
                else {
                    ++out.voice_off;
                    capturing = ending = 0;
                }
                break;
            case SS_CLASSIC_AUDIO_CONFIG:
                /* Each audio connection names its rate; both captures use one codec. */
                if (!linked || (event->status != 8000 && event->status != 16000) ||
                    (out.rate && out.rate != event->status) ||
                    ((input->features & VOICE) && out.voice_on != out.voice_off + 1)) out.status = 14;
                else {
                    out.rate = event->status;
                    out.samples = 0;
                    tone = (struct tone){0};
                    capturing = out.captures < wanted && (input->features & VOICE || !captured);
                }
                break;
            case SS_CLASSIC_HFP_PCM:
                if (!linked || !out.rate || (!event->status && !event->length)) out.status = 7;
                else if (capturing) {
                    receive(&out, &tone, event);
                    if (out.samples == out.rate / TONE_HZ * PERIODS) {
                        if (!out.captures++) {
                            out.first_mean_absolute = out.mean_absolute;
                            out.first_tone_per_mille = out.tone_per_mille;
                        }
                        capturing = 0;
                        captured = 1;
                        ending = (input->features & VOICE) && out.captures < wanted;
                    }
                } else ++out.packets;
                break;
            case SS_CLASSIC_DISCONNECTED:
                /* The peer ends each connection only after its capture; the
                 * gateway reports the end and reconnects. Without voice
                 * recognition, any other end it reconnects from is counted
                 * and the next connection captures again. */
                if (event->restored == SS_CLASSIC_RECONNECTING && event->status && linked && captured &&
                    out.outages < reconnects) {
                    out.outage_status[out.outages++] = event->status;
                    outage_at = now();
                    timing = 1;
                    linked = capturing = 0;
                } else if (event->restored == SS_CLASSIC_RECONNECTING && event->status && !(input->features & VOICE)) {
                    ++out.extra_outages;
                    if (captured) --out.captures;
                    linked = capturing = captured = timing = 0;
                } else if (event->status || event->restored) {
                    out.status = 8;
                    out.failure_detail = event->status;
                } else {
                    ++out.disconnected;
                    requested = discovered = found = closing = linked = captured = 0;
                    best_rssi = INT8_MIN;
                }
                break;
            default:
                out.status = 9;
                break;
            }
            if (ss_classic_event_release(event) != 1) out.status = 10;
            if (out.status) break;
        }
        if (out.status || out.disconnected == rounds) break;
        if (ending == 1) {
            /* End the first activation from the gateway: one byte 0. */
            static const uint8_t off = 0;
            const int sent = ss_classic_send(&off, 1, CLOSE_US);
            if (sent < 0) {
                out.status = 15;
                break;
            }
            if (sent) ending = 2;
        }
        if (!closing && out.captures == wanted - (rounds - 1u - out.disconnected)) {
            closing = ss_classic_disconnect(CLOSE_US);
            close_by = now() + CLOSE_US;
            if (closing != 1) {
                out.status = 11;
                break;
            }
        }
        ss_progress();
        ss_wait_until(requested ? deadline : now() + 100000u);
    }
    /* A quiet or unrelated stream has little energy at the transmitted
     * frequency. Phase is unknown after codec delay and packet boundaries. */
    if (!out.status && (out.encrypted != rounds || out.bonded != rounds || out.connected < rounds + reconnects ||
        out.outages != reconnects || out.restored < reconnects ||
        out.disconnected != rounds || out.captures != wanted || out.mean_absolute < 16 ||
        out.tone_per_mille < 700 || (wanted == 2 && (out.first_mean_absolute < 16 ||
        out.first_tone_per_mille < 700)) || ((input->features & VOICE) && (out.voice_on != 2 || out.voice_off < 1)))) out.status = 12;
    out.elapsed_us = now() - started;
    ss_finish(&out, sizeof(out));
}
