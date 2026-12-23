/* SPDX-License-Identifier: Apache-2.0 */
static unsigned critical;
#define taskENTER_CRITICAL() (++critical)
#define taskEXIT_CRITICAL() (--critical)
#include "../apps/os/bluetooth-classic.c"
#include <assert.h>

SS_BLUETOOTH_CLASSIC_PROFILES_TX(1, 2, 1, SS_CLASSIC_HID | SS_CLASSIC_SPP, 2, 12, 64);

/* This owner declares no HFP gateway, except in voice_request_makes_progress; the send path still names its voice
 * request, its listener and its SDP record's admission. */
static int voice_result = -1;
static unsigned voice_asked;
int os_classic_hfp_voice(unsigned on) { voice_asked = on + 1; return voice_result; }
unsigned os_classic_hfp_sco_fault(void) { return 0; }
int os_classic_hfp_broken(const struct bt_rfcomm *serial) { return serial->phase == BT_RFCOMM_FAULT; }
uint64_t os_classic_hfp_progress(void) { return 0; }
uint64_t os_classic_audio_progress(void) { return 0; }
uint64_t os_classic_audio_deadline(uint64_t until) { return until; }
uint64_t bt_sdp_server_deadline(const struct bt_sdp_server *s, uint64_t until) { (void)s; return until; }
int os_classic_hfp_listen(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry, uint64_t link,
                          unsigned features, uint64_t deadline)
{
    (void)serial; (void)registry; (void)link; (void)features; (void)deadline;
    assert(!"No HFP listener without the gateway");
    return -1;
}
int bt_sdp_server_admit(void *server, uint64_t link, uint16_t psm, unsigned incoming)
{
    (void)server; (void)link; (void)psm; (void)incoming;
    assert(!"No SDP record without the gateway");
    return -1;
}

static struct bt_hci controller;
static unsigned notice, refusal, secure;
static struct bt_acl_link page;

static unsigned worker, registered, woke, stopping;
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return &worker; }
TaskHandle_t os_application_main_task(void) { return &notice; }
int os_application_live(void) { return stopping ? -1 : 1; }
void os_application_wake_task(TaskHandle_t task)
{
    assert(critical && task == &worker && ss_classic_event());
    woke = registered;
}

int os_application_wait_unless(uint64_t until, int (*ready)(void))
{
    assert(!critical && until == 200);
    if (!worker) {
        /* A wake before registration is discarded. The predicate must catch it. */
        assert(enqueue(SS_CLASSIC_HFP_PCM, 0, 0, NULL, 0) == 1);
        assert(!woke && ready());
    } else {
        registered = 1;
        assert(!ready());
        assert(enqueue(SS_CLASSIC_HFP_PCM, 0, 0, NULL, 0) == 1 && woke);
        registered = 0;
    }
    return SUNSTONE_DEADLINE_NOTIFIED;
}

void os_application_wake_main(void)
{
    ++notice;
}

void os_classic_notify(void) {}
int bt_acl_cancel(struct bt_acl *a, uint64_t generation, uint64_t deadline)
{ (void)a; (void)generation; (void)deadline; return 1; }

static void (*meanwhile)(void);      /* what the owner does on its core while a call takes the time */
uint64_t sunstone_deadline_now_us(void)
{
    if (meanwhile) {
        void (*other)(void) = meanwhile;
        meanwhile = NULL;
        other();
    }
    return 100;
}
void bt_security_abandon(struct bt_security *s) { (void)s; }
void os_classic_hfp_ended(void) {}
void os_classic_audio_ended(void) {}

int bt_security_expect(struct bt_security *s, uint64_t id)
{
    (void)s; (void)id;
    assert(!"this profile's link is secured by this side");
    return -1;
}

int bt_security_start(struct bt_security *s, uint64_t id)
{
    (void)s;
    (void)id;
    assert(!"No security command may use a failed page");
    return -1;
}

int bt_security_authorized(struct bt_security *s, uint64_t link_id,
                           uint64_t *generation, unsigned *sc)
{
    assert(s == &classic.security && link_id == classic.link && generation && sc);
    return (int)secure;
}

