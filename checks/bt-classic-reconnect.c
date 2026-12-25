/* SPDX-License-Identifier: Apache-2.0 */
/* The resident HFP gateway between connections, against one fake ACL slot:
 * one DISCONNECTED an outage, paging on BlueZ's backoff after a failed page
 * or link loss, waiting for the peer's own connection after it ended the
 * connection, and the application's final close. */
static unsigned critical;
#define taskENTER_CRITICAL() (++critical)
#define taskEXIT_CRITICAL() (--critical)
#include "../apps/os/bluetooth-classic.c"
#include <assert.h>
#include <stdio.h>

SS_BLUETOOTH_CLASSIC_SYNC_PROFILES(1, 2, 1, 1, SS_CLASSIC_HFP_AG | SS_CLASSIC_HID | SS_CLASSIC_SPP, 8, 64);

#define UNUSED_CALL(...) do { assert(!"unexpected call"); return -1; } while (0)

static struct bt_hci controller;
static struct bt_acl_link slot;
static uint64_t next_generation = 1, attached, listened_until;
static unsigned refusing; /* another device asked for a connection, and its refusal is not finished */
static unsigned pages, listens, ends, recoveries, disconnects, listeners;
static unsigned retire_during_close;
static unsigned main_tag, worker_tag, main_wakes, worker_wakes, radio_wakes;
static TaskHandle_t main_task, current_task;
static unsigned settle(void);

TaskHandle_t os_application_main_task(void) { return main_task; }
int os_application_live(void) { return 1; }
void os_application_wake_task(TaskHandle_t task)
{
    assert(critical && task && task == &worker_tag && ss_classic_event());
    ++worker_wakes;
}
int os_application_wait_unless(uint64_t until, int (*ready)(void))
{
    assert(!critical && until > controller.transport.now && !ready());
    settle();
    assert(ready());
    return SUNSTONE_DEADLINE_NOTIFIED;
}
void os_application_wake_main(void)
{
    ++main_wakes;
    /* The consumer can run as soon as it is woken, before enqueue returns. */
    const struct ss_classic_event *event = ss_classic_event();
    if (event && (event->type == SS_CLASSIC_DISCOVERY_DONE ||
                  (event->type == SS_CLASSIC_DISCONNECTED && !event->restored))) {
        assert(request_kind(atomic_load(&classic.request)) == NO_REQUEST && classic.state == INITIAL);
        assert(!request.deadline && !ss_bluetooth_classic.bond_storage[0].key[0]);
    }
}
void os_classic_notify(void) { ++radio_wakes; }
uint64_t sunstone_deadline_now_us(void)
{
    if (retire_during_close) {
        retire_during_close = 0;
        assert(inquiry_step(1, classic.deadline) == 1 && classic.state == INITIAL);
    }
    return controller.transport.now;
}
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return current_task; }

int bt_acl_connect(struct bt_acl *a, const struct bt_acl_peer *peer, uint64_t deadline, uint64_t *generation)
{
    assert(a == &classic.acl && slot.state == BT_ACL_UNUSED && deadline > controller.transport.now);
    assert(!memcmp(peer->address, classic.peer.address, 6));
    if (refusing) return 0;
    slot = (struct bt_acl_link){.generation = next_generation++, .state = BT_ACL_CONNECTING, .deadline = deadline};
    memcpy(slot.peer.address, peer->address, 6);
    *generation = slot.generation;
    ++pages;
    return 1;
}

int bt_acl_listen(struct bt_acl *a, const uint8_t address[6], uint64_t deadline, uint64_t *generation)
{
    assert(a == &classic.acl && slot.state == BT_ACL_UNUSED && !memcmp(address, classic.peer.address, 6));
    slot = (struct bt_acl_link){.generation = next_generation++, .state = BT_ACL_WAIT_REQUEST,
                                .incoming = 1, .deadline = deadline};
    memcpy(slot.peer.address, address, 6);
    *generation = slot.generation;
    listened_until = deadline;
    ++listens;
    return 1;
}

int bt_security_attach(struct bt_security *s, uint64_t generation)
{
    assert(s == &classic.security && !attached && generation == slot.generation);
    attached = generation;
    return 1;
}

int bt_security_detach(struct bt_security *s, uint64_t generation)
{
    assert(s == &classic.security && attached == generation && generation == slot.generation);
    assert(slot.state == BT_ACL_CLOSED || slot.state == BT_ACL_WAIT_REQUEST);
    attached = 0;
    return 1;
}

static int broken;   /* the peer broke the protocol on the current link */
int bt_l2cap_link_broken(const struct bt_l2cap *q, uint64_t generation)
{ assert(q == &classic.l2cap); return broken && generation == slot.generation; }

int bt_l2cap_retire_link(struct bt_l2cap *q, uint64_t generation)
{
    assert(q == &classic.l2cap && !attached && generation == slot.generation);
    slot = (struct bt_acl_link){0};
    broken = 0;
    return 1;
}

static unsigned cancels;
int bt_acl_cancel(struct bt_acl *a, uint64_t generation, uint64_t deadline)
{
    assert(a == &classic.acl && generation == slot.generation);
    assert(deadline > controller.transport.now);
    if (slot.state == BT_ACL_CONNECT_QUEUED || slot.state == BT_ACL_CONNECTING) {
        slot.state = slot.state == BT_ACL_CONNECT_QUEUED ? BT_ACL_CLOSED : BT_ACL_CANCEL_QUEUED;
        ++cancels;
        return 1;
    }
    return 0;
}

