/* SPDX-License-Identifier: Apache-2.0 */
#include "bluetooth-classic.h"
#include "bluetooth-classic-hfp.h"
#include "bt_msbc.h"
#include "bt_sco.h"
#include "bt_sdp.h"
#include "bt_security.h"
#include "owner-memory.h"
#include <stdatomic.h>

/* Loss markers keep the HCI no-data indication in the low two bits. */
#define HFP_LOST 2u

static struct hfp_worker {
    struct bt_hfp_ag ag;
    struct bt_sco sco;
    struct bt_security *security;
    struct bt_msbc *msbc;
    int (*publish)(enum ss_classic_event_type, unsigned, unsigned, const void *, size_t);
    /* closing: the owner stops (final); ending: this connection ends and the
     * worker stays for the peer's next connection. */
    uint64_t deadline, stream, progress, closing, ending, next_silence;
    /* voice: the state last reported; local_voice: the application's state
     * for a Hands-Free unit without voice recognition, whose audio the
     * application opens and closes itself (HFP section 4.11). */
    unsigned connected, retired, features, voice, local_voice, announced, fallback;
    /* The audio the headset refused or ended was followed by the end of its recognition: the next one opens it again. */
    unsigned rearmed;
    unsigned broken; /* the gateway failed on this link: the link ends, the controller stays */
    /* Audio the application's full event queue could not take, as packets
     * (CVSD) or frames (mSBC); the next PCM event is then a loss marker. */
    unsigned dropped, dropped_cvsd_bytes;
    uint8_t pcm[BT_MSBC_PCM];
    /* The silence unit being sent; offset 0 starts a new one. */
    uint8_t silence[BT_MSBC_FRAME];
    unsigned silence_offset;
    /* The application's voice recognition request: 0 none, 1 off, 2 on. */
    _Atomic unsigned voice_request;
} *hfp;

static __typeof__(hfp->msbc) msbc; /* Kept for the next controller start. */

static int current(void *context, const struct bt_h4_binding *binding, uint64_t generation,
                   uint64_t latency)
{
    const struct bt_hci *hci = context;
    const struct bt_hci_incoming_config *configuration = &hci->incoming_config;
    return binding == &hci->transport.binding &&
        configuration->current(configuration->context, binding, generation, latency);
}

static int authorized(void *context, const struct bt_hfp_ag *ag, struct bt_sco_security *proof)
{
    if (ag != &hfp->ag || context != hfp->sco.acl->hci) return -1;
    return bt_security_authorized(hfp->security, ag->link, &proof->generation,
                                   &proof->secure_connections);
}

void os_classic_hfp_ended(void) { hfp = NULL; }

int os_classic_hfp_init(struct bt_acl *acl, struct bt_security *security,
                        int (*publish)(enum ss_classic_event_type, unsigned, unsigned,
                                       const void *, size_t))
{
    const unsigned links = os_classic_declaration->synchronous_links;
    struct bt_hci *hci = acl->hci;
    struct hfp_worker *worker = os_classic_memory(OS_CLASSIC_HFP, sizeof(*worker));
    struct bt_sco_link *storage = os_classic_memory(OS_CLASSIC_HFP_LINKS, links * sizeof(*storage));
    uint64_t *held = os_classic_memory(OS_CLASSIC_HFP_HELD, hci->transport.count * sizeof(*held));
    if (!worker || !storage || !held) return -1;
    worker->security = security;
    worker->publish = publish;
    const struct bt_sco_binding binding = {
        .scheduling_generation = hci->incoming_config.service_generation,
        .service_latency_us = hci->incoming_config.receive_latency_us,
        .response_timeout_us = hci->command_timeout_us,
        .current = current,
        .security = authorized, .context = hci,
    };
    if (bt_sco_init(&worker->sco, acl, &binding, storage, links, held) != 1) return -1;
    /* The wideband codec exists when the controller can carry transparent
     * eSCO (LMP features: eSCO link, page 0 byte 3 bit 7; transparent
     * synchronous data, byte 2 bit 3), the bits bt_sco requires for mSBC. */
    if ((hci->identity.features[2] & 8) && (hci->identity.features[3] & 0x80) &&
        !(worker->msbc = msbc ? msbc : (msbc = bt_msbc_create())))
        return -1;
    hfp = worker;
    return 1;
}