int os_classic_audio_admit(uint64_t link_id, uint16_t psm_id, unsigned incoming)
{
    (void)link_id;
    (void)psm_id;
    (void)incoming;
    assert(!"HID admission must not call the audio worker");
    return -1;
}

int bt_security_refusal(struct bt_security *s, uint64_t id)
{
    assert(s == &classic.security && id == page.generation);
    return (int)refusal;
}

int bt_security_stop(struct bt_security *s, uint64_t deadline)
{
    assert(s == &classic.security && deadline == classic.deadline);
    s->stopping = 1;
    return 1;
}

int bt_security_bond(struct bt_security *s, uint64_t id, struct ss_classic_bond *bond, unsigned *restored)
{
    (void)s;
    (void)id;
    (void)bond;
    (void)restored;
    assert(!"No link key may be exported without a live ACL");
    return -1;
}

int bt_sdp_begin(struct bt_sdp *s, struct bt_l2cap *q, uint64_t link, uint16_t uuid, uint64_t deadline)
{
    (void)s;
    (void)q;
    (void)link;
    (void)uuid;
    (void)deadline;
    assert(!"No service discovery may follow a failed page");
    return -1;
}

int os_classic_audio_endpoint_valid(unsigned profile, const uint8_t endpoint[4])
{
    (void)profile;
    assert(!(endpoint[0] | endpoint[1] | endpoint[2] | endpoint[3]));
    return 1;
}

int os_classic_audio_begin(unsigned profile, uint64_t link, const uint8_t endpoint[4], uint64_t deadline)
{
    (void)profile;
    (void)link;
    (void)endpoint;
    (void)deadline;
    assert(!"No audio worker may start without a live ACL");
    return -1;
}

static void profile_cancellation(void)
{
    classic.profile = SS_CLASSIC_A2DP_SINK;
    classic.state = OPENING;
    classic.encrypted = 1;
    classic.operation_by = 3000;
    classic.deadline = 2 * CLASSIC_RTX_US;
    controller.transport.now = 2000;
    page.state = BT_ACL_CONNECTED;
    atomic_store(&classic.closing_by, 0);
    assert(cancel_profile() == 0 && classic.state == OPENING);

    /* The lower step delivered Disconnection Complete and closed its
     * channels on this pass. The HCI reason wins if the operation also expires. */
    page.state = BT_ACL_CLOSED;
    page.reason = 0x13;
    controller.transport.now = classic.operation_by;
    secure = 0;
    assert(cancel_profile() == 1 && classic.state == CLOSING);
    assert(classic.disconnect_status == page.reason);
    assert(atomic_load(&classic.closing_by) == classic.operation_by + CLASSIC_RTX_US);
    assert(cancel_profile() == 0);

    classic.state = OPENING;
    atomic_store(&classic.closing_by, 0);
    page.state = BT_ACL_CONNECTED;
    assert(cancel_profile() == 1 && classic.state == CLOSING);
    assert(classic.disconnect_status == SS_CLASSIC_OPERATION_TIMEOUT);
    assert(atomic_load(&classic.closing_by) == classic.operation_by + CLASSIC_RTX_US);

    classic.state = OPENING;
    atomic_store(&classic.closing_by, classic.operation_by + 17);
    assert(cancel_profile() == 0 && classic.state == OPENING);
    assert(atomic_load(&classic.closing_by) == classic.operation_by + 17);

    classic.state = ACTIVE;
    atomic_store(&classic.closing_by, 0);
    assert(cancel_profile() == 0 && classic.state == ACTIVE);
    page.state = BT_ACL_CLOSED;
    assert(cancel_profile() == 1 && classic.state == CLOSING);
    assert(classic.disconnect_status == page.reason);

    /* Every profile closes when its link ends, its peer fails the link's security or its time is over, in each state. */
    const unsigned each[] = {SS_CLASSIC_SPP, SS_CLASSIC_HID, SS_CLASSIC_A2DP_SOURCE, SS_CLASSIC_A2DP_SINK};
    for (unsigned i = 0; i < sizeof(each) / sizeof(*each); ++i)
        for (unsigned state = DISCOVERING; state <= ACTIVE; ++state)
            for (unsigned why = 0; why < 3; ++why) {
                classic.profile = each[i];
                classic.state = state;
                atomic_store(&classic.closing_by, 0);
                page.state = why ? BT_ACL_CONNECTED : BT_ACL_CLOSED;
                refusal = why == 1 ? 6 : 0;
                if (why == 2 && state == ACTIVE) {
                    assert(!cancel_profile() && classic.state == ACTIVE);
                    continue;
                }
                assert(cancel_profile() == 1 && classic.state == CLOSING);
                assert(classic.disconnect_status == (why == 0 ? page.reason : why == 1 ? 6u : SS_CLASSIC_OPERATION_TIMEOUT));
                page.state = BT_ACL_CLOSED;
                assert(profile_security() == 1);      /* the lost channels can still be released */
            }
    refusal = 0;
    /* A request to send that was left when its connection ended has no time of its own. */
    classic.state = DISCONNECTING;
    classic.hid = (struct bt_hid_host){0};
    classic.output_by = 1;
    atomic_store(&classic.output_pending, 1);
    assert(os_classic_deadline(UINT64_MAX) > 1);
    atomic_store(&classic.output_pending, 0);
    /* The time a step of this pass waits for is listed; the next pass clears it. */
    bt_h4_wait(&classic.acl.hci->transport, 2);
    bt_h4_wait(&classic.acl.hci->transport, 3);
    assert(os_classic_deadline(UINT64_MAX) == 2);
    classic.acl.hci->transport.wake = 0;
    assert(os_classic_deadline(UINT64_MAX) > 3);
}