int bt_acl_disconnect(struct bt_acl *a, uint64_t generation, uint64_t deadline)
{
    assert(a == &classic.acl && generation == slot.generation && slot.state == BT_ACL_CONNECTED);
    assert(deadline > controller.transport.now);
    slot.state = BT_ACL_DISCONNECT_QUEUED;
    ++disconnects;
    return 1;
}

int bt_security_refusal(struct bt_security *s, uint64_t generation)
{
    assert(s == &classic.security && generation == slot.generation);
    return 0;
}

int bt_sdp_server_admit(void *server, uint64_t link, uint16_t psm, unsigned incoming)
{ (void)server; (void)link; (void)psm; (void)incoming; return 1; }
int os_classic_audio_admit(uint64_t link, uint16_t psm, unsigned incoming)
{ (void)link; (void)psm; (void)incoming; UNUSED_CALL(); }
int bt_hid_host_admit(const struct bt_hid_host *h, uint64_t link, uint16_t psm)
{ (void)h; (void)link; (void)psm; UNUSED_CALL(); }
static unsigned starts, expects;   /* who secures the link: this side, or the peer that opened it */
static int secured = 1;
int bt_security_expect(struct bt_security *s, uint64_t generation)
{
    assert(s == &classic.security && generation == slot.generation && slot.state == BT_ACL_CONNECTED);
    ++expects;
    return 1;
}

int bt_security_start(struct bt_security *s, uint64_t generation)
{
    ++starts;
    assert(s == &classic.security && generation == slot.generation && slot.state == BT_ACL_CONNECTED);
    return 1;
}

int bt_security_bond(struct bt_security *s, uint64_t generation, struct ss_classic_bond *bond, unsigned *restored)
{
    assert(s == &classic.security && generation == slot.generation);
    memset(bond, 0, sizeof(*bond));
    *restored = 1; /* The key this session's pairing left in the key table. */
    return secured;
}

int bt_security_authorized(struct bt_security *s, uint64_t link, uint64_t *generation, unsigned *sc)
{
    assert(s == &classic.security && link == slot.generation);
    *generation = link;
    *sc = 1;
    return secured;
}

int os_classic_hfp_listen(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry, uint64_t link,
                          unsigned features, uint64_t deadline)
{
    assert(serial == &classic.serial && registry == &classic.registry && link == slot.generation);
    assert(features == classic.peer.hfp_features && deadline == classic.operation_by);
    serial->phase = BT_RFCOMM_LISTENING;
    ++listeners;
    return 1;
}

static unsigned hold_end;
int os_classic_hfp_end(struct bt_rfcomm *serial, uint64_t deadline)
{
    assert(serial == &classic.serial && deadline > controller.transport.now);
    ++ends;
    if (hold_end) return 0;
    serial->phase = BT_RFCOMM_OFF;
    return 1;
}

int os_classic_hfp_recover(void)
{
    assert(slot.state == BT_ACL_CLOSED);
    ++recoveries;
    return 1;
}

int os_classic_hfp_close(struct bt_rfcomm *serial, uint64_t deadline) { (void)serial; (void)deadline; UNUSED_CALL(); }
int os_classic_hfp_open(struct bt_rfcomm *serial, struct bt_rfcomm_registry *registry, const struct bt_sdp *s,
                        uint8_t channel, unsigned features, uint64_t deadline)
{ (void)serial; (void)registry; (void)s; (void)channel; (void)features; (void)deadline; UNUSED_CALL(); }
int os_classic_hfp_voice(unsigned on) { (void)on; UNUSED_CALL(); }
unsigned os_classic_hfp_brsf(unsigned features) { return features; }
unsigned os_classic_hfp_sco_fault(void) { return 0; }
int os_classic_hfp_broken(const struct bt_rfcomm *serial) { return serial->phase == BT_RFCOMM_FAULT; }
int bt_acl_incoming(struct bt_acl *a, uint64_t timeout) { (void)a; (void)timeout; UNUSED_CALL(); }
int bt_acl_stop(struct bt_acl *a, uint64_t deadline) { (void)a; (void)deadline; UNUSED_CALL(); }
static unsigned inquiries, inquiry_emit_device;
int bt_classic_inquiry_init(struct bt_classic_inquiry *q, struct bt_hci *h,
                            const struct bt_classic_inquiry_config *cfg, uint64_t deadline)
{
    assert(q == &classic.inquiry && q->state == BT_CLASSIC_INQUIRY_OFF && h == &controller &&
           cfg && cfg->uuid[0] == 7 && cfg->periods == 8);
    assert(deadline > controller.transport.now);
    memset(q, 0, sizeof(*q));
    q->state = BT_CLASSIC_INQUIRY_ACTIVE;
    q->deadline = deadline;
    ++inquiries;
    return 1;
}
int bt_classic_inquiry_record(struct bt_classic_inquiry *q, const struct bt_h4_record *r) { (void)q; (void)r; UNUSED_CALL(); }
/* The inquiry ends with five reports, two of them with services; when inquiry_emit_device is set,
 * also publishes a matched device with a long UTF-8 name to verify payload truncation and delivery. */