int os_classic_hfp_open(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry,
                        const struct bt_sdp *discovery, uint8_t channel, unsigned features,
                        uint64_t deadline)
{
    if (!hfp || discovery->service_uuid != BT_HFP_HANDS_FREE_SERVICE) return -1;
    hfp->deadline = deadline;
    hfp->features = features;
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

unsigned os_classic_hfp_brsf(unsigned features)
{
    /* As the AG's +BRSF answer (pump): codec negotiation with a local mSBC
     * codec and wideband asked for, voice recognition when asked for. */
    return (hfp && hfp->msbc && (features & SS_CLASSIC_HFP_WIDEBAND) ? 512u : 0u) |
        (features & SS_CLASSIC_HFP_VOICE_RECOGNITION ? BT_HFP_AG_VOICE : 0u);
}

int os_classic_hfp_listen(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry, uint64_t link,
                          unsigned features, uint64_t deadline)
{
    if (!hfp) return -1;
    hfp->deadline = deadline;
    hfp->features = features;
    return bt_rfcomm_listen(serial, registry, link, BT_HFP_AG_SERVICE, OS_CLASSIC_HFP_CHANNEL,
                            SS_CLASSIC_L2CAP_MTU - SS_CLASSIC_RFCOMM_UIH_OVERHEAD, deadline);
}

static int publish(enum ss_classic_event_type type, unsigned status, const void *data, size_t bytes)
{
    return hfp->publish(type, status, 0, data, bytes);
}

/* Audio goes to the application or, when its queue is full, is dropped and
 * counted: holding it would hold the controller's receive records, and with
 * them the service level connection. 1 taken, 0 dropped, -1 fault. */
static int audio(unsigned codec, unsigned status, const void *data, size_t bytes)
{
    if (hfp->announced && hfp->dropped) {
        const unsigned loss = HFP_LOST | (hfp->dropped_cvsd_bytes << 2);
        const int marked = hfp->publish(SS_CLASSIC_HFP_PCM, loss, hfp->dropped, NULL, 0);
        if (marked < 0) return -1;
        if (marked) hfp->dropped = hfp->dropped_cvsd_bytes = 0;
    }
    if (hfp->announced && !hfp->dropped) {
        const int sent = publish(SS_CLASSIC_HFP_PCM, status, data, bytes);
        if (sent) return sent;
    }
    /* An empty or damaged packet makes the entire CVSD gap unknown. */
    const unsigned prior = hfp->dropped_cvsd_bytes;
    if (codec == 2 || status || !bytes || (hfp->dropped && !prior) || bytes > (UINT32_MAX >> 2) - prior)
        hfp->dropped_cvsd_bytes = 0;
    else hfp->dropped_cvsd_bytes += bytes;
    if (hfp->dropped != UINT32_MAX) ++hfp->dropped;
    return 0;
}

static const struct bt_sco_link *stream(void)
{
    for (unsigned i = 0; i < hfp->sco.link_count; ++i)
        if (hfp->sco.links[i].generation == hfp->stream) return &hfp->sco.links[i];
    return NULL;
}

static int audio_wanted(void)
{
    return !(hfp->features & SS_CLASSIC_HFP_VOICE_RECOGNITION) || hfp->voice;
}

/* Pass the active stream for capture. During teardown, release any queued packet
 * even if the controller has yet to close its audio link. */
static int receive(const struct bt_sco_link *link)
{
    const struct bt_sco_packet *packet = bt_sco_receive(&hfp->sco);
    if (!packet) return 0;
    if (packet->link != hfp->stream) return -1;
    if (link && link->phase == BT_SCO_OPEN && audio_wanted()) {
        if (!hfp->announced) {
            const int sent = publish(SS_CLASSIC_AUDIO_CONFIG, link->codec == 2 ? 16000u : 8000u, NULL, 0);
            if (sent < 0) return -1;
            hfp->announced = sent;
        }
        if (link->codec != 2) {
            if (audio(link->codec, packet->status, packet->bytes, packet->length) < 0) return -1;
        } else {
            /* Keep framing even while the rate event waits for room. One packet can end a frame and start another. */
            for (size_t i = 0; i < packet->length; ++i) {
                const int decoded = bt_msbc_receive(hfp->msbc, packet->bytes[i], packet->status, hfp->pcm);
                if (decoded & 2u && audio(link->codec, HFP_LOST, NULL, 0) < 0) return -1;
                if (decoded & 1u && audio(link->codec, 0, hfp->pcm, BT_MSBC_PCM) < 0) return -1;
            }
        }
    }
    if (bt_sco_release_receive(&hfp->sco, packet->serial) != 1) return -1;
    ++hfp->progress;
    return 1;
}

/* Uplink silence keeps the audio connection carrying valid speech frames in
 * both directions while the application sends none (the headset library did
 * the same): a 60-byte mSBC silence unit every 7.5 ms, or CVSD zero samples
 * at their own rate. */
/* Every result the pool holds. The controller reports completed packets in
 * batches, and one release a pass would keep a batch's results in the pool
 * until it filled. */
static int release_sent(void)
{
    for (const struct bt_sco_packet *sent; (sent = bt_sco_result(&hfp->sco));)
        if (bt_sco_release_result(&hfp->sco, sent->serial) != 1) return -1;
    return 0;
}

static int silence(const struct bt_sco_link *link)
{
    struct bt_sco *sco = &hfp->sco;
    if (release_sent() < 0) return -1;
    const uint64_t now = sco->acl->hci->transport.now;
    if (link->phase != BT_SCO_OPEN || hfp->closing || hfp->ending || !sco->mtu) return 0;
    if (now < hfp->next_silence) {
        bt_h4_wait(&sco->acl->hci->transport, hfp->next_silence);
        return 0;
    }
    const unsigned wide = link->codec == 2;
    if (wide && !hfp->silence_offset) bt_msbc_silence(hfp->msbc, hfp->silence);
    else if (!wide) for (unsigned i = 0; i < sizeof(hfp->silence); ++i) hfp->silence[i] = 0;
    size_t bytes = wide ? BT_MSBC_FRAME - hfp->silence_offset : sizeof(hfp->silence);
    if (bytes > sco->mtu) bytes = wide ? sco->mtu : sco->mtu & ~1u;
    if (!bytes) return -1;
    uint64_t serial;
    const int r = bt_sco_send(sco, hfp->stream, hfp->silence + (wide ? hfp->silence_offset : 0), bytes,
                              now + sco->acl->hci->command_timeout_us, &serial);
    if (r != 1) return r;
    if (wide && (hfp->silence_offset += (unsigned)bytes) < BT_MSBC_FRAME) return 1;
    hfp->silence_offset = 0;
    const uint64_t period = wide ? BT_MSBC_FRAME_US : bytes / 2 * 125u;
    /* Keep the cadence; after a stall start it again from now. */
    hfp->next_silence = hfp->next_silence + period > now ? hfp->next_silence + period : now + period;
    return 1;
}

/* Whether the owner's scheduling binding failed on an interrupt waiting past its bound (apps/os/bluetooth.c). */
extern unsigned os_bluetooth_irq_late(void) __attribute__((weak));

unsigned os_classic_hfp_sco_fault(void)
{
    if (!hfp) return 0;
    const unsigned late = hfp->sco.fault_site == BT_SCO_SITE_BINDING && os_bluetooth_irq_late && os_bluetooth_irq_late();
    const struct bt_sco_link *link = hfp->stream ? stream() : NULL;
    unsigned acl = 31;
    for (unsigned i = 0; link && i < hfp->sco.acl->link_count; ++i)
        if (hfp->sco.acl->links[i].generation == link->acl_generation) acl = hfp->sco.acl->links[i].state & 31u;
    return ((unsigned)hfp->sco.error & 15u) | ((unsigned)hfp->sco.fault_phase & 31u) << 4 | acl << 9 | late << 14 |
        (hfp->sco.fault_site & 7u) << 16;
}

int os_classic_hfp_service(void)
{
    if (!hfp || hfp->retired) return 1;
    return bt_sco_service(&hfp->sco);
}

int os_classic_hfp_voice(unsigned on)
{
    if (!hfp || !(hfp->features & SS_CLASSIC_HFP_VOICE_RECOGNITION) || on > 1) return -1;
    atomic_store_explicit(&hfp->voice_request, on + 1, memory_order_release);
    return 1;
}

/* Open the audio connection: the codec is selected first when both sides
 * negotiate codecs (mSBC when both have it, CVSD after an mSBC setup the
 * controller refused), and a voice recognition activation reopens the slot
 * its previous activation closed. 0 waits, 1 opened, -1 fault. */
static int open_audio(struct bt_hfp_ag *ag, unsigned voice)
{
    if (ag->local_codecs && (ag->hf_features & 128)) {
        const unsigned desired = !hfp->fallback && (ag->peer_codecs & 4) ? 2 : 1;
        if (ag->selected_codec != desired) {
            if (!ag->offered_codec && bt_hfp_ag_select_codec(ag, desired) < 0) return -1;
            return 0;
        }
    }
    hfp->announced = hfp->dropped = hfp->dropped_cvsd_bytes = 0;
    hfp->silence_offset = 0;
    hfp->next_silence = 0;
    if (hfp->msbc) bt_msbc_resync(hfp->msbc);
    /* An activation has two response intervals for the setup and its fallback;
     * the audio of a session without voice recognition opens within the
     * connection's own deadline, as before. */
    const uint64_t deadline = hfp->sco.acl->hci->transport.now + 2 * hfp->sco.binding.response_timeout_us;
    if (!hfp->stream)
        return bt_sco_open(&hfp->sco, ag, 0, voice ? deadline : hfp->deadline, &hfp->stream) < 0 ? -1 : 1;
    const struct bt_sco_link *link = stream();
    if (link && link->phase == BT_SCO_CLOSED && link->codec == 2 && link->fallback_allowed)
        return bt_sco_retry_cvsd(&hfp->sco, hfp->stream, deadline, &hfp->stream) == 1 ? 1 : -1;
    const int reopened = bt_sco_reopen(&hfp->sco, hfp->stream, deadline, &hfp->stream);
    if (reopened == 1) hfp->rearmed = 0;   /* 0: the last link's records are still draining */
    return reopened;
}

/* This ACL link has ended (lost or disconnected) or left the pool. */
static int link_ended(uint64_t generation)
{
    const struct bt_acl *acl = hfp->sco.acl;
    for (unsigned i = 0; i < acl->link_count; ++i)
        if (acl->links[i].generation == generation) return acl->links[i].state == BT_ACL_CLOSED;
    return 1;
}

/* The headset did not answer in time, or broke the protocol: its channel or the gateway on it serves no more. */
int os_classic_hfp_broken(const struct bt_rfcomm *serial)
{
    return hfp && (hfp->broken || serial->phase == BT_RFCOMM_FAULT || hfp->ag.phase == BT_HFP_AG_FAULT ||
                   (serial->l2cap && bt_l2cap_link_broken(serial->l2cap, serial->link)) ||
                   (hfp->stream && stream() && bt_sco_overdue(&hfp->sco, stream())));
}

static int pump(struct bt_rfcomm *serial, unsigned *audio_end)
{
    if (!hfp || serial->phase == BT_RFCOMM_OFF) return 0;
    struct bt_hfp_ag *ag = &hfp->ag;
    const unsigned voice = (hfp->features & SS_CLASSIC_HFP_VOICE_RECOGNITION) != 0;
    if (ag->phase == BT_HFP_AG_OFF) {
        if (bt_rfcomm_pump(serial) < 0) return -1;
        if (serial->phase != BT_RFCOMM_OPEN || hfp->closing) return 0;
        static const uint8_t indicators[BT_HFP_AG_INDICATORS] = {0};
        /* No telephony: codec negotiation for wideband speech and voice
         * recognition activation are the only features offered. */
        const unsigned codecs = hfp->msbc && (hfp->features & SS_CLASSIC_HFP_WIDEBAND) ? 6u : 0u;
        if (bt_hfp_ag_init(ag, serial, indicators, hfp->deadline,
                           hfp->sco.acl->hci->command_timeout_us, codecs, voice) != 1)
            return -1;
    }
    /* Keep the AG and its authenticated RFCOMM channel live until SCO retires. */
    if (bt_hfp_ag_pump(ag, BT_HFP_AG_LINE) < 0) return -1;
    /* The service level connection ends with its RFCOMM channel (HFP 1.9
     * section 4.3), when the peer or the link ends it. */
    if (hfp->closing || hfp->ending || ag->phase == BT_HFP_AG_CLOSING || ag->phase == BT_HFP_AG_CLOSED)
        return receive(NULL) < 0 ? -1 : 0;
    if (ag->phase != BT_HFP_AG_READY)
        return ag->phase == BT_HFP_AG_INITIALIZING ? 0 : -1;
    if (!hfp->connected) {
        const int announced = publish(SS_CLASSIC_CONNECTED, 0, NULL, 0);
        if (announced != 1) return announced;
        hfp->connected = 1;
        ++hfp->progress;
    }
    const struct bt_sco_link *link = hfp->stream ? stream() : NULL;
    if (hfp->stream && !link) return -1;
    if (voice) {
        /* Any activation is admitted while the service runs; audio the
         * application does not take is dropped and marked (audio()). */
        ag->voice_admit = 1;
        const unsigned remote = (ag->hf_features & BT_HFP_AG_HF_VOICE) != 0;
        const unsigned request = atomic_exchange_explicit(&hfp->voice_request, 0, memory_order_acq_rel);
        if (request && !remote) hfp->local_voice = request - 1;
        else if (request && request - 1 != ag->recognition) {
            const int queued = bt_hfp_ag_voice(ag, request - 1);
            if (queued < 0) return -1;
            if (!queued) atomic_store_explicit(&hfp->voice_request, request, memory_order_release);
        }
        const unsigned active = remote ? ag->recognition : hfp->local_voice;
        if (active != hfp->voice) {
            const int sent = publish(SS_CLASSIC_HFP_VOICE, active, NULL, 0);
            if (sent < 0) return -1;
            /* No room: the received audio is still taken, as the controller's records serve every Bluetooth device. */
            if (!sent) return release_sent() < 0 || receive(link) < 0 ? -1 : 0;
            hfp->voice = active;
            ++hfp->progress;
        }
    }
    const int wanted = audio_wanted();
    if (!link || (link->phase == BT_SCO_CLOSED && (link->local_closed || link->fallback_allowed || hfp->rearmed))) {
        /* A closed slot reopens only after this owner closed it, for the
         * CVSD retry or for a new recognition, once its packets are released. */
        if (receive(NULL) < 0 || release_sent() < 0) return -1;
        if (!wanted) return 0;
        if (link && link->fallback_allowed) hfp->fallback = 1;
        return open_audio(ag, voice) < 0 ? -1 : 0;
    }
    /* Only a new recognition can reopen audio on this control channel.
     * Continuous capture needs the owner's normal disconnect and reconnect. */
    if (link->phase == BT_SCO_CLOSED) {
        if (receive(NULL) < 0 || release_sent() < 0) return -1;
        if (!voice) {
            /* Before Disconnection Complete, setup can already report a
             * connection timeout (0x08) or LMP response timeout (0x22). */
            if (link->reason) *audio_end = link->reason;
            else if (link->status == 0x08 || link->status == 0x22) *audio_end = link->status;
            else *audio_end = SS_CLASSIC_PROFILE_REFUSED;
        } else if (!wanted) hfp->rearmed = 1;
        else if (!(ag->hf_features & BT_HFP_AG_HF_VOICE)) hfp->local_voice = 0;
        else if (ag->recognition && bt_hfp_ag_voice(ag, 0) < 0) return -1;
        return 0;
    }
    if (link->phase == BT_SCO_RETAINED) return -1;
    if (link->phase == BT_SCO_OPEN && !wanted) {
        /* Recognition ended: close the audio connection; silence still queued is dropped. */
        if (release_sent() < 0 || receive(NULL) < 0) return -1;
        return bt_sco_close(&hfp->sco, hfp->stream, hfp->sco.acl->hci->transport.now +
                            2 * hfp->sco.binding.response_timeout_us) != 1 ? -1 : 0;
    }
    if (link->phase != BT_SCO_OPEN) return receive(NULL) < 0 ? -1 : 0;
    if (silence(link) < 0 || receive(link) < 0) return -1;
    return 1;
}

/* The profile is open (1) from the service level connection on: with voice
 * recognition the audio waits for an activation that may never come, and the
 * connection's opening deadline must not end a ready service. */
int os_classic_hfp_pump(struct bt_rfcomm *serial, unsigned *audio_end)
{
    *audio_end = 0;
    if (os_classic_hfp_broken(serial)) return receive(NULL) < 0 ? -1 : 0; /* its audio still closes */
    const int r = pump(serial, audio_end);
    if (r < 0 && hfp && !hfp->sco.error) {
        hfp->broken = 1;
        return 0;
    }
    return r < 0 ? -1 : hfp && hfp->connected ? 1 : r;
}

static int drain_audio(void)
{
    if (release_sent() < 0) return -1;
    while (bt_sco_receive(&hfp->sco))
        if (receive(NULL) < 0) return -1;
    return 1;
}

static int end_serial(struct bt_rfcomm *serial, uint64_t deadline)
{
    struct bt_hfp_ag *ag = &hfp->ag;
    if (ag->phase != BT_HFP_AG_OFF && ag->phase != BT_HFP_AG_FAULT) {
        /* The AG closes its channel while it is open; one the peer or the
         * link already closes takes the AG to CLOSED as it is pumped. */
        if (ag->phase != BT_HFP_AG_CLOSING && ag->phase != BT_HFP_AG_CLOSED && serial->phase == BT_RFCOMM_OPEN)
            return bt_hfp_ag_close(ag, deadline) == 1 ? 0 : -1;
        if (ag->phase != BT_HFP_AG_CLOSED && bt_hfp_ag_pump(ag, BT_HFP_AG_LINE) < 0) return -1;
        if (ag->phase != BT_HFP_AG_CLOSED) return 0;
        if (bt_hfp_ag_release(ag) != 1) return -1;
    }
    if (serial->phase == BT_RFCOMM_CLOSED) {
        for (const struct bt_rfcomm_buffer *b; (b = bt_rfcomm_receive(serial));)
            if (bt_rfcomm_release_receive(serial, b->serial) != 1) return -1;
        for (const struct bt_rfcomm_buffer *b; (b = bt_rfcomm_result(serial));)
            if (bt_rfcomm_release_result(serial, b->serial) != 1) return -1;
        if (ag->phase == BT_HFP_AG_FAULT && bt_hfp_ag_release(ag) != 1) return -1;
        return bt_rfcomm_release(serial);
    }
    if (link_ended(serial->link)) {
        if (bt_rfcomm_pump(serial) < 0) return -1;
        if (serial->phase == BT_RFCOMM_CLOSED) ++hfp->progress;
        return 0;
    }
    if (serial->phase != BT_RFCOMM_CLOSING && serial->phase != BT_RFCOMM_FAULT && bt_rfcomm_close(serial, deadline) != 1)
        return -1;
    if (bt_rfcomm_pump(serial) < 0) return -1;
    if (serial->phase == BT_RFCOMM_CLOSED) ++hfp->progress; /* the next pass releases it */
    return 0;
}

static int close_serial(struct bt_rfcomm *serial, uint64_t deadline)
{
    if (!serial || serial->phase == BT_RFCOMM_OFF) return 1;
    if (link_ended(serial->link)) return end_serial(serial, deadline);
    /* A broken channel cannot be closed by its own protocol. The owner ends its link next, which closes every channel on
     * it, and calls here again to release it. */
    const int r = os_classic_hfp_broken(serial) ? 1 : end_serial(serial, deadline);
    return r < 0 && os_classic_hfp_broken(serial) ? 1 : r;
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
        /* The pool is quiescent only once every result and received packet
         * is released; the pump no longer sends silence that would. */
        if (drain_audio() < 0) return -1;
        const int drained = bt_sco_quiescent(&hfp->sco);
        if (drained != 1) return drained;
        hfp->retired = 1;
    }
    return close_serial(serial, deadline);
}

