/* SPDX-License-Identifier: Apache-2.0 */
/* The headset service and its gateway protocol over one stand-in channel and audio connection: what is queued leaves
 * in the same wake, a full event queue holds no received audio, and audio closes once its last packet has left. */
#include "../apps/os/bluetooth-classic-hfp.c"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct bt_hci controller;
static struct bt_acl acl = {.hci = &controller};
static struct bt_l2cap l2cap = {.acl = &acl};
static struct bt_rfcomm_registry registry;
static struct bt_rfcomm serial;
static struct bt_sco_link audio_link;
static struct hfp_worker worker;
static struct bt_sco_packet received;
static char sent[64];
static struct ss_classic_event marker;
static unsigned room, voices, configurations, losses, frames, opens, closes;

int bt_rfcomm_pump(struct bt_rfcomm *r) { assert(r == &serial); return 1; }
const struct bt_rfcomm_buffer *bt_rfcomm_receive(const struct bt_rfcomm *r) { assert(r == &serial); return NULL; }
int bt_rfcomm_send(struct bt_rfcomm *r, const uint8_t *p, size_t n, uint64_t deadline, uint64_t *id)
{
    assert(r == &serial && n < sizeof(sent) && deadline > controller.transport.now && serial.tx[0].state == BT_RFCOMM_FREE);
    memcpy(sent, p, n);
    sent[n] = 0;
    serial.tx[0] = (struct bt_rfcomm_buffer){.serial = *id = 1, .accepted = 1, .state = BT_RFCOMM_RETIRED};
    return 1;
}
int bt_rfcomm_release_result(struct bt_rfcomm *r, uint64_t id)
{
    assert(r == &serial && id == 1);
    serial.tx[0].state = BT_RFCOMM_FREE;
    return 1;
}
int bt_sco_open(struct bt_sco *q, const struct bt_hfp_ag *ag, unsigned listening, uint64_t deadline, uint64_t *id)
{
    assert(q == &worker.sco && ag == &worker.ag && !listening && deadline > controller.transport.now);
    audio_link = (struct bt_sco_link){.generation = *id = 1, .codec = 1, .phase = BT_SCO_FEATURE_QUEUED};
    ++opens;
    return 1;
}
static unsigned l2cap_broken;
int bt_l2cap_link_broken(const struct bt_l2cap *q, uint64_t link)
{ (void)q; (void)link; return (int)l2cap_broken; }
int bt_sco_close(struct bt_sco *q, uint64_t generation, uint64_t deadline)
{
    assert(q == &worker.sco && generation == audio_link.generation && deadline > controller.transport.now);
    audio_link.local_closed = 1;
    audio_link.phase = BT_SCO_DISCONNECT_QUEUED;
    audio_link.deadline = deadline;
    ++closes;
    return 1;
}
const struct bt_sco_packet *bt_sco_result(const struct bt_sco *q) { (void)q; return NULL; }
const struct bt_sco_packet *bt_sco_receive(const struct bt_sco *q)
{ (void)q; return received.state == BT_SCO_RECEIVED ? &received : NULL; }
int bt_sco_release_receive(struct bt_sco *q, uint64_t id)
{ (void)q; assert(id == received.serial); received.state = BT_SCO_FREE; return 1; }
static unsigned full, prepared, accepted;
int bt_sco_send(struct bt_sco *q, uint64_t g, const uint8_t *p, size_t n, uint64_t d, uint64_t *id)
{
    (void)g; (void)d;
    if (audio_link.codec == 2) {
        if (full) return 0;
        assert(p == worker.silence + accepted && n <= q->mtu && accepted + n <= BT_MSBC_FRAME);
        accepted += n;
    }
    *id = q->next_packet++;
    return 1;
}

int bt_sco_reopen(struct bt_sco *q, uint64_t old, uint64_t deadline, uint64_t *id)
{
    assert(q == &worker.sco && audio_link.phase == BT_SCO_CLOSED && old == audio_link.generation);
    assert(deadline > controller.transport.now && received.state == BT_SCO_FREE);
    audio_link = (struct bt_sco_link){.generation = *id = old + 1, .codec = 1, .phase = BT_SCO_FEATURE_QUEUED};
    return 1;
}