int os_classic_audio_send(uint8_t *data, size_t bytes, uint64_t by)
{
    (void)data; (void)bytes; (void)by;
    assert(!"SPP test must not call audio send");
    return -1;
}

int bt_l2cap_storage_disjoint(const struct bt_l2cap *q, const void *p, size_t n)
{
    (void)q; (void)p; (void)n;
    return 1;
}

int bt_l2cap_send(struct bt_l2cap *q, uint64_t channel, const uint8_t *p, size_t n, uint64_t by, uint64_t *serial)
{
    (void)q; (void)channel; (void)p; (void)n; (void)by; (void)serial;
    assert(!"SPP test must not call HID L2CAP send");
    return -1;
}

int bt_rfcomm_send(struct bt_rfcomm *q, const uint8_t *p, size_t n, uint64_t bound, uint64_t *serial)
{
    assert(q == &classic.serial && p && n && bound && serial);
    struct bt_rfcomm_buffer *slots = q->transmit ? q->transmit : q->tx;
    const unsigned count = q->transmit ? q->transmit_count : BT_RFCOMM_DATA;
    for (unsigned i = 0; i < count; ++i) {
        if (slots[i].state == BT_RFCOMM_FREE) {
            slots[i].serial = q->next_serial++;
            slots[i].length = n;
            slots[i].state = BT_RFCOMM_QUEUED;
            *serial = slots[i].serial;
            return 1;
        }
    }
    return 0;
}

const struct bt_rfcomm_buffer *bt_rfcomm_receive(const struct bt_rfcomm *q)
{
    (void)q;
    return NULL;
}

int bt_rfcomm_release_receive(struct bt_rfcomm *q, uint64_t serial)
{
    (void)q; (void)serial;
    return -1;
}

const struct bt_rfcomm_buffer *bt_rfcomm_result(const struct bt_rfcomm *q)
{
    const struct bt_rfcomm_buffer *slots = q->transmit ? q->transmit : q->tx;
    const unsigned count = q->transmit ? q->transmit_count : BT_RFCOMM_DATA;
    const struct bt_rfcomm_buffer *first = NULL;
    for (unsigned i = 0; i < count; ++i) {
        const struct bt_rfcomm_buffer *b = &slots[i];
        if ((b->state == BT_RFCOMM_RETIRED || b->state == BT_RFCOMM_CANCELLED) &&
            (!first || b->serial < first->serial))
            first = b;
    }
    return first;
}

int bt_rfcomm_release_result(struct bt_rfcomm *q, uint64_t serial)
{
    struct bt_rfcomm_buffer *slots = q->transmit ? q->transmit : q->tx;
    const unsigned count = q->transmit ? q->transmit_count : BT_RFCOMM_DATA;
    for (unsigned i = 0; i < count; ++i) {
        if (slots[i].serial == serial &&
            (slots[i].state == BT_RFCOMM_RETIRED || slots[i].state == BT_RFCOMM_CANCELLED)) {
            slots[i] = (struct bt_rfcomm_buffer){0};
            return 1;
        }
    }
    return -1;
}

