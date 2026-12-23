/* SPDX-License-Identifier: Apache-2.0 */
#include "bluetooth-classic.h"
#include "bluetooth-classic-audio.h"
#include "bt_avdtp.h"
#include "bt_avrcp.h"
#include "bt_sdp_server.h"
#include "owner-memory.h"

/* Zephyr v4.2.1 avdtp.c AVDTP_TIMEOUT. The caller limits the whole setup. */
#define AVDTP_RESPONSE_US UINT64_C(6000000)
/* Bluetooth AVRCP 1.6.3 section 6.2, T_RCP(100). */
#define AVRCP_RESPONSE_US UINT64_C(100000)
enum { FIRST_SERVICE_RECORD_HANDLE = 0x10000 };
/* A2DP 1.3 mandatory SBC sink formats and bitpool bounds. Source
 * selection intersects the same supported formats with the remote SEP. */
static const uint8_t sbc_capabilities[] = {0x3f, 0xff, 2, 250};

static struct {
    struct bt_l2cap *lower;
    struct bt_avdtp *source, *sink;
    struct bt_avrcp *control;
    struct bt_sdp_server_session *sessions;
    int (*publish)(enum ss_classic_event_type, unsigned, unsigned, const void *, size_t);
    int (*authorize)(void *, uint64_t, uint16_t, unsigned);
    void *context;
    struct bt_sdp_server sdp;
    uint64_t link, close_by, progress, retire_after;
    unsigned profile, connected, configured, have_result, pending, result;
} audio;

static struct bt_avdtp *media(void)
{
    if (audio.profile == SS_CLASSIC_A2DP_SOURCE)
        return audio.source;
    return audio.profile == SS_CLASSIC_A2DP_SINK ? audio.sink : NULL;
}

static int policy(void *unused, uint64_t link, uint16_t psm, unsigned incoming)
{
    (void)unused;
    if (link != audio.link || (incoming && audio.close_by))
        return 0;
    return audio.authorize(audio.context, link, psm, incoming);
}

static int announce(const struct bt_avdtp *avdtp)
{
    if (!audio.connected) {
        const int r = audio.publish(SS_CLASSIC_CONNECTED, 0, 0, NULL, 0);
        if (r != 1) return r;
        audio.connected = 1;
        ++audio.progress;
    }
    if (avdtp && !audio.configured) {
        const size_t mtu = bt_avdtp_media_mtu(avdtp);
        const size_t payload = mtu > SS_CLASSIC_AUDIO_HEADER ? mtu - SS_CLASSIC_AUDIO_HEADER : 0;
        const unsigned declared = os_classic_declaration->payload_bytes;
        const unsigned maximum = payload < declared ? (unsigned)payload : declared;
        const int r = audio.publish(SS_CLASSIC_AUDIO_CONFIG, maximum, 0,
                                    avdtp->configuration, sizeof(avdtp->configuration));
        if (r != 1) return r;
        audio.configured = 1;
        ++audio.progress;
    }
    return 1;
}

static int audio_received(void *context, const uint8_t *sbc, size_t bytes, unsigned frames, unsigned gap)
{
    (void)context;
    const int announced = announce(audio.sink);
    if (announced != 1) return announced;
    const int result = audio.publish(SS_CLASSIC_AUDIO_DATA, gap, frames, sbc, bytes);
    if (result == 1) ++audio.progress;
    return result;
}

static int avrcp_command(void *context, enum bt_avrcp_operation operation, unsigned released)
{
    (void)context;
    if (audio.profile == SS_CLASSIC_AVRCP && announce(NULL) != 1) return -1;
    if (!audio.connected) return -1;
    const uint8_t data[] = {(uint8_t)operation, (uint8_t)released};
    const int result = audio.publish(SS_CLASSIC_AVRCP_COMMAND, 0, 0, data, sizeof(data));
    if (result == 1) {
        ++audio.progress;
        return 1;
    }
    return -1;
}

static void avrcp_completed(void *context, enum bt_avrcp_operation operation,
                            unsigned released, enum bt_avrcp_status result)
{
    (void)context;
    (void)operation;
    (void)released;
    audio.result = result == BT_AVRCP_ACCEPTED ? 0 : (unsigned)result;
    audio.have_result = 1;
    ++audio.progress;
}

void os_classic_audio_ended(void) { memset(&audio, 0, sizeof(audio)); }