void bt_msbc_resync(struct bt_msbc *c) { (void)c; }
void bt_msbc_silence(struct bt_msbc *c, uint8_t frame[BT_MSBC_FRAME]) { (void)c; (void)frame; ++prepared; }
int bt_msbc_receive(struct bt_msbc *c, uint8_t byte, unsigned damaged, uint8_t pcm[BT_MSBC_PCM])
{
    static unsigned bytes;
    (void)c; (void)byte; (void)damaged; (void)pcm;
    return ++bytes % BT_MSBC_FRAME == 0;
}
int bt_sco_retry_cvsd(struct bt_sco *q, uint64_t old, uint64_t deadline, uint64_t *id)
{ (void)q; (void)old; (void)deadline; (void)id; assert(!"bt_sco_retry_cvsd"); return -1; }
int bt_rfcomm_release_receive(struct bt_rfcomm *r, uint64_t id)
{ (void)r; (void)id; assert(!"bt_rfcomm_release_receive"); return -1; }
const struct bt_rfcomm_buffer *bt_rfcomm_result(const struct bt_rfcomm *r) { (void)r; return NULL; }
int bt_rfcomm_close(struct bt_rfcomm *r, uint64_t bound) { (void)r; (void)bound; assert(!"bt_rfcomm_close"); return -1; }
int bt_rfcomm_release(struct bt_rfcomm *r) { (void)r; assert(!"bt_rfcomm_release"); return -1; }
int bt_rfcomm_storage_disjoint(const struct bt_rfcomm *r, const void *p, size_t n)
{ (void)r; (void)p; (void)n; assert(!"bt_rfcomm_storage_disjoint"); return -1; }
int bt_l2cap_storage_disjoint(const struct bt_l2cap *q, const void *p, size_t n)
{ (void)q; (void)p; (void)n; assert(!"bt_l2cap_storage_disjoint"); return -1; }
int bt_h4_receive_disjoint(const struct bt_h4 *h, const void *p, size_t n)
{ (void)h; (void)p; (void)n; assert(!"bt_h4_receive_disjoint"); return -1; }

static int publish_event(enum ss_classic_event_type type, unsigned status, unsigned count, const void *data, size_t bytes)
{
    if (!room) return 0;
    --room;
    if (type == SS_CLASSIC_HFP_VOICE) {
        assert(status == !(voices & 1u));
        ++voices;
    } else if (type == SS_CLASSIC_AUDIO_CONFIG) ++configurations;
    else if (type == SS_CLASSIC_HFP_PCM && count) {
        assert((status & 3u) == HFP_LOST && !bytes && !data);
        marker = (struct ss_classic_event){type, status, count, bytes, data};
        ++losses;
    } else if (type == SS_CLASSIC_HFP_PCM && bytes) ++frames;
    else assert(!"unexpected event");
    return 1;
}
/* One wake of the service (apps/os/bluetooth.c serve): passes until one changes nothing. */
static void wake(void)
{
    uint64_t before;
    do {
        before = os_classic_hfp_progress();
        unsigned audio_end;
        assert(os_classic_hfp_pump(&serial, &audio_end) >= 0 && !audio_end);
    } while (os_classic_hfp_progress() != before);
}
static void packet(unsigned length, unsigned status)
{
    received = (struct bt_sco_packet){.serial = received.serial + 1, .link = audio_link.generation,
                                      .length = length, .status = status, .state = BT_SCO_RECEIVED};
    wake();
    assert(received.state == BT_SCO_FREE);
}

static void setup(unsigned voice)
{
    controller.transport.now = 1000;
    controller.command_timeout_us = 4000000;
    serial = (struct bt_rfcomm){.registry = &registry, .l2cap = &l2cap, .link = 5, .channel = 6, .mtu = 100, .phase = BT_RFCOMM_OPEN};
    worker = (struct hfp_worker){.publish = publish_event, .features = voice ? SS_CLASSIC_HFP_VOICE_RECOGNITION : 0, .connected = 1,
        .sco = {.acl = &acl, .links = &audio_link, .link_count = 1, .active_tx = BT_SCO_PACKETS, .capacity = 4, .credits = 4,
                .mtu = 48, .binding = {.response_timeout_us = 4000000}},
        .ag = {.rfcomm = &serial, .registry = &registry, .link = 5, .channel = 6, .timeout_us = 4000000, .now = 1000,
               .phase = BT_HFP_AG_READY, .stage = 4, .voice = voice, .hf_features = BT_HFP_AG_HF_VOICE}};
    hfp = &worker;
}