static void spp_tx_pipeline(void)
{
    /* Negotiated RFCOMM MTU below the declared payload ceiling (e.g. 48 < 64,
     * mirroring 1012 < SS_CLASSIC_SPP_FRAME_MAX=1019 on the board): applications
     * must query ss_classic_tx_mtu() instead of assuming the declared ceiling.
     * Declared transmit_slots (12) capped by controller ACL buffers (6 > 4)
     * pipelines 6 frames in flight before backpressure. */
    const unsigned negotiated_mtu = 48;
    enum { TX_WINDOW = 6 };
    static struct bt_rfcomm_buffer tx_slots[TX_WINDOW];
    memset(tx_slots, 0, sizeof(tx_slots));
    assert(ss_bluetooth_classic.transmit_slots == 12);
    controller.transport.now = 100;
    classic.acl.hci = &controller;
    classic.profile = SS_CLASSIC_SPP;
    classic.state = OPENING;
    classic.connected = 0;
    classic.closing = 0;
    atomic_store(&classic.accepting_io, 0);
    atomic_store(&classic.tx_mtu, 0);
    atomic_store(&classic.output_pending, 0);
    classic.serial = (struct bt_rfcomm){
        .link = 1, .mtu = (uint16_t)negotiated_mtu, .dlci = 2,
        .phase = BT_RFCOMM_OPEN, .next_serial = 1,
        .transmit = tx_slots, .transmit_count = TX_WINDOW,
        .receive = classic.serial.default_receive, .receive_count = BT_RFCOMM_DATA,
    };
    assert(ss_classic_tx_mtu() == 0);
    assert(enqueue(SS_CLASSIC_CONNECTED, 0, 0, NULL, 0) == 1);
    const struct ss_classic_event *connected = ss_classic_event();
    assert(connected && connected->type == SS_CLASSIC_CONNECTED && !connected->status);
    assert(ss_classic_tx_mtu() == negotiated_mtu);
    assert(ss_classic_event_release(connected) == 1);
    uint8_t payload[64];
    memset(payload, 0x5a, sizeof(payload));
    /* Sending the declared payload_bytes ceiling fails when negotiated MTU is smaller. */
    assert(ss_classic_send(payload, sizeof(payload), 1000) == -1);
    assert(ss_classic_send(payload, negotiated_mtu + 1u, 1000) == -1);
    /* Sizing writes to ss_classic_tx_mtu() succeeds and pipelines all TX_WINDOW (6 > 4) frames. */
    classic.state = ACTIVE;
    classic.connected = 1;
    for (unsigned i = 0; i < TX_WINDOW; ++i) {
        const unsigned wakes = notice;
        assert(ss_classic_send(payload, ss_classic_tx_mtu(), 1000) == 1);
        assert(atomic_load(&classic.output_pending) == 1);
        assert(send_output() == 1);
        assert(atomic_load(&classic.output_pending) == 0 && notice == wakes + 1);
    }
    /* A seventh frame stays queued in output_pending until a slot retires. */
    assert(ss_classic_send(payload, ss_classic_tx_mtu(), 1000) == 1);
    assert(send_output() == 0 && atomic_load(&classic.output_pending) == 1);

    /* Retire two frames at once; serial_events drains both in order and frees slots. */
    tx_slots[0].state = BT_RFCOMM_RETIRED;
    tx_slots[1].state = BT_RFCOMM_RETIRED;
    assert(serial_events() == 1);
    for (unsigned i = 0; i < 2; ++i) {
        const struct ss_classic_event *e = ss_classic_event();
        assert(e && e->type == SS_CLASSIC_TRANSMITTED && !e->status);
        assert(ss_classic_event_release(e) == 1);
    }
    assert(ss_classic_event() == NULL);
    /* The seventh frame now enters bt_rfcomm immediately. */
    assert(send_output() == 1 && atomic_load(&classic.output_pending) == 0);

    /* Disconnect clears ss_classic_tx_mtu() back to zero and refuses further sends. */
    assert(enqueue(SS_CLASSIC_DISCONNECTED, 0, 0, NULL, 0) == 1);
    const struct ss_classic_event *disconnected = ss_classic_event();
    assert(disconnected && disconnected->type == SS_CLASSIC_DISCONNECTED);
    assert(ss_classic_tx_mtu() == 0);
    assert(ss_classic_send(payload, negotiated_mtu, 1000) == -1);
    assert(ss_classic_event_release(disconnected) == 1);

    /* A negotiated MTU larger than declared payload_bytes clamps ss_classic_tx_mtu(). */
    classic.serial.mtu = 128;
    assert(enqueue(SS_CLASSIC_CONNECTED, 0, 0, NULL, 0) == 1);
    connected = ss_classic_event();
    assert(connected && connected->type == SS_CLASSIC_CONNECTED);
    assert(ss_classic_tx_mtu() == sizeof(payload));
    assert(ss_classic_event_release(connected) == 1);
    assert(enqueue(SS_CLASSIC_DISCONNECTED, 0, 0, NULL, 0) == 1);
    disconnected = ss_classic_event();
    assert(disconnected && disconnected->type == SS_CLASSIC_DISCONNECTED && ss_classic_tx_mtu() == 0);
    assert(ss_classic_event_release(disconnected) == 1);
}