int os_classic_audio_init(struct bt_l2cap *lower,
                          int (*publish)(enum ss_classic_event_type, unsigned, unsigned, const void *, size_t),
                          int (*authorize)(void *, uint64_t, uint16_t, unsigned), void *context)
{
    const struct ss_bluetooth_classic *d = os_classic_declaration;
    if (audio.lower || !lower || !publish || !authorize || !d->links)
        return -1;
    audio.lower = lower;
    audio.publish = publish;
    audio.authorize = authorize;
    audio.context = context;
    audio.sessions = os_classic_memory(OS_CLASSIC_AUDIO_SESSIONS, (uint64_t)d->links * sizeof(*audio.sessions));
    if (!audio.sessions) return -1;
    if (d->profiles & SS_CLASSIC_A2DP_SOURCE) {
        audio.source = os_classic_memory(OS_CLASSIC_AUDIO_SOURCE, sizeof(*audio.source));
        if (!audio.source || bt_avdtp_init_source(audio.source, lower, sbc_capabilities,
                                                  AVDTP_RESPONSE_US, policy, NULL) != 1)
            return -1;
    }
    if (d->profiles & SS_CLASSIC_A2DP_SINK) {
        audio.sink = os_classic_memory(OS_CLASSIC_AUDIO_SINK, sizeof(*audio.sink));
        if (!audio.sink || bt_avdtp_init_receiver(audio.sink, lower, sbc_capabilities,
                                                  AVDTP_RESPONSE_US, policy,
                                                  audio_received, NULL) != 1)
            return -1;
    }
    if (d->profiles & SS_CLASSIC_AVRCP) {
        audio.control = os_classic_memory(OS_CLASSIC_AUDIO_CONTROL, sizeof(*audio.control));
        if (!audio.control || bt_avrcp_init(audio.control, lower, AVRCP_RESPONSE_US,
                                           policy,
                                           avrcp_command,
                                           avrcp_completed, NULL) != 1)
            return -1;
    }
    return 1;
}

int os_classic_audio_endpoint_valid(unsigned profile, const uint8_t endpoint[4])
{
    if (!(endpoint[0] | endpoint[1] | endpoint[2] | endpoint[3]))
        return 1;
    return profile == SS_CLASSIC_A2DP_SOURCE && bt_avdtp_sbc_endpoint_valid(sbc_capabilities, endpoint);
}

int os_classic_audio_begin(unsigned profile, uint64_t link, const uint8_t endpoint[4], uint64_t deadline)
{
    if (!audio.lower || !link || (audio.profile && (audio.profile != profile || audio.link != link)))
        return -1;
    if (!audio.profile) {
        struct bt_sdp_audio_profile record = {0};
        if (audio.control) {
            record.target_handle = FIRST_SERVICE_RECORD_HANDLE + 1;
            record.controller_handle = FIRST_SERVICE_RECORD_HANDLE + 2;
        }
        switch (profile) {
        case SS_CLASSIC_A2DP_SOURCE:
            if (!audio.source) return -1;
            record.source_handle = FIRST_SERVICE_RECORD_HANDLE;
            break;
        case SS_CLASSIC_A2DP_SINK:
            if (!audio.sink) return -1;
            record.sink_handle = FIRST_SERVICE_RECORD_HANDLE;
            break;
        case SS_CLASSIC_AVRCP:
            if (!audio.control) return -1;
            break;
        default:
            return -1;
        }
        if (bt_sdp_server_init_audio(&audio.sdp, audio.lower, &record, audio.lower->timeout_us,
                                     audio.lower->ertx_us, policy,
                                     NULL, audio.sessions,
                                     os_classic_declaration->links) != 1)
            return -1;
        audio.profile = profile;
        audio.link = link;
    }
    if (profile == SS_CLASSIC_A2DP_SOURCE) {
        /* A dedicated transport admits one synchronization source. Seed
         * its RTP fields from the live counter epoch and ACL generation. */
        const uint64_t seed = audio.lower->acl->hci->transport.now ^ link;
        const struct bt_avdtp_rtp rtp = {.ssrc = (uint32_t)seed,
                                         .timestamp = (uint32_t)(seed >> 16),
                                         .sequence = (uint16_t)seed};
        return bt_avdtp_connect(audio.source, link, &rtp, endpoint[0] ? endpoint : NULL, deadline);
    }
    if (profile == SS_CLASSIC_AVRCP)
        return audio.control->channel ? 1 : bt_avrcp_open(audio.control, link, deadline);
    return 1;
}