int bt_classic_inquiry_pump(struct bt_classic_inquiry *q)
{
    q->reports = 5; q->uuid_reports = 2;
    if (inquiry_emit_device && !q->count) {
        struct bt_classic_inquiry_device *d = &q->devices[0];
        const uint8_t addr[6] = {2, 0, 0, 0, 0, 2};
        memcpy(d->peer.address, addr, 6);
        d->peer.page_scan_mode = 1;
        d->peer.clock_offset = 0x9234;
        d->class_of_device[1] = 0x04;
        d->rssi = -45;
        d->flags = BT_CLASSIC_INQUIRY_UUID | BT_CLASSIC_INQUIRY_RSSI | BT_CLASSIC_INQUIRY_NAME;
        /* 47 ASCII bytes + one 3-byte UTF-8 character (50 bytes) > 48-byte room (64 - 16): must truncate cleanly to 47. */
        memset(d->name, 'x', 47);
        d->name[47] = 0xe2; d->name[48] = 0x80; d->name[49] = 0x99;
        d->name_length = 50;
        d->dirty = 1;
        q->count = 1;
    }
    q->state = BT_CLASSIC_INQUIRY_DONE;
    return 1;
}
void bt_classic_inquiry_stop(struct bt_classic_inquiry *q) { assert(released()); q->stopping = 1; }
const struct bt_classic_inquiry_device *bt_classic_inquiry_next(const struct bt_classic_inquiry *q)
{
    for (unsigned i = 0; i < q->count; ++i)
        if (q->devices[i].dirty) return &q->devices[i];
    return NULL;
}
int bt_classic_inquiry_ack(struct bt_classic_inquiry *q, const struct bt_classic_inquiry_device *d)
{
    assert(q == &classic.inquiry && d == &q->devices[0] && d->dirty);
    q->devices[0].dirty = 0;
    return 1;
}
int bt_hci_step(struct bt_hci *h, unsigned budget, uint64_t deadline) { (void)budget; (void)deadline; return h == &controller ? 1 : -1; }
void bt_acl_le_prepare(struct bt_acl *a) { (void)a; }
int bt_acl_le_take(struct bt_acl *a, const struct bt_h4_record *r) { (void)a; (void)r; return 0; }
int bt_acl_le_register(struct bt_acl *a, const struct bt_acl_le_ops *o, void *c, unsigned n) { (void)a; (void)o; (void)c; (void)n; return -1; }
const struct bt_h4_record *bt_hci_next(const struct bt_hci *h) { (void)h; return NULL; }
int bt_hci_release(struct bt_hci *h, uint64_t serial) { (void)h; (void)serial; UNUSED_CALL(); }
int bt_hid_host_begin(struct bt_hid_host *h, const struct bt_sdp *s, unsigned record, uint64_t deadline,
                      int (*publish)(void *, enum bt_hid_host_event, const uint8_t *, size_t), void *context)
{ (void)h; (void)s; (void)record; (void)deadline; (void)publish; (void)context; UNUSED_CALL(); }
int bt_hid_host_close(struct bt_hid_host *h, uint64_t deadline) { (void)h; (void)deadline; UNUSED_CALL(); }
int bt_hid_host_descriptor(const struct bt_sdp *s, unsigned record, const uint8_t **descriptor, size_t *bytes)
{ (void)s; (void)record; (void)descriptor; (void)bytes; UNUSED_CALL(); }
int bt_hid_host_listen(struct bt_hid_host *h, struct bt_l2cap *q, uint64_t acl, uint64_t deadline,
                       int (*publish)(void *, enum bt_hid_host_event, const uint8_t *, size_t), void *context)
{ (void)h; (void)q; (void)acl; (void)deadline; (void)publish; (void)context; UNUSED_CALL(); }
int bt_hid_host_output(struct bt_hid_host *h, const uint8_t *p, size_t n, uint8_t *scratch, size_t room,
                       uint64_t deadline)
{ (void)h; (void)p; (void)n; (void)scratch; (void)room; (void)deadline; UNUSED_CALL(); }
int bt_rfcomm_close(struct bt_rfcomm *q, uint64_t bound) { (void)q; (void)bound; UNUSED_CALL(); }
int bt_rfcomm_release(struct bt_rfcomm *q) { (void)q; UNUSED_CALL(); }
int bt_rfcomm_send(struct bt_rfcomm *q, const uint8_t *p, size_t n, uint64_t bound, uint64_t *serial)
{ (void)q; (void)p; (void)n; (void)bound; (void)serial; UNUSED_CALL(); }
int bt_sdp_begin(struct bt_sdp *s, struct bt_l2cap *q, uint64_t link, uint16_t uuid, uint64_t deadline)
{ (void)s; (void)q; (void)link; (void)uuid; (void)deadline; UNUSED_CALL(); }
int bt_sdp_close(struct bt_sdp *s, uint64_t bound) { (void)s; (void)bound; UNUSED_CALL(); }
int bt_sdp_pump(struct bt_sdp *s) { (void)s; UNUSED_CALL(); }
int bt_sdp_release(struct bt_sdp *s) { (void)s; UNUSED_CALL(); }
int bt_rfcomm_pump(struct bt_rfcomm *q) { (void)q; UNUSED_CALL(); }
int bt_sdp_server_close(struct bt_sdp_server *s, uint64_t channel, uint64_t bound)
{ (void)s; (void)channel; (void)bound; UNUSED_CALL(); }
int bt_sdp_server_init(struct bt_sdp_server *s, struct bt_l2cap *l, const struct bt_sdp_ag_profile *p,
                       uint64_t response, uint64_t query, int (*policy)(void *, uint64_t, uint16_t, unsigned),
                       void *context, struct bt_sdp_server_session *sessions, unsigned count)
{
    (void)l; (void)response; (void)query; (void)policy; (void)context; (void)sessions; (void)count;
    assert(!s->initialized && resident() && p->brsf_features == classic.peer.hfp_features);
    s->initialized = 1;
    return 1;
}
int bt_sdp_server_pump(struct bt_sdp_server *s) { (void)s; UNUSED_CALL(); }
int bt_sdp_server_release_channel(struct bt_sdp_server *s, uint64_t channel) { (void)s; (void)channel; UNUSED_CALL(); }
int bt_security_import_bond(struct bt_security *s, const struct ss_classic_bond *bond) { (void)s; (void)bond; UNUSED_CALL(); }
int bt_security_init(struct bt_security *s, struct bt_acl *a, TaskHandle_t task, atomic_uint *recovery,
                     const struct bt_security_policy *policy, uint64_t timeout, struct bt_conn *connections,
                     struct bt_keys_link_key *keys, unsigned count)
{ (void)s; (void)a; (void)task; (void)recovery; (void)policy; (void)timeout; (void)connections; (void)keys; (void)count; UNUSED_CALL(); }
static unsigned unbinds, binds;
int bt_security_unbind(struct bt_security *s)
{
    assert(s == &classic.security && s->bound && s->configured && !attached && slot.state == BT_ACL_UNUSED);
    s->bound = 0;
    s->configured = !resident();
    ++unbinds;
    return 1;
}
int bt_security_bind(struct bt_security *s, const struct bt_security_policy *policy)
{
    assert(s == &classic.security && !s->bound && s->configured && policy->page_scan == (unsigned)resident() &&
           !memcmp(policy->peer, classic.peer.address, 6));
    s->bound = 1;
    s->configured = 0;
    ++binds;
    return 1;
}
int bt_security_stop(struct bt_security *s, uint64_t deadline) { (void)s; (void)deadline; UNUSED_CALL(); }
int bt_spp_begin(struct bt_rfcomm *q, struct bt_rfcomm_registry *r, const struct bt_sdp *s, uint16_t mtu,
                 struct bt_rfcomm_rx_slot *receive, unsigned receive_count, struct bt_rfcomm_buffer *transmit,
                 unsigned transmit_count, uint64_t deadline)
{ (void)q; (void)r; (void)s; (void)mtu; (void)receive; (void)receive_count; (void)transmit; (void)transmit_count; (void)deadline; UNUSED_CALL(); }
int os_classic_audio_begin(unsigned profile, uint64_t link, const uint8_t endpoint[4], uint64_t deadline)
{ (void)profile; (void)link; (void)endpoint; (void)deadline; UNUSED_CALL(); }
int os_classic_audio_endpoint_valid(unsigned profile, const uint8_t endpoint[4]) { return profile && !endpoint[0]; }
int os_classic_audio_close(uint64_t by) { (void)by; UNUSED_CALL(); }
int os_classic_audio_disconnected(void) { UNUSED_CALL(); }
int os_classic_audio_send(uint8_t *data, size_t bytes, uint64_t by) { (void)data; (void)bytes; (void)by; UNUSED_CALL(); }

