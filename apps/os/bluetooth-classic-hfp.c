/* SPDX-License-Identifier: Apache-2.0 */
#include "sunstone_stack_callbacks.h"
#include "bluetooth-classic.h"
#include "bluetooth-classic-hfp.h"
#include "bt_sco.h"
#include "bt_sdp.h"
#include "bt_security.h"
#include "owner-memory.h"

static struct hfp_worker {
    struct bt_hfp_ag ag;
    struct bt_sco sco;
    struct bt_security *security;
    int (*publish)(enum ss_classic_event_type, unsigned, unsigned, const void *, size_t);
    uint64_t deadline, stream, progress, closing;
    unsigned connected, retired;
} *hfp;

static int current(void *context, const struct bt_h4_binding *binding, uint64_t generation,
                   uint64_t latency)
{
    const struct bt_hci *hci = context;
    const struct bt_hci_incoming_config *configuration = &hci->incoming_config;
    return binding == &hci->transport.binding &&
        SS_STACK_LOAD(bt_hci_incoming_config.current, configuration->current)(configuration->context, binding, generation, latency);
}

static int authorized(void *context, const struct bt_hfp_ag *ag, struct bt_sco_security *proof)
{
    if (ag != &hfp->ag || context != hfp->sco.acl->hci) return -1;
    return bt_security_authorized(hfp->security, ag->link, &proof->generation,
                                   &proof->secure_connections);
}

int os_classic_hfp_init(struct bt_acl *acl, struct bt_security *security,
                        int (*publish)(enum ss_classic_event_type, unsigned, unsigned,
                                       const void *, size_t))
{
    const unsigned links = os_classic_declaration->synchronous_links;
    struct bt_hci *hci = acl->hci;
    struct hfp_worker *worker = os_owner_memory(sizeof(*worker), 0, 0);
    struct bt_sco_link *storage = os_owner_memory(links * sizeof(*storage), 0, 0);
    uint64_t *held = os_owner_memory(hci->transport.count * sizeof(*held), 0, 0);
    if (!worker || !storage || !held) return -1;
    worker->security = security;
    worker->publish = publish;
    const struct bt_sco_binding binding = {
        .scheduling_generation = hci->incoming_config.service_generation,
        .service_latency_us = hci->incoming_config.receive_latency_us,
        .response_timeout_us = hci->command_timeout_us,
        .current = SS_STACK_BIND(bt_sco_binding.current, current),
        .security = SS_STACK_BIND(bt_sco_binding.security, authorized), .context = hci,
    };
    if (bt_sco_init(&worker->sco, acl, &binding, storage, links, held) != 1) return -1;
    hfp = worker;
    return 1;
}

int os_classic_hfp_open(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry,
                        const struct bt_sdp *discovery, uint8_t channel, uint64_t deadline)
{
    if (!hfp || discovery->service_uuid != BT_HFP_HANDS_FREE_SERVICE) return -1;
    hfp->deadline = deadline;
    for (unsigned i = 0; i < discovery->records; ++i) {
        const struct bt_sdp_record *record = bt_sdp_record(discovery, i);
        if (!record || !record->matches_class) continue;
        for (unsigned j = 0; j < record->endpoints; ++j) {
            const struct bt_sdp_endpoint *endpoint = &record->endpoint[j];
            if ((!endpoint->l2cap_psm || endpoint->l2cap_psm == 3) &&
                endpoint->rfcomm_channel && endpoint->rfcomm_channel <= 30 &&
                (!channel || endpoint->rfcomm_channel == channel))
                return bt_rfcomm_begin(serial, registry, discovery, i, j,
                                       SS_CLASSIC_L2CAP_MTU - SS_CLASSIC_RFCOMM_UIH_OVERHEAD, deadline);
        }
    }
    return BT_HFP_NO_ENDPOINT;
}

static int receive(void)
{
    const struct bt_sco_packet *packet = bt_sco_receive(&hfp->sco);
    if (!packet) return 0;
    if (packet->link != hfp->stream) return -1;
    if (!hfp->closing) {
        const int sent = SS_STACK_LOAD(classic_hfp.publish, hfp->publish)(SS_CLASSIC_HFP_PCM, packet->status, 0,
                                      packet->bytes, packet->length);
        if (sent != 1) return sent;
    }
    if (bt_sco_release_receive(&hfp->sco, packet->serial) != 1) return -1;
    ++hfp->progress;
    return 1;
}

int os_classic_hfp_service(void)
{
    if (!hfp || hfp->retired) return 1;
    return bt_sco_service(&hfp->sco);
}