int os_classic_audio_admit(uint64_t link, uint16_t psm, unsigned incoming)
{
    if (link != audio.link || !audio.profile)
        return 0;
    if (psm == 1 && incoming)
        return bt_sdp_server_admit(&audio.sdp, link, psm, incoming);
    struct bt_avdtp *avdtp = media();
    if (psm == BT_AVDTP_PSM && avdtp)
        return bt_avdtp_admit(avdtp, link, psm, incoming);
    if (psm == BT_AVRCP_PSM && audio.control)
        return bt_avrcp_admit(audio.control, link, psm, incoming);
    return 0;
}

static const struct bt_l2cap_channel *channel(uint64_t id)
{
    if (!id) return NULL;
    for (unsigned i = 0; i < audio.lower->channel_count; ++i) {
        const struct bt_l2cap_channel *c = &audio.lower->channels[i];
        if (c->generation == id && c->state != BT_L2CAP_UNUSED) return c;
    }
    return NULL;
}

static int retire_closed_sdp_reply(struct bt_sdp_server_session *s)
{
    const struct bt_l2cap_pdu *tx = bt_l2cap_tx_pdus_const(audio.lower);
    const unsigned tx_count = bt_l2cap_tx_count(audio.lower);
    for (unsigned i = 0; i < tx_count; ++i) {
        const struct bt_l2cap_pdu *p = &tx[i];
        if (p->state == BT_L2CAP_FREE || p->serial != s->tx_serial) continue;
        if (p->channel != s->channel || p->link != s->link) return -1;
        if (p->state != BT_L2CAP_COMPLETED && p->state != BT_L2CAP_FAILED) return 0;
        if (bt_l2cap_release_result(audio.lower, p->serial) != 1) return -1;
        s->tx_serial = 0;
        return 1;
    }
    return -1;
}

static int sdp_sessions(unsigned acl_closed)
{
    int live = 0;
    for (unsigned i = 0; i < audio.sdp.session_count; ++i) {
        struct bt_sdp_server_session *s = &audio.sessions[i];
        if (!s->channel) continue;
        const struct bt_l2cap_channel *c = channel(s->channel);
        if (s->error || !c || c->state == BT_L2CAP_QUARANTINED) return -1;
        if (c->state == BT_L2CAP_CLOSED) {
            if (acl_closed && (c->completion != BT_L2CAP_CONFIRMED || c->psm != 1 ||
                c->link != audio.link || s->link != c->link)) return -1;
            if (s->tx_serial) {
                const int retired = acl_closed ? retire_closed_sdp_reply(s) : 0;
                if (retired < 0) return -1;
                if (!retired) {
                    live = 1;
                    continue;
                }
            }
            const int released = bt_sdp_server_release_channel(&audio.sdp, s->channel);
            if (released < 0) return -1;
            if (released == 1) {
                ++audio.progress;
                continue;
            }
        } else if (audio.close_by && !s->closing && c->state == BT_L2CAP_OPEN) {
            if (bt_sdp_server_close(&audio.sdp, s->channel, audio.close_by) != 1)
                return -1;
            ++audio.progress;
        }
        live = 1;
    }
    return live;
}

int os_classic_audio_pump(void)
{
    if (!audio.profile) return 0;
    if (sdp_sessions(0) < 0 || bt_sdp_server_pump(&audio.sdp) < 0) return -1;
    struct bt_avdtp *avdtp = media();
    if (avdtp) {
        const uint64_t previous = avdtp->media_retired;
        const enum bt_avdtp_stream before = avdtp->stream;
        if (bt_avdtp_pump(avdtp) < 0) return -1;
        if (previous != avdtp->media_retired || before != avdtp->stream)
            ++audio.progress;
        /* SUSPEND keeps the format. CLOSE and ABORT can leave signaling up
         * while the peer replaces the media channel and its configuration. */
        if (audio.configured && avdtp->stream != BT_AVDTP_STREAMING && avdtp->stream != BT_AVDTP_OPEN) {
            audio.configured = 0;
            if (avdtp->source) os_classic_set_tx_mtu(0);
        }
        /* The source has one packet in flight. Channel release retires
         * failed packets too, but only a successful send advances the count. */
        if (avdtp->source && audio.pending && (!avdtp->media || avdtp->media_retired == audio.retire_after)) {
            audio.result = avdtp->media_retired != audio.retire_after;
            audio.have_result = 1;
        }
    }
    if (audio.control && bt_avrcp_pump(audio.control) < 0) return -1;
    if (audio.have_result) {
        const int r = audio.publish(SS_CLASSIC_TRANSMITTED, audio.result, 0, NULL, 0);
        if (r < 0) return -1;
        if (r == 1) {
            audio.have_result = audio.pending = 0;
            ++audio.progress;
        }
    }
    if (audio.close_by) return 0;
    if (avdtp)
        return avdtp->stream == BT_AVDTP_STREAMING ? announce(avdtp) : 0;
    const struct bt_l2cap_channel *control = channel(audio.control->channel);
    return control && control->state == BT_L2CAP_OPEN ? announce(NULL) : 0;
}

