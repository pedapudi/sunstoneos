/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_app.h"
#include "sunstone_classic.h"

/* One encryption event, bond, profile open and close, plus one packet per
 * slot available to the application while it checks a contiguous tone. */
SS_BLUETOOTH_CLASSIC_SYNC_PROFILES(1, 1, 1, 1, SS_CLASSIC_HFP_AG, 6, UINT8_MAX);

enum { SAMPLE_RATE = 8000, TONE_HZ = 500, PERIOD = SAMPLE_RATE / TONE_HZ,
       SAMPLES = PERIOD * 32 };
/* Budget one response interval each for SCO, RFCOMM/L2CAP and ACL close. */
#define CLOSE_US ((UINT64_C(2) + 2 + 1 + 1) * UINT64_C(1000000))

struct fixture_input {
    uint8_t uuid[16], inquiry_periods, rfcomm_channel;
};
struct fixture_result {
    uint32_t status, failure_detail, encrypted, bonded, connected, disconnected;
    uint32_t packets, loss_packets, samples, mean_absolute, tone_per_mille;
    uint64_t elapsed_us;
};
struct tone {
    int32_t in_phase, quadrature;
    uint32_t absolute;
    uint8_t low, partial;
};
_Static_assert(sizeof(struct fixture_input) == 18, "inquiry input");
_Static_assert(sizeof(struct fixture_result) == 56, "host result");

void bluetooth_classic_hfp_check_init(void)
{
    ss_main_task(2, 8192, SS_CORE(2));
}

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
    ++out->packets;
    if (event->status) {
        ++out->loss_packets;
        /* Start a new contiguous observation after a lost packet. */
        *tone = (struct tone){0};
        out->samples = 0;
        return;
    }
    for (size_t i = 0; i < event->length && out->samples < SAMPLES; ++i) {
        if (!tone->partial) {
            tone->low = event->data[i];
            tone->partial = 1;
            continue;
        }
        tone->partial = 0;
        const int32_t value = (int16_t)(tone->low | (unsigned)event->data[i] << 8);
        const unsigned phase = out->samples++ % PERIOD;
        tone->in_phase += phase < PERIOD / 2 ? value : -value;
        tone->quadrature += (phase + PERIOD / 4) % PERIOD < PERIOD / 2 ? value : -value;
        tone->absolute += magnitude(value);
    }
    if (out->samples == SAMPLES) {
        out->mean_absolute = tone->absolute / SAMPLES;
        if (tone->absolute)
            out->tone_per_mille = (uint64_t)(magnitude(tone->in_phase) + magnitude(tone->quadrature)) *
                                  1000u / tone->absolute;
    }
}

void bluetooth_classic_hfp_check_main(const struct ss_grant *grant)
{
    const uint64_t started = now();
    if (!grant || !(grant->devices & SS_DEVICE_BLUETOOTH) || grant->region_count != 1 ||
        grant->regions[0].bytes != sizeof(struct fixture_input) ||
        grant->finish_by_us <= started + CLOSE_US) ss_fail(1);

    const struct fixture_input *input = grant->regions[0].base;
    if (!input->rfcomm_channel) ss_fail(1);
    const struct ss_classic_peer policy = {.allow_just_works = 1, .minimum_security = 2,
                                           .hfp_rfcomm_channel = input->rfcomm_channel};
    const uint64_t run_by = grant->finish_by_us - CLOSE_US;
    struct fixture_result out = {0};
    struct tone tone = {0};
    int requested = 0, closing = 0;
    while (!out.status && !out.disconnected) {
        const uint64_t at = now();
        const uint64_t deadline = closing ? grant->finish_by_us : run_by;
        if (at >= deadline) break;
        struct ss_bluetooth_status controller = {0};
        if (ss_bluetooth_status(&controller) != 1 || controller.state == SS_BLUETOOTH_FAILED) {
            out.status = 2;
            out.failure_detail = controller.fault_detail;
            break;
        }
        if (!requested) {
            requested = ss_classic_connect_discovered(input->uuid, input->inquiry_periods,
                &policy, SS_CLASSIC_HFP_AG, NULL, 0, 0, deadline - at);
            if (requested < 0) {
                out.status = 3;
                break;
            }
        }
        const struct ss_classic_event *event;
        while (requested && (event = ss_classic_event()) != NULL) {
            switch (event->type) {
            case SS_CLASSIC_ENCRYPTED:
                if (event->status || event->restored) out.status = 4;
                else ++out.encrypted;
                break;
            case SS_CLASSIC_BONDED:
                if (event->status || event->length != sizeof(struct ss_classic_bond)) out.status = 5;
                else ++out.bonded;
                break;
            case SS_CLASSIC_CONNECTED:
                if (event->status || out.encrypted != 1) out.status = 6;
                else ++out.connected;
                break;
            case SS_CLASSIC_HFP_PCM:
                if (out.connected != 1 || (!event->status && !event->length)) out.status = 7;
                else if (out.samples < SAMPLES) receive(&out, &tone, event);
                break;
            case SS_CLASSIC_DISCONNECTED:
                if (event->status) {
                    out.status = 8;
                    out.failure_detail = event->status;
                } else ++out.disconnected;
                break;
            default:
                out.status = 9;
                break;
            }
            if (ss_classic_event_release(event) != 1) out.status = 10;
            if (out.status) break;
        }
        if (out.status || out.disconnected) break;
        if (!closing && out.samples == SAMPLES) {
            closing = ss_classic_disconnect(CLOSE_US);
            if (closing != 1) {
                out.status = 11;
                break;
            }
        }
        ss_progress();
        ss_wait_until(closing ? grant->finish_by_us : run_by);
    }
    /* A quiet or unrelated stream has little energy at the transmitted
     * frequency. Phase is unknown after codec delay and packet boundaries. */
    if (!out.status && (out.encrypted != 1 || out.bonded != 1 || out.connected != 1 ||
        out.disconnected != 1 || out.samples != SAMPLES || out.mean_absolute < 16 ||
        out.tone_per_mille < 700)) out.status = 12;
    out.elapsed_us = now() - started;
    ss_finish(&out, sizeof(out));
}