uint64_t bt_sdp_server_deadline(const struct bt_sdp_server *s, uint64_t until) { (void)s; assert(!"unexpected call"); return until; }
uint64_t os_classic_audio_deadline(uint64_t until) { assert(!"unexpected call"); return until; }
uint64_t os_classic_hfp_progress(void) { return recoveries; }
uint64_t os_classic_audio_progress(void) { assert(!"unexpected call"); return 0; }

/* Step the owner until it waits (the radio task steps again while its
 * progress stamp changes); return the number of steps that progressed. */
static unsigned settle(void)
{
    unsigned steps = 0;
    for (;;) {
        const uint64_t before = os_classic_progress();
        const int r = advance();
        assert(r >= 0);
        if (before == os_classic_progress()) {
            assert(r != 1); /* A step that did something without a change of the stamp would be the last. */
            break;
        }
        assert(++steps < 16);
    }
    return steps;
}

static const struct ss_classic_event *take(enum ss_classic_event_type type)
{
    const struct ss_classic_event *event = ss_classic_event();
    assert(event && event->type == type);
    return event;
}

static void release(const struct ss_classic_event *event)
{
    assert(ss_classic_event_release(event) == 1);
}

/* A page that fails without a handle (Core 5.4 Vol 1 Part F 2.4, Page Timeout). */
static void page_fails(void)
{
    assert(classic.state == CONNECTING && slot.state == BT_ACL_CONNECTING);
    slot.state = BT_ACL_CLOSED;
    slot.status = 0x04;
    settle();
    assert(classic.state == WAITING && slot.state == BT_ACL_WAIT_REQUEST && attached == slot.generation);
}

/* A connection the peer accepted reaches ACTIVE, as the profiles would take it. */
static void opened(void)
{
    assert(classic.state == CONNECTING);
    slot.state = BT_ACL_CONNECTED;
    slot.handle_valid = 1;
    classic.state = OPENING;
    classic.connected = 1;
    classic.serial.phase = BT_RFCOMM_OPEN;
    settle();
    assert(classic.state == ACTIVE && !classic.attempt && !classic.outage);
}

/* The HFP worker's CONNECTED (restored 0) leaves the owner naming who
 * opened the connection. */
static void connected(unsigned origin)
{
    assert(ss_classic_event() == NULL && enqueue(SS_CLASSIC_CONNECTED, 0, 0, NULL, 0) == 1);
    const struct ss_classic_event *event = take(SS_CLASSIC_CONNECTED);
    assert(!event->status && event->restored == origin);
    release(event);
}

static void backoff(void)
{
    /* plugins/policy.c:65 with the last interval repeated (src/main.conf:335). */
    static const uint64_t seconds[] = {1, 2, 4, 8, 16, 32, 64, 64, 64};
    for (unsigned i = 0; i < sizeof(seconds) / sizeof(*seconds); ++i) {
        assert(classic.state == WAITING && classic.paging);
        assert(classic.retry_at == controller.transport.now + seconds[i] * 1000000u);
        assert(os_classic_deadline(UINT64_MAX) == classic.retry_at);
        const unsigned before = pages;
        controller.transport.now = classic.retry_at - 1;
        assert(settle() == 0 && pages == before && classic.state == WAITING);
        controller.transport.now = classic.retry_at;
        settle();
        assert(pages == before + 1 && classic.state == CONNECTING && !classic.incoming);
        assert(classic.operation_by == controller.transport.now + classic.attempt_us);
        page_fails();
        assert(ss_classic_event() == NULL); /* One event an outage. */
    }
}