int os_classic_hfp_pump(struct bt_rfcomm *serial)
{
    if (!hfp || serial->phase == BT_RFCOMM_OFF) return 0;
    struct bt_hfp_ag *ag = &hfp->ag;
    if (ag->phase == BT_HFP_AG_OFF) {
        if (bt_rfcomm_pump(serial) < 0) return -1;
        if (serial->phase != BT_RFCOMM_OPEN || hfp->closing) return 0;
        static const uint8_t indicators[BT_HFP_AG_INDICATORS] = {0};
        /* Basic CVSD needs no codec-negotiation or call-control feature. */
        if (bt_hfp_ag_init(ag, serial, indicators, hfp->deadline,
                           hfp->sco.acl->hci->command_timeout_us, 0, 0) != 1)
            return -1;
    }
    /* Keep the AG and its authenticated RFCOMM channel live until SCO retires. */
    if (bt_hfp_ag_pump(ag, BT_HFP_AG_LINE) < 0) return -1;
    if (hfp->closing) return receive() < 0 ? -1 : 0;
    if (ag->phase != BT_HFP_AG_READY)
        return ag->phase == BT_HFP_AG_INITIALIZING ? 0 : -1;
    if (!hfp->stream) {
        const int started = bt_sco_open(&hfp->sco, ag, 0, hfp->deadline, &hfp->stream);
        return started < 0 ? -1 : 0;
    }
    /* This gateway attaches one audio stream to the selected ACL lifetime. */
    const struct bt_sco_link *stream = &hfp->sco.links[0];
    if (stream->phase == BT_SCO_CLOSED || stream->phase == BT_SCO_RETAINED) return -1;
    if (stream->phase != BT_SCO_OPEN) return 0;
    if (!hfp->connected) {
        const int announced = SS_STACK_LOAD(classic_hfp.publish, hfp->publish)(SS_CLASSIC_CONNECTED, 0, 0, NULL, 0);
        if (announced != 1) return announced;
        hfp->connected = 1;
        ++hfp->progress;
    }
    return receive() < 0 ? -1 : 1;
}

int os_classic_hfp_close(struct bt_rfcomm *serial, uint64_t deadline)
{
    if (!hfp) return 1;
    if (!hfp->retired) {
        if (!hfp->closing) {
            if (bt_sco_stop(&hfp->sco, deadline) != 1) return -1;
            hfp->closing = deadline;
            ++hfp->progress;
        }
        const int drained = bt_sco_quiescent(&hfp->sco);
        if (drained != 1) return drained;
        hfp->retired = 1;
    }
    if (!serial || serial->phase == BT_RFCOMM_OFF) return 1;
    struct bt_hfp_ag *ag = &hfp->ag;
    if (ag->phase == BT_HFP_AG_CLOSED && bt_hfp_ag_release(ag) != 1) return -1;
    if (ag->phase != BT_HFP_AG_OFF && ag->phase != BT_HFP_AG_CLOSING) {
        if (bt_hfp_ag_close(ag, deadline) != 1) return -1;
        return 0;
    }
    if (serial->phase == BT_RFCOMM_CLOSED)
        return ag->phase == BT_HFP_AG_OFF ? bt_rfcomm_release(serial) : 0;
    if (serial->phase != BT_RFCOMM_CLOSING && bt_rfcomm_close(serial, deadline) != 1)
        return -1;
    return 0;
}

uint64_t os_classic_hfp_progress(void)
{
    if (!hfp) return 0;
    const struct bt_hfp_ag *ag = &hfp->ag;
    const struct bt_sco *sco = &hfp->sco;
    return hfp->progress ^ (uint64_t)ag->phase << 8 ^ (uint64_t)ag->stage << 12 ^
        (uint64_t)sco->links[0].phase << 16 ^ ag->transmit << 21 ^ sco->next_packet << 32;
}

uint64_t os_classic_hfp_deadline(uint64_t until)
{
    if (!hfp) return until;
    const struct bt_hfp_ag *ag = &hfp->ag;
    const struct bt_sco_link *sco = &hfp->sco.links[0];
    const uint64_t deadlines[] = {
        ag->phase == BT_HFP_AG_INITIALIZING ? ag->setup_deadline : 0,
        ag->phase == BT_HFP_AG_READY || ag->phase == BT_HFP_AG_INITIALIZING ? ag->line_deadline : 0,
        ag->response_length && !ag->response_accepted && ag->phase != BT_HFP_AG_CLOSING ?
            ag->response_deadline : 0,
        sco->phase != BT_SCO_OPEN && sco->phase != BT_SCO_CLOSED ? sco->deadline : 0,
        hfp->sco.refuse ? hfp->sco.refuse_deadline : 0,
    };
    for (unsigned i = 0; i < sizeof(deadlines) / sizeof(*deadlines); ++i)
        if (deadlines[i] && deadlines[i] < until) until = deadlines[i];
    return until;
}