/* A listening request reaches the gateway after the pass has pumped it. On an idle link nothing else starts another pass,
 * so taking the request counts as progress, which does. */
static void voice_request_makes_progress(void)
{
    const struct ss_bluetooth_classic *declared = os_classic_declaration;
    struct ss_bluetooth_classic gateway = *declared;
    gateway.profiles |= SS_CLASSIC_HFP_AG;
    os_classic_declaration = &gateway;
    classic.profile = SS_CLASSIC_HFP_AG;
    classic.state = ACTIVE;
    gateway.output_storage[1] = 1;
    classic.output_by = classic.acl.hci->transport.now + 1000;
    atomic_store(&classic.output_pending, 1);
    voice_result = 1;
    const uint64_t before = os_classic_progress();
    assert(send_output() == 1 && voice_asked == 2 && !atomic_load(&classic.output_pending));
    assert(os_classic_progress() != before);
    voice_result = -1;
    os_classic_declaration = declared;
}

static int ended;
static void controller_gone(void) { ended = os_classic_ended(); }
/* A restart that meets a connect request half written waits for the call, and then no half of it is left. */
static void request_meets_restart(void)
{
    const struct ss_classic_peer peer = {.address = {1}, .minimum_security = 2};
    atomic_store(&classic.request, NO_REQUEST);
    atomic_store(&classic.ready, 1);
    meanwhile = controller_gone;
    assert(ss_classic_connect(&peer, SS_CLASSIC_SPP, NULL, 0, 0, 1000) == 1);
    assert(!ended && !atomic_load(&classic.callers));
    assert(ss_classic_connect(&peer, SS_CLASSIC_SPP, NULL, 0, 0, 1000) == 0);
    assert(os_classic_ended() == 1 && request_kind(atomic_load(&classic.request)) == NO_REQUEST && !request.peer.address[0]);
    const struct ss_classic_event *e = ss_classic_event();
    assert(e && e->type == SS_CLASSIC_DISCONNECTED && e->status == SS_CLASSIC_CONTROLLER_RESTARTED);
    assert(ss_classic_event_release(e) == 1 && !ss_classic_event());

    /* Same for a discovery request: restart emits SS_CLASSIC_DISCOVERY_DONE with CONTROLLER_RESTARTED. */
    struct ss_classic_discovery disc = {.periods = 8, .filter = SS_CLASSIC_FILTER_CLASS,
                                        .class_mask = 0x001f00u, .class_value = 0x000400u};
    atomic_store(&classic.request, NO_REQUEST);
    atomic_store(&classic.ready, 1);
    assert(ss_classic_discover(&disc, 1000000) == -1); /* timeout <= 8 * 1.28 s */
    meanwhile = controller_gone;
    assert(ss_classic_discover(&disc, 20000000) == 1);
    assert(!ended && !atomic_load(&classic.callers));
    assert(os_classic_ended() == 1 && request_kind(atomic_load(&classic.request)) == NO_REQUEST);
    e = ss_classic_event();
    assert(e && e->type == SS_CLASSIC_DISCOVERY_DONE && e->status == SS_CLASSIC_CONTROLLER_RESTARTED);
    assert(ss_classic_event_release(e) == 1 && !ss_classic_event());
}