int os_classic_audio_disconnected(void)
{
    if (!audio.connected || audio.close_by) return 0;
    const struct bt_avdtp *avdtp = media();
    return avdtp ? !avdtp->signal : !audio.control->channel;
}

uint64_t os_classic_audio_progress(void)
{
    return audio.progress;
}

int os_classic_audio_send(uint8_t *packet, size_t bytes, uint64_t deadline)
{
    if (!audio.connected || audio.close_by || !packet) return -1;
    if (audio.pending) return 0;
    int result;
    if (audio.profile == SS_CLASSIC_A2DP_SOURCE) {
        if (audio.source->stream == BT_AVDTP_OPEN) return 0;
        result = bt_avdtp_send(audio.source, packet, bytes, deadline);
        if (result < 0 && !audio.source->error)
            return audio.publish(SS_CLASSIC_TRANSMITTED, 1, 0, NULL, 0);
        if (result == 1) audio.retire_after = audio.source->media_retired + 1;
    } else if (audio.profile == SS_CLASSIC_AVRCP && bytes == 2) {
        result = bt_avrcp_send(audio.control, packet[0], packet[1], deadline);
    } else {
        return -1;
    }
    if (result == 1) audio.pending = 1;
    return result;
}

int os_classic_audio_close(uint64_t deadline)
{
    if (!audio.profile) return 1;
    struct bt_avdtp *avdtp = media();
    if (!audio.close_by) {
        if (avdtp && bt_avdtp_close(avdtp, deadline) != 1) return -1;
        if (audio.control && !audio.control->closing && bt_avrcp_close(audio.control, deadline) != 1)
            return -1;
        audio.close_by = deadline;
    }
    unsigned acl_closed = 0;
    const struct bt_acl *acl = audio.lower->acl;
    for (unsigned i = 0; i < acl->link_count; ++i)
        if (acl->links[i].generation == audio.link && acl->links[i].state == BT_ACL_CLOSED)
            acl_closed = 1;
    /* There can be no wire traffic after Disconnection Complete. The closing
     * workers may release only their confirmed lower channels and results. */
    if (acl_closed && ((avdtp && bt_avdtp_pump(avdtp) < 0) || (audio.control && bt_avrcp_pump(audio.control) < 0)))
        return -1;
    const int sdp = sdp_sessions(acl_closed);
    if (sdp < 0) return -1;
    if (sdp || audio.pending || (avdtp && (avdtp->signal || avdtp->media)) ||
        (audio.control && audio.control->channel))
        return 0;
    /* All callbacks have returned and L2CAP has released the channels and
     * their backing. Keep the application storage, capabilities and callbacks. */
    if (avdtp) {
        memset((char *)avdtp + offsetof(struct bt_avdtp, link), 0,
               sizeof(*avdtp) - offsetof(struct bt_avdtp, link));
        avdtp->next_serial = 1;
    }
    if (audio.control)
        memset((char *)audio.control + offsetof(struct bt_avrcp, channel), 0,
               sizeof(*audio.control) - offsetof(struct bt_avrcp, channel));
    memset((char *)&audio + offsetof(__typeof__(audio), sdp), 0, sizeof(audio) - offsetof(__typeof__(audio), sdp));
    return 1;
}

uint64_t os_classic_audio_deadline(uint64_t until)
{
    if (!audio.profile) return until;
    until = bt_sdp_server_deadline(&audio.sdp, until);
    const struct bt_avdtp *avdtp = media();
    if (avdtp) until = bt_avdtp_deadline(avdtp, until);
    return bt_avrcp_deadline(audio.control, until);
}