int main(void)
{
    /* The explicit ends and refusals wait; link loss, failed pages and the
     * gateway's own timeouts page again. */
    static const uint32_t waits[] = {0x05, 0x06, 0x13, 0x15, 0x18, SS_CLASSIC_PROFILE_REFUSED, SS_CLASSIC_PROFILE_CLOSED};
    static const uint32_t pages_again[] = {0x04, 0x08, 0x16, 0x22, 0x3e, SS_CLASSIC_OPERATION_TIMEOUT};
    for (unsigned i = 0; i < sizeof(waits) / sizeof(*waits); ++i) assert(!pages_after(waits[i]));
    for (unsigned i = 0; i < sizeof(pages_again) / sizeof(*pages_again); ++i) assert(pages_after(pages_again[i]));

    classic.acl.hci = &controller;
    classic.acl.links = &slot;
    classic.acl.link_count = 1;
    classic.deadline = UINT64_C(1) << 40;
    controller.transport.now = 1000;
    atomic_store(&classic.ready, 1);

    /* Discovery reports matches (with UTF-8-safe name truncation to declared payload_bytes) and ends with DISCOVERY_DONE,
     * leaving the service free for repeated searches or a subsequent ss_classic_connect. */
    struct ss_classic_discovery disc = {.periods = 8, .filter = SS_CLASSIC_FILTER_UUID,
                                        .flags = SS_CLASSIC_DISCOVER_RESOLVE_NAMES};
    disc.uuid[0] = 7;
    for (unsigned i = 1; i <= 3; ++i) {
        inquiry_emit_device = (i == 3);
        assert(ss_classic_discover(&disc, 60000000) == 1);
        assert(ss_classic_discover(&disc, 60000000) == 0);
        assert(advance() == 1 && classic.state == INQUIRING && inquiries == i);
        assert(ss_classic_discover(&disc, 60000000) == 0);
        assert(inquiry_step(1, classic.deadline) == 1 && classic.state == INITIAL);
        if (i == 3) {
            const struct ss_classic_event *found = take(SS_CLASSIC_DISCOVERED);
            assert(!found->status && found->length == sizeof(struct ss_classic_discovered) + 47);
            struct ss_classic_discovered hdr = {0};
            memcpy(&hdr, found->data, sizeof(hdr));
            assert(hdr.address[0] == 2 && hdr.address[5] == 2 && hdr.rssi == -45 && hdr.name_length == 47);
            assert(found->data[sizeof(hdr)] == 'x' && found->data[sizeof(hdr) + 46] == 'x');
            release(found);
        }
        const struct ss_classic_event *done = take(SS_CLASSIC_DISCOVERY_DONE);
        const struct ss_classic_inquiry_trace *trace = (const void *)done->data;
        assert(!done->status && !done->restored);
        assert(done->length == sizeof(*trace) && trace->extended_reports == 5 && trace->reports_with_services == 2);
        release(done);
        controller.transport.now += 20000000;
    }
    inquiry_emit_device = 0;

    const struct ss_classic_peer policy = {.minimum_security = 2};
    const struct ss_classic_bond bond = {.address = {1}, .key = {1}};
    assert(ss_classic_connect_discovered(disc.uuid, disc.periods, &policy,
                                        SS_CLASSIC_HFP_AG, &bond, 1, 0, 60000000) == 1);
    assert(advance() == 1 && classic.state == INQUIRING);
    assert(inquiry_step(1, classic.deadline) == 1 && classic.state == INITIAL);
    const struct ss_classic_event *unmatched = take(SS_CLASSIC_DISCONNECTED);
    assert(unmatched->status == SS_CLASSIC_INQUIRY_UNMATCHED && !unmatched->restored);
    assert(unmatched->length == sizeof(struct ss_classic_inquiry_trace));
    release(unmatched);

    /* A full app queue can delay publication after the radio operation has ended. */
    for (unsigned i = 0; i < ss_bluetooth_classic.events; ++i)
        assert(enqueue(SS_CLASSIC_DISCOVERED, 0, 0, NULL, 0) == 1);
    assert(ss_classic_discover(&disc, 60000000) == 1);
    assert(advance() == 1 && classic.state == INQUIRING);
    assert(inquiry_step(1, classic.deadline) == 1 && classic.inquiry.state == BT_CLASSIC_INQUIRY_DONE);
    controller.transport.now = classic.operation_by + 1;
    assert(os_classic_deadline(UINT64_MAX) == UINT64_MAX);
    const unsigned full_wakes = radio_wakes;
    for (unsigned i = 0; i < ss_bluetooth_classic.events; ++i) release(take(SS_CLASSIC_DISCOVERED));
    assert(radio_wakes == full_wakes + 1);
    assert(inquiry_step(1, classic.deadline) == 1 && classic.state == INITIAL);
    const struct ss_classic_event *done = take(SS_CLASSIC_DISCOVERY_DONE);
    assert(!done->status);
    release(done);
    assert(radio_wakes == full_wakes + 1);

    classic.profile = SS_CLASSIC_HFP_AG;
    classic.peer = (struct ss_classic_peer){.address = {2, 0, 0, 0, 0, 1}, .minimum_security = 2,
                                            .hfp_features = SS_CLASSIC_HFP_VOICE_RECOGNITION};
    classic.attempt_us = 60000000;
    classic.operation_by = controller.transport.now + classic.attempt_us;
    classic.security.self = &classic.security;
    classic.security.configured = classic.security.bound = 1;
    classic.state = SECURE_SETUP;
    atomic_store(&classic.request, CONNECT_REQUEST);

    /* The first page fails: DISCONNECTED once, reconnecting, then the backoff. */
    settle();
    assert(pages == 1 && classic.state == CONNECTING);
    page_fails();
    const struct ss_classic_event *event = take(SS_CLASSIC_DISCONNECTED);
    assert(event->status == 0x04 && event->restored == SS_CLASSIC_RECONNECTING);
    release(event);
    assert(listens == 1 && listened_until == classic.deadline && recoveries == 1);
    backoff();

    /* Another device's request is being refused when the page is due: the gateway waits again and pages after that. */
    const unsigned before = pages;
    refusing = 1;
    controller.transport.now = classic.retry_at;
    settle();
    assert(pages == before && classic.state == WAITING && slot.state == BT_ACL_WAIT_REQUEST && attached == slot.generation);
    assert(classic.retry_at > controller.transport.now);
    refusing = 0;

    /* Expired SDP discovery closes the link instead of faulting the controller. */
    classic.state = DISCOVERING;
    classic.discovery = (struct bt_sdp){.phase = BT_SDP_RUNNING, .status = BT_SDP_EXPIRED};
    assert(open_profile() == 1 && classic.state == CLOSING);
    assert(classic.disconnect_status == SS_CLASSIC_OPERATION_TIMEOUT && !classic.failure);
    classic.discovery = (struct bt_sdp){0};
    classic.teardown_by = 0;
    classic.state = WAITING;

    /* A page that times out cancels on ACL and enters backoff without restarting the controller. */
    controller.transport.now = classic.retry_at;
    settle();
    assert(classic.state == CONNECTING && slot.state == BT_ACL_CONNECTING);
    controller.transport.now = classic.operation_by;
    const unsigned prior_cancels = cancels;
    settle();
    assert(classic.state == CLOSING && cancels == prior_cancels + 1 && slot.state == BT_ACL_CANCEL_QUEUED);
    slot.state = BT_ACL_CLOSED;
    slot.status = 0x02;
    settle();
    assert(classic.state == WAITING && classic.paging && !classic.failure);
    assert(classic.disconnect_status == SS_CLASSIC_OPERATION_TIMEOUT && ss_classic_event() == NULL);

    /* Paged back: connected, then the link is lost (0x08): DISCONNECTED once
     * and the backoff starts again from its first interval. */
    controller.transport.now = classic.retry_at;
    settle();
    opened();
    connected(0); /* The gateway paged. */

    /* The peer breaks L2CAP: CLOSING still closes open SCO audio through os_classic_hfp_end before ACL Disconnect. */
    const unsigned closed = ends;
    broken = 1;
    hold_end = 1;
    settle();
    assert(classic.state == CLOSING && ends > closed && disconnects == 0 && slot.state == BT_ACL_CONNECTED);
    hold_end = 0;
    settle();
    assert(disconnects == 1 && classic.state == DISCONNECTING && slot.state == BT_ACL_DISCONNECT_QUEUED);
    slot.state = BT_ACL_CLOSED;
    slot.reason = 0x16;
    settle();
    assert(ends > closed && classic.state == WAITING && classic.paging && !broken);
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(event->status == SS_CLASSIC_PROTOCOL_ERROR && event->restored == SS_CLASSIC_RECONNECTING);
    release(event);
    disconnects = 0;
    controller.transport.now = classic.retry_at;
    settle();
    opened();
    connected(0);
    slot.state = BT_ACL_CLOSED;
    slot.reason = 0x08;
    const unsigned ended = ends;
    settle();
    assert(ends > ended && classic.state == WAITING && classic.paging);
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(event->status == 0x08 && event->restored == SS_CLASSIC_RECONNECTING);
    release(event);
    assert(classic.retry_at == controller.transport.now + 1000000u);

    /* The peer connects itself before the next page: accepted. */
    slot.state = BT_ACL_ACCEPT_QUEUED;
    slot.request_serial = 9;
    settle();
    assert(classic.state != WAITING && classic.incoming && classic.retry_at);
    slot.state = BT_ACL_CONNECTED;
    slot.handle_valid = 1;
    const unsigned started = starts;
    secured = 0;
    settle();
    assert(starts == started && expects);   /* The peer secures the link it opened, */
    assert(psm(NULL, slot.generation, 1, 1) != -1);
    settle();
    assert(starts == started && psm(NULL, slot.generation, 3, 1) == -1);
    settle();
    assert(starts == started + 1);          /* and this side does once the peer asks for its channel without that. */
    secured = 1;
    settle();
    assert(listeners == 1 && classic.serial.phase == BT_RFCOMM_LISTENING && classic.state == OPENING);
    event = take(SS_CLASSIC_ENCRYPTED);
    assert(event->restored == 1); /* The session's key: no new pairing and no BONDED. */
    release(event);
    assert(ss_classic_event() == NULL);
    classic.connected = 1;
    classic.serial.phase = BT_RFCOMM_OPEN;
    settle();
    assert(classic.state == ACTIVE);
    connected(SS_CLASSIC_ACCEPTED);

    /* The Hands-Free unit releases the service level connection: the gateway
     * disconnects and only waits for the unit's own connection. */
    classic.serial.phase = BT_RFCOMM_CLOSING;
    settle();
    assert(disconnects == 1 && classic.state == DISCONNECTING);
    slot.state = BT_ACL_CLOSED;
    slot.reason = 0x16;
    settle();
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(event->status == SS_CLASSIC_PROFILE_CLOSED && event->restored == SS_CLASSIC_RECONNECTING);
    release(event);
    assert(classic.state == WAITING && !classic.paging && !classic.retry_at);
    const unsigned paged = pages;
    controller.transport.now += UINT64_C(3600000000);
    assert(settle() == 0 && pages == paged && os_classic_deadline(UINT64_MAX) == UINT64_MAX);

    /* The application's close between connections releases the headset: its key and page scan go first, then one
     * DISCONNECTED, and the service takes requests again. */
    assert(ss_classic_connect(&(struct ss_classic_peer){.address = {2, 0, 0, 0, 0, 2}, .minimum_security = 2},
                              SS_CLASSIC_HFP_AG, NULL, 0, 0, 60000000) == 0);
    assert(ss_classic_disconnect(1000000) == 1);
    settle();
    assert(classic.state == RELEASING && slot.state == BT_ACL_UNUSED && !attached && unbinds == 1 && !ss_classic_event());
    classic.security.configured = 1; /* The controller took Write Scan Enable. */
    settle();
    assert(classic.state == INITIAL && !classic.closing_by && os_classic_deadline(UINT64_MAX) == UINT64_MAX);
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(event->status == 0 && event->restored == 0);
    release(event);

    /* A close during a search ends the search alone (DISCOVERY_DONE with restored 1), then connect succeeds. */
    assert(ss_classic_discover(&disc, 60000000) == 1);
    assert(advance() == 1 && classic.state == INQUIRING);
    assert(ss_classic_disconnect(1000000) == 1);
    assert(inquiry_step(1, classic.deadline) == 1 && classic.state == INITIAL && !classic.closing_by && unbinds == 1);
    event = take(SS_CLASSIC_DISCOVERY_DONE);
    assert(!event->status && event->restored == 1);
    release(event);

    /* A close before the owner takes a discovery request also emits DISCOVERY_DONE. */
    assert(ss_classic_discover(&disc, 60000000) == 1);
    assert(ss_classic_disconnect(1000000) == 1);
    settle();
    event = take(SS_CLASSIC_DISCOVERY_DONE);
    assert(classic.state == INITIAL && !classic.closing_by && !event->status && event->restored == 1);
    release(event);

    /* Automatic selection binds the discovered headset to the existing security module. */
    inquiry_emit_device = 1;
    assert(ss_classic_connect_discovered(disc.uuid, disc.periods, &policy,
                                        SS_CLASSIC_HFP_AG, NULL, 0, 0, 60000000) == 1);
    assert(advance() == 1 && classic.state == INQUIRING);
    assert(inquiry_step(1, classic.deadline) == 1 && classic.state == SECURE_SETUP);
    assert(binds == 1 && !ss_classic_event());
    inquiry_emit_device = 0;
    const unsigned first_page = pages;
    classic.security.configured = 1;
    settle();
    assert(pages == first_page + 1 && slot.peer.address[5] == 2);
    opened();
    connected(0);

    /* A close while connected disconnects, without a report that the gateway is reconnecting. */
    assert(ss_classic_disconnect(1000000) == 1);
    settle();
    assert(disconnects == 2 && classic.state == DISCONNECTING);
    slot.state = BT_ACL_CLOSED;
    slot.reason = 0x16;
    settle();
    assert(classic.state == RELEASING && unbinds == 2 && !ss_classic_event());
    classic.security.configured = 1;
    settle();
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(classic.state == INITIAL && event->status == 0 && event->restored == 0);
    release(event);

    /* Nothing to close; then a close before the owner takes the request. */
    const struct ss_classic_peer other = {.address = {2, 0, 0, 0, 0, 2}, .minimum_security = 2};
    assert(ss_classic_disconnect(1000000) == 0 && !classic.closing_by);
    assert(ss_classic_connect(&other, SS_CLASSIC_HFP_AG, &bond, 1, 0, 60000000) == 1);
    assert(ss_classic_disconnect(1000000) == 1);
    settle();
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(classic.state == INITIAL && !classic.closing_by && event->status == 0 && event->restored == 0 && binds == 1);
    release(event);

    /* A close during a page waits for the page's end. A connection the old
     * headset asked for meanwhile is refused before the service is free. */
    assert(ss_classic_connect(&other, SS_CLASSIC_HFP_AG, NULL, 0, 0, 60000000) == 1);
    settle();
    classic.security.configured = 1;
    settle();
    assert(classic.state == CONNECTING && binds == 2);
    assert(ss_classic_disconnect(6000000) == 1);
    settle();
    assert(classic.state == CLOSING && slot.state == BT_ACL_CANCEL_QUEUED);
    slot.state = BT_ACL_CLOSED;
    slot.status = 0x04;
    settle();
    assert(classic.state == RELEASING && unbinds == 3);
    slot = (struct bt_acl_link){.generation = next_generation++, .state = BT_ACL_REJECTING, .incoming = 1};
    classic.security.configured = 1;
    settle();
    assert(classic.state == RELEASING && !ss_classic_event());
    slot = (struct bt_acl_link){0};
    settle();
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(classic.state == INITIAL && event->status == 0 && event->restored == 0);
    release(event);

    /* An in-flight close may find its inquiry retired before posting its flag.
     * The following inquiry must not inherit that close or its deadline. */
    assert(ss_classic_discover(&disc, 60000000) == 1);
    assert(advance() == 1 && classic.state == INQUIRING);
    retire_during_close = 1;
    assert(ss_classic_disconnect(1000000) == 0);
    event = take(SS_CLASSIC_DISCOVERY_DONE);
    assert(!event->status && !event->restored);
    release(event);
    assert(ss_classic_discover(&disc, 60000000) == 1);
    assert(!requested_close_by());
    assert(advance() == 1 && classic.state == INQUIRING);
    assert(inquiry_step(1, classic.deadline) == 1 && classic.state == INITIAL);
    event = take(SS_CLASSIC_DISCOVERY_DONE);
    assert(!event->status && !event->restored);
    release(event);

    /* Switch from the gateway to HID and then a serial peer. The last
     * admitted send must finish before the HID request can be retired. */
    const struct ss_classic_peer keyboard = {.address = {3}, .minimum_security = 3};
    assert(ss_classic_connect(&keyboard, SS_CLASSIC_HID, NULL, 0, 0, 60000000) == 1);
    settle();
    classic.security.configured = 1;
    settle();
    slot.state = BT_ACL_CONNECTED;
    classic.hid.state = BT_HID_HOST_CLOSED;
    classic.announced = classic.encrypted = classic.bonded = classic.connected = 1;
    classic.state = ACTIVE;
    os_classic_set_tx_mtu(8);
    assert(enter(&classic.accepting_io));
    settle();
    assert(classic.state == DISCONNECTING);
    slot.state = BT_ACL_CLOSED;
    settle();
    assert(attached && !ss_classic_event() && !ss_classic_tx_mtu());
    atomic_store(&classic.output_pending, 1);
    leave(NULL);
    settle();
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(!event->status && !event->restored && !classic.output_pending && !classic.announced &&
           !classic.encrypted && !classic.bonded && !classic.connected && !classic.hid.state);
    assert(ss_classic_connect(&other, SS_CLASSIC_SPP, NULL, 0, 0, 60000000) == 1);
    release(event);
    settle();
    classic.security.configured = 1;
    settle();
    assert(classic.state == CONNECTING && slot.peer.address[5] == 2);
    slot.state = BT_ACL_CLOSED;
    slot.status = 4;
    settle();
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(event->status == 4 && !event->restored && !attached && !classic.security.bound);
    release(event);

    /* The controller has yet to take this page. Cancel it locally. */
    assert(ss_classic_connect(&other, SS_CLASSIC_SPP, NULL, 0, 0, 60000000) == 1);
    settle();
    classic.security.configured = 1;
    settle();
    slot.state = BT_ACL_CONNECT_QUEUED;
    assert(ss_classic_disconnect(1000000) == 1);
    settle();
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(!event->status && slot.state == BT_ACL_UNUSED && !classic.acl.stopping);
    release(event);

    /* A worker drains a full ring through disconnect: only the first release
     * unblocks RELEASING, and the final DISCONNECTED wakes the worker alone. */
    assert(ss_classic_connect(&other, SS_CLASSIC_HFP_AG, NULL, 0, 0, 60000000) == 1);
    settle();
    classic.security.configured = 1;
    settle();
    opened();
    connected(0);
    for (unsigned i = 0; i < ss_bluetooth_classic.events; ++i)
        assert(enqueue(SS_CLASSIC_HFP_PCM, 0, 0, NULL, 0) == 1);
    assert(ss_classic_disconnect(1000000) == 1);
    settle();
    assert(classic.state == DISCONNECTING && slot.state == BT_ACL_DISCONNECT_QUEUED);
    slot.state = BT_ACL_CLOSED;
    slot.reason = 0x16;
    settle();
    assert(classic.state == RELEASING && !attached);
    classic.security.configured = 1;
    settle();
    assert(classic.state == RELEASING && atomic_load(&classic.queue_blocked) == 1);
    main_task = &main_tag;
    current_task = &worker_tag;
    const unsigned drain_radio = radio_wakes;
    for (unsigned i = 0; i < ss_bluetooth_classic.events; ++i) {
        release(take(SS_CLASSIC_HFP_PCM));
        assert(radio_wakes == drain_radio + 1);
    }
    assert(!atomic_load(&classic.queue_blocked));
    const unsigned before_main = main_wakes, before_worker = worker_wakes;
    assert(ss_classic_event_wait_until(controller.transport.now + 1000) == 1);
    assert(worker_wakes == before_worker + 1 && main_wakes == before_main);
    assert(!event_waiter && !critical);
    event = take(SS_CLASSIC_DISCONNECTED);
    assert(classic.state == INITIAL && !event->status && !event->restored);
    release(event);
    assert(radio_wakes == drain_radio + 1);
    main_task = current_task = NULL;

    /* The OS's stop ends the service between connections. */
    assert(ss_classic_connect(&other, SS_CLASSIC_HFP_AG, NULL, 0, 0, 60000000) == 1);
    settle();
    classic.security.configured = 1;
    settle();
    page_fails();
    release(take(SS_CLASSIC_DISCONNECTED));
    assert(ss_classic_disconnect(500000) == 1);
    const uint64_t stop_by = controller.transport.now + 1000000;
    assert(os_classic_stop(stop_by) == 1 && requested_close_by() == stop_by);
    settle();
    assert(classic.state == TERMINAL && slot.state == BT_ACL_UNUSED && !attached);
    assert(ss_classic_event() == NULL); /* The application is not told of the OS's own stop. */
    puts("Resident HFP gateway: one DISCONNECTED an outage, BlueZ backoff 1..64 s repeating 64 s, "
         "incoming acceptance between connections (CONNECTED names the opener), wait-only after explicit release, release for another headset, final close passed.");
    return 0;
}