int os_classic_hfp_end(struct bt_rfcomm *serial, uint64_t deadline)
{
    if (!hfp) return 1;
    if (!hfp->ending) {
        hfp->ending = 1;
        ++hfp->progress;
    }
    if (drain_audio() < 0) return -1;
    const struct bt_sco_link *link = hfp->stream ? stream() : NULL;
    if (hfp->stream && !link) return -1;
    if (link && link->phase == BT_SCO_OPEN) {
        /* The controller ends a lost ACL's synchronous connection with its own
         * Disconnection Complete (Core 5.4 Vol 4 Part E 7.7.5); a Disconnect
         * for that handle would be refused. */
        if (link_ended(link->acl_generation)) return 0;
        return bt_sco_close(&hfp->sco, hfp->stream, deadline) == 1 ? 0 : -1;
    }
    /* A setup or disconnect in flight takes its events first. */
    if (link && link->phase != BT_SCO_CLOSED && !bt_sco_overdue(&hfp->sco, link))
        return link->phase == BT_SCO_RETAINED ? -1 : 0;
    return close_serial(serial, deadline);
}

int os_classic_hfp_recover(void)
{
    if (!hfp) return 1;
    if (drain_audio() < 0) return -1;
    if (hfp->stream) {
        const int retired = bt_sco_retire(&hfp->sco, hfp->stream);
        if (retired != 1) return retired;
    }
    hfp->stream = hfp->ending = hfp->next_silence = 0;
    hfp->connected = hfp->voice = hfp->local_voice = hfp->announced = hfp->fallback = hfp->rearmed = hfp->broken = 0;
    hfp->dropped = hfp->dropped_cvsd_bytes = 0;
    hfp->silence_offset = 0;
    atomic_store_explicit(&hfp->voice_request, 0, memory_order_release);
    ++hfp->progress;
    return 1;
}

uint64_t os_classic_hfp_progress(void)
{
    if (!hfp) return 0;
    const struct bt_hfp_ag *ag = &hfp->ag;
    const struct bt_sco *sco = &hfp->sco;
    return hfp->progress ^ (uint64_t)ag->phase << 8 ^ (uint64_t)ag->stage << 12 ^
        (uint64_t)sco->links[0].phase << 16 ^ ag->transmit << 21 ^ sco->next_packet << 32 ^
        (uint64_t)ag->response_length << 48; /* a queued response leaves in the next pass */
}