int main(void)
{
    const struct ss_classic_peer peer = {.address = {1}, .minimum_security = 2};
    atomic_store(&classic.ready, 1);
    classic.deadline = 100000;
    struct ss_classic_peer incoming_hid = peer;
    incoming_hid.accept_hid_channels = 1;
    assert(ss_classic_connect(&incoming_hid, SS_CLASSIC_SPP, NULL, 0, 0, 1000) == -1);
    assert(ss_classic_connect(&incoming_hid, SS_CLASSIC_HID, NULL, 0, 0, 1000) == -1);
    assert(ss_classic_connect(&peer, SS_CLASSIC_SPP, NULL, 0, 0, 1000) == 1);
    assert(request_kind(atomic_load(&classic.request)) == CONNECT_REQUEST);
    assert(request.profile == SS_CLASSIC_SPP && request.deadline == 1100 && classic.profile == 0);

    page = (struct bt_acl_link){.generation = 7, .state = BT_ACL_CLOSED,
                                .status = 0x04}; /* Core Vol 1 Part F 2.4, Page Timeout. */
    classic.acl.hci = &controller;
    classic.acl.links = &page;
    classic.acl.link_count = 1;
    classic.link = page.generation;
    classic.state = CONNECTING;
    assert(secure_link() == 1);
    assert(classic.state == DISCONNECTING && classic.disconnect_status == 4);
    assert(!classic.auth_started && !classic.encrypted && !classic.failure);

    assert(enqueue(SS_CLASSIC_DISCONNECTED, classic.disconnect_status, 0, NULL, 0) == 1);
    const struct ss_classic_event *event = ss_classic_event();
    assert(notice == 1 && event && event->type == SS_CLASSIC_DISCONNECTED &&
           event->status == 4 && !event->length);
    assert(ss_classic_event_release(event) == 1 && ss_classic_event() == NULL);

    page.state = BT_ACL_CONNECTED;
    page.handle_valid = 1;
    classic.state = CONNECTING;
    refusal = 5;
    assert(secure_link() == 1 && classic.state == CLOSING && classic.disconnect_status == 5);
    assert(atomic_load(&classic.closing_by) == classic.deadline);
    assert(!classic.auth_started && !classic.encrypted && !classic.failure);
    atomic_store(&classic.closing_by, 0);

    page.state = BT_ACL_CLOSED;
    page.status = 0;
    page.reason = 0x13; /* Core Vol 1 Part F §2.20, Remote User Terminated Connection. */
    classic.state = CONNECTING;
    refusal = 0;
    assert(secure_link() == 1 && classic.state == DISCONNECTING);
    assert(classic.disconnect_status == 0x13 && !classic.failure);

    page.state = BT_ACL_CONNECTED;
    classic.state = CONNECTING;
    classic.auth_started = 1;
    classic.security.pending = 1;
    /* A peer timeout during pairing ends the link cleanly without restarting the controller. */
    assert(connection_expired(1000) == 1 && classic.state == CLOSING);
    assert(classic.disconnect_status == SS_CLASSIC_OPERATION_TIMEOUT && !classic.failure);
    assert(classic.security.stopping);
    assert(atomic_load(&classic.closing_by) == classic.deadline);
    atomic_store(&classic.closing_by, 0);
    classic.security.pending = 0;
    classic.security.stopping = 0;

    controller.last_status = 0x0c;
    controller.opcode = 0x1004;
    classic.state = SECURE_SETUP;
    assert(failed(LOWER_STEP) == -1);
    assert(os_classic_fault_detail() == UINT32_C(0x420c1004));
    assert(failed(HCI_STOP) == -1 && os_classic_fault_detail() == UINT32_C(0x420c1004));
    classic.failure = 0;
    classic.state = CONNECTING;
    uint8_t pairing_failure[] = {0x36, 7, 5, 1, 2, 3, 4, 5, 6};
    struct bt_h4_record record = {.storage = {pairing_failure, sizeof(pairing_failure)},
        .serial = 8, .type = 4, .length = sizeof(pairing_failure)};
    controller.transport.records = &record;
    controller.transport.count = 1;
    controller.opcode = 0x042c;
    classic.l2cap.error = BT_L2CAP_LOWER;
    classic.l2cap.fault_stage = BT_L2CAP_FAULT_ACL;
    classic.acl.fault_stage = BT_ACL_FAULT_DISPATCH;
    assert(failed_event(LOWER_STEP, record.serial) == -1);
    assert(os_classic_fault_detail() == UINT32_C(0x042c3605));
    assert(os_classic_fault_site() == UINT32_C(0xc43));
    assert(failed_event(HCI_STOP, record.serial) == -1);
    assert(os_classic_fault_detail() == UINT32_C(0x042c3605) &&
           os_classic_fault_site() == UINT32_C(0xc43));

    classic.failure = classic.failure_site = 0;
    classic.state = OPENING;
    classic.acl.fault_stage = BT_ACL_FAULT_HCI_STEP;
    struct a733_uart uart = {.errors = 0x82, .fault_reason = A733_UART_ERROR_READ};
    controller.transport.binding.uart = &uart;
    controller.transport.fault_reason = BT_H4_ERROR_UART;
    record.type = 2;
    record.length = 7;
    assert(failed_event(LOWER_STEP, record.serial) == -1);
    assert(os_classic_fault_site() == UINT32_C(0x235));
    assert(os_classic_fault_detail() == UINT32_C(0x80075141));

    classic.failure = classic.failure_site = 0;
    controller.transport.binding.uart = NULL;
    controller.transport.fault_reason = BT_H4_ERROR_TYPE;
    controller.transport.assembling = controller.transport.count;
    assert(failed_event(LOWER_STEP, 0) == -1);
    assert(os_classic_fault_detail() == UINT32_C(0x80000007));

    classic.failure = classic.failure_site = 0;
    classic.state = OPENING;
    classic.l2cap.error = BT_L2CAP_PROTOCOL;
    classic.l2cap.fault_stage = BT_L2CAP_FAULT_SIGNAL;
    classic.l2cap.fault_header = 4;
    assert(failed_event(LOWER_STEP, 0) == -1);
    assert(os_classic_fault_detail() == UINT32_C(0x00020504));
    assert(os_classic_fault_site() == UINT32_C(0x145));

    classic.state = DISCOVERING;
    classic.profile = SS_CLASSIC_HID;
    classic.hid = (struct bt_hid_host){.acl = classic.link, .l2cap = &classic.l2cap,
        .state = BT_HID_HOST_LISTENING, .incoming = 1};
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 1) == -1);
    secure = 1;
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 1) == 0);
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 0) == 1);
    classic.peer = incoming_hid;
    assert(psm(NULL, classic.link + 1, BT_HID_CONTROL_PSM, 1) == 0);
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 1) == 1);
    assert(psm(NULL, classic.link, BT_HID_INTERRUPT_PSM, 1) == 0);
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 0) == 0);
    classic.restore_only = 1;
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 1) == 0);
    classic.encrypted = 1;
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 1) == 1);
    classic.state = CLOSING;
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 1) == 0);
    secure = 0;
    assert(profile_security() == 0);
    classic.hid.state = BT_HID_HOST_CLOSING;
    assert(profile_security() == 1);
    assert(psm(NULL, classic.link, BT_HID_CONTROL_PSM, 1) == -1);
    profile_cancellation();
    spp_tx_pipeline();
    voice_request_makes_progress();
    request_meets_restart();
    for (worker = 0; worker < 2; ++worker) {
        const unsigned wakes = notice;
        assert(ss_classic_event_wait_until(200) == 1 && notice == wakes + 1);
        assert(!event_waiter && !critical);
        event = ss_classic_event();
        assert(event && event->type == SS_CLASSIC_HFP_PCM);
        assert(ss_classic_event_release(event) == 1 && !ss_classic_event());
    }
    assert(ss_classic_event_wait_until(100) == 0 && !event_waiter);
    stopping = 1;
    assert(ss_classic_event_wait_until(UINT64_MAX) == -1 && !event_waiter);
    return 0;
}