int main(void)
{
    /* A continuous CVSD stream needs no recognition event. */
    setup(0);
    worker.deadline = 5000000;
    room = 2;
    wake();
    assert(opens == 1);
    audio_link.phase = BT_SCO_OPEN;
    packet(48, 0);
    assert(configurations == 1 && frames == 1 && !voices && !losses && !closes);

    /* SCO timed out while RFCOMM stayed open. Retire the last packet and
     * give the owner the link-loss reason for its reconnect policy. */
    audio_link.phase = BT_SCO_CLOSED;
    audio_link.reason = 0x08;
    received.state = BT_SCO_RECEIVED;
    unsigned audio_end;
    assert(os_classic_hfp_pump(&serial, &audio_end) >= 0 && audio_end == 0x08);
    assert(received.state == BT_SCO_FREE && frames == 1 && !os_classic_hfp_broken(&serial));

    /* A failed setup has a status, with no disconnection reason. */
    audio_link = (struct bt_sco_link){.generation = worker.stream, .phase = BT_SCO_CLOSED, .status = 0x08};
    assert(os_classic_hfp_pump(&serial, &audio_end) >= 0 && audio_end == 0x08);
    audio_link.status = 0x11; /* Unsupported feature or parameter value. */
    assert(os_classic_hfp_pump(&serial, &audio_end) >= 0 && audio_end == SS_CLASSIC_PROFILE_REFUSED);

    setup(1);
    opens = configurations = frames = 0;
    room = 1;

    /* The application opens the microphone on a quiet connection: the headset is told in the same wake, and the audio
     * connection opens. Nothing else would wake the service before the response expires. */
    assert(os_classic_hfp_voice(1) == 1);
    wake();
    assert(!strcmp(sent, "\r\n+BVRA: 1\r\n") && worker.ag.recognition && voices == 1 && opens == 1);

    /* The service wakes for the headset's answer to a codec offer, which also has a bound once the offer has left; a
     * faulted gateway serves no timer. */
    worker.ag.codec_deadline = 7000;
    controller.transport.wake = 0;
    wake();
    assert(controller.transport.wake == 7000);
    worker.ag.codec_deadline = 0;

    /* The next silence packet is a time to wake for, and not while the audio connection ends. */
    audio_link.phase = BT_SCO_OPEN;
    worker.next_silence = 1500;
    controller.transport.wake = 0;
    wake();
    assert(controller.transport.wake == 1500);
    worker.ending = 1;
    controller.transport.wake = 0;
    wake();
    assert(!controller.transport.wake);
    worker.ending = 0;
    audio_link.phase = BT_SCO_CLOSED;

    /* The application takes no events: the audio is dropped and counted, and no packet stays in the controller's
     * receive records, first without an announced rate and then when the recognition ends. */
    audio_link.phase = BT_SCO_OPEN;
    packet(48, 0);
    assert(!configurations && worker.dropped == 1);
    packet(31, 0);
    room = 2; /* CONFIG and the marker fill the queue again. */
    packet(17, 0);
    assert(configurations == 1 && losses == 1 && !frames && worker.dropped == 1);
    assert(marker.restored == 2 && ss_classic_hfp_dropped_cvsd_bytes(&marker) == 79);
    packet(13, 3); /* Partial loss invalidates the gap even with a known payload length. */
    packet(48, 0);
    room = 2;
    packet(48, 0);
    assert(losses == 2 && frames == 1 && !worker.dropped);
    assert(marker.restored == 3 && marker.status == HFP_LOST && !ss_classic_hfp_dropped_cvsd_bytes(&marker));
    worker.ag.recognition = 0;
    packet(48, 0);
    assert(voices == 1 && closes == 1);

    /* A restart can arrive before the application makes room for VOICE off. */
    assert(os_classic_hfp_voice(1) == 1);
    wake();

    /* A packet waiting when VOICE off reaches the application must retire without publishing audio. */
    room = 3;
    packet(48, 0);
    assert(voices == 3 && closes == 1 && losses == 2 && frames == 1);

    /* The next activation starts a clean recording even though the previous one ended with a full queue. */
    audio_link.phase = BT_SCO_CLOSED;
    room = 4;
    wake();
    assert(voices == 3 && audio_link.phase == BT_SCO_FEATURE_QUEUED);
    audio_link.phase = BT_SCO_OPEN;
    packet(48, 0);
    assert(configurations == 2 && losses == 2 && frames == 2 && !worker.dropped_cvsd_bytes);

    /* Even with broken L2CAP, os_classic_hfp_end closes open SCO audio first and skips RFCOMM wire close. */
    struct bt_acl_link acl_link = {.generation = 5, .state = BT_ACL_CONNECTED};
    acl.links = &acl_link;
    acl.link_count = 1;
    audio_link.acl_generation = 5;
    audio_link.phase = BT_SCO_OPEN;
    l2cap_broken = 1;
    packet(48, 0);
    assert(frames == 2);
    assert(os_classic_hfp_end(&serial, controller.transport.now + 4000) == 0);
    assert(closes == 2 && audio_link.phase == BT_SCO_DISCONNECT_QUEUED);
    assert(os_classic_hfp_end(&serial, controller.transport.now + 4000) == 0);
    audio_link.phase = BT_SCO_CLOSED;
    assert(os_classic_hfp_end(&serial, controller.transport.now + 4000) == 1);
    l2cap_broken = 0;

    /* Stop arrives while the start response still awaits RFCOMM acceptance. */
    setup(1);
    room = 2;
    voices = 0;
    assert(os_classic_hfp_voice(1) == 1);
    assert(os_classic_hfp_pump(&serial, &audio_end) == 1 && !audio_end);
    assert(worker.ag.response_length && !worker.ag.recognition);
    assert(os_classic_hfp_voice(0) == 1);
    wake();
    assert(!strcmp(sent, "\r\n+BVRA: 0\r\n") && !worker.ag.recognition && voices == 2);
    /* Restart before the first setup completes. Its first packet still
     * belongs to the stopped activation. */
    room = 3;
    frames = 0;
    assert(os_classic_hfp_voice(1) == 1);
    wake();
    assert(voices == 3 && audio_link.phase == BT_SCO_FEATURE_QUEUED);
    audio_link.phase = BT_SCO_OPEN;
    packet(48, 0);
    assert(!frames && audio_link.phase == BT_SCO_DISCONNECT_QUEUED);
    audio_link.phase = BT_SCO_CLOSED;
    wake();
    assert(audio_link.generation == 2 && audio_link.phase == BT_SCO_FEATURE_QUEUED);
    audio_link.phase = BT_SCO_OPEN;
    packet(48, 0);
    assert(frames == 1);

    /* Two 48-byte packets while CONFIG is blocked lose one 60-byte frame.
     * The next packet completes the frame that began in the second packet. */
    setup(0);
    worker.deadline = 5000000;
    room = configurations = frames = losses = 0;
    wake();
    audio_link.codec = 2;
    audio_link.phase = BT_SCO_OPEN;
    worker.next_silence = 1500;
    packet(48, 0);
    packet(48, 0);
    room = 3;
    packet(48, 0);
    assert(configurations == 1 && losses == 1 && frames == 1);

    assert(marker.restored == 1 && marker.status == HFP_LOST && !ss_classic_hfp_dropped_cvsd_bytes(&marker));
    /* A full SCO queue delays the first fragment. The 48-byte and 12-byte
     * fragments must still share the original sequence header. */
    controller.transport.now = worker.next_silence;
    full = 1;
    wake();
    assert(prepared == 1 && !accepted);
    full = 0;
    wake();
    assert(prepared == 1 && accepted == BT_MSBC_FRAME);
    assert(worker.next_silence == controller.transport.now + BT_MSBC_FRAME_US);
    puts("PASS mSBC silence preserves the sequence across a full SCO queue");
    puts("PASS headset service: CVSD, repeated recognition and mSBC framing across a full queue");
    return 0;
}
