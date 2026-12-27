/* SPDX-License-Identifier: Apache-2.0 */
#include "bluetooth-classic.h"
#include "bluetooth-classic-audio.h"
#include "bluetooth-classic-hfp.h"
#include "bt_msbc.h"
#include "bt_hid_host.h"
#include "bt_classic_inquiry.h"
#include "bt_security.h"
#include "bt_spp.h"
#include "bt_sco.h"
#include "bt_sdp_server.h"
#include "application.h"
#include "sunstone_classic.h"
#include "sunstone_deadline.h"
#include "a733_range.h"

#include <stdatomic.h>
#include <string.h>

extern const struct ss_bluetooth_classic ss_bluetooth_classic __attribute__((weak));
const struct ss_bluetooth_classic *os_classic_declaration = &ss_bluetooth_classic;
static TaskHandle_t event_waiter;

/* RECOVERING and WAITING serve the resident HFP gateway between connections. */
enum state { INITIAL, INQUIRING, SECURE_SETUP, CONNECTING, DISCOVERING,
             OPENING, ACTIVE, CLOSING, DISCONNECTING, RECOVERING, WAITING, RELEASING, TERMINAL };
/* The request word identifies the operation, the close flag, and its generation. */
enum { NO_REQUEST, CONNECT_REQUEST, DISCOVER_REQUEST };
enum { OUTPUT_QUEUED = 1, HID_SUBMITTED, OUTPUT_FAILED };
#define REQUEST_KIND_MASK UINT64_C(3)
#define REQUEST_CLOSING UINT64_C(4)
#define REQUEST_GENERATION_STEP UINT64_C(8)
enum fault_site {
    INQUIRY_HCI = 1, INQUIRY_RECORD, INQUIRY_SEND, LOWER_STEP, LOWER_RELEASE,
    SECURITY_STEP, PROFILE_STEP, OWNER_STEP, SECURITY_STOP, ACL_STOP, HCI_STOP
};
_Static_assert(BT_ACL_FAULT_TRANSMIT < 16 && BT_H4_ERROR_LINE < 16 && A733_UART_ERROR_IRQ < 8,
               "Classic lower fault bit widths");
/* Core 5.4 Vol 3 Part A 6.2.1 and 6.2.2. Use the lower bounds of RTX and ERTX.
 * The application supplies its own limit for the complete operation. */
#define CLASSIC_RTX_US UINT64_C(1000000)
#define CLASSIC_ERTX_US UINT64_C(60000000)
/* Between a failed or lost connection and the next page of the configured
 * Hands-Free unit: BlueZ's reconnect intervals in seconds (plugins/policy.c:65
 * at revision 0845b8f6, pinned in sources bluetooth-hfp), indexed by attempt
 * (policy.c:731) with the last repeated once they run out (src/main.conf:335).
 * BlueZ stops after seven attempts (policy.c:62, 823); the resident gateway
 * pages for as long as the OS runs. */
static const uint8_t reconnect_seconds[] = {1, 2, 4, 8, 16, 32, 64};
/* The host's bound to answer a Connection Request; the controller's 5 s
 * accept timeout (bluetooth.c configure_synchronous) refuses it after. */
#define INCOMING_RESPONSE_US CLASSIC_RTX_US
/* Bound of a non-final teardown: RFCOMM closes within its 20 s close bound
 * and Disconnect within the default 20 s link supervision timeout (Core 5.4
 * Vol 4 Part E 7.3.42); a close still open after both is not a peer's delay. */
#define TEARDOWN_US UINT64_C(45000000)
#define AUDIO_PROFILES (SS_CLASSIC_A2DP_SOURCE | SS_CLASSIC_A2DP_SINK | SS_CLASSIC_AVRCP)
#define ALL_PROFILES (SS_CLASSIC_HID | SS_CLASSIC_SPP | AUDIO_PROFILES | SS_CLASSIC_HFP_AG)

static struct {
    /* Shared with the application, whose calls may run while the controller restarts, and the memory taken once. */
    _Atomic uint64_t head, tail;
    _Atomic unsigned queue_blocked; /* set while the owner waits for event queue space */
    _Atomic uint64_t closing_by; /* The owner's close deadline. */
    _Atomic uint64_t request, app_close_by;
    _Atomic size_t tx_mtu;
    _Atomic unsigned ready, accepting_io, output_pending, terminal;
    _Atomic unsigned callers;  /* calls that leave a request; a restart waits for them (os_classic_ended) */
    void *memory[OS_CLASSIC_MEMORY_COUNT];
    /* From here on: the state on one controller start (os_classic_ended clears it). */
    _Atomic unsigned fault;
    struct bt_acl acl;
    struct bt_l2cap l2cap;
    struct bt_security security;
    struct bt_rfcomm_registry registry;
    struct bt_sdp discovery;
    struct bt_rfcomm serial;
    struct bt_rfcomm_rx_slot *spp_receive;
    struct bt_rfcomm_buffer *spp_transmit;
    struct bt_l2cap_pdu *l2cap_tx;
    unsigned spp_transmit_count, l2cap_tx_count;
    struct bt_hid_host hid;
    struct bt_classic_inquiry inquiry;
    /* The gateway's SDP record for the Hands-Free unit's own connection. */
    struct bt_sdp_server server;
    struct bt_sdp_server_session *server_sessions;
    struct bt_conn *connections;
    struct bt_keys_link_key *keys;

    struct ss_classic_peer peer;
    unsigned profile, restore_only, discovering;
    size_t bonds, output_bytes;
    uint64_t deadline, operation_by, link, output_by, progress;
    /* The resident gateway: the application's per-attempt time, the bound of
     * a non-final teardown, the next page, the attempt count since the last
     * connection, whether this connection came from the peer, whether the
     * application has been told of this outage, and whether the gateway pages
     * (after link loss or failure) or only waits for the peer (after it
     * ended the connection; HFP 1.9 section 4.2.2). */
    uint64_t attempt_us, teardown_by, retry_at;
    unsigned attempt, incoming, outage, paging, detached;
    uint32_t failure, failure_site, disconnect_status;
    enum state state;
    unsigned auth_started, unsecured, encrypted, bonded, connected, announced, closing, stopped;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    struct ss_classic_spp_measurement spp_measurement;
    struct ss_classic_tx_diag tx_diag;
    unsigned tx_diag_done;
    _Atomic unsigned spp_measurement_ready;
#endif
} classic;

/* The application fills this record before publishing CONNECT_REQUEST or
 * DISCOVER_REQUEST. The radio task copies it before using its own protocol state. */
static struct {
    struct ss_classic_peer peer;
    struct bt_classic_inquiry_config discovery;
    unsigned profile, restore_only;
    size_t bonds;
    uint64_t deadline, timeout;
} request;

int os_classic_selected(void)
{
    return os_classic_declaration && os_classic_declaration->profiles;
}

int os_classic_hfp_selected(void)
{
    return os_classic_selected() && (os_classic_declaration->profiles & SS_CLASSIC_HFP_AG);
}

unsigned os_classic_receive_bytes(void)
{
    return SS_CLASSIC_L2CAP_MTU_MAX + 4; /* L2CAP Basic header for the largest SPP PDU. */
}

void os_classic_event_mask(uint8_t mask[8])
{
    /* BR/EDR configuration events plus Inquiry Complete, Inquiry Result,
     * Remote Name Request Complete, Inquiry Result with RSSI and Extended
     * Inquiry Result. Command Complete, Command Status and ACL credits are unmaskable. */
    const uint8_t classic_mask[8] = {0xff, 0x84, 0xe1, 0, 0x02, 0xd8, 0x2f, 0x04};
    memcpy(mask, classic_mask, sizeof(classic_mask));
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    /* Unmask Role Change (0x12), Mode Change (0x14), Max Slots Change (0x1b),
     * Connection Packet Type Changed (0x1d) and Read Remote Extended Features
     * Complete (0x23) for measurement-build link diagnostics. */
    mask[2] |= 0x0au;
    mask[3] |= 0x14u;
    mask[4] |= 0x04u;
#endif
}

static uint64_t earlier(uint64_t first, uint64_t second)
{
    return first < second ? first : second;
}

static uint64_t limit(uint64_t now, uint64_t timeout)
{
    return earlier(a733_deadline_after_saturating(now, timeout), classic.deadline);
}

/* The HFP gateway serves for as long as the OS runs: a connection that ends is
 * followed by the next one instead of ending the service. */
static int resident(void)
{
    return classic.profile == SS_CLASSIC_HFP_AG;
}

/* The OS's stop (os_classic_stop) ends the service. */
static int final_close(void)
{
    return classic.closing != 0;
}

static unsigned request_kind(uint64_t req)
{
    return req & REQUEST_KIND_MASK;
}

static uint64_t requested_close_by(void)
{
    const uint64_t owner = atomic_load_explicit(&classic.closing_by, memory_order_acquire);
    if (final_close()) return owner;
    const uint64_t req = atomic_load_explicit(&classic.request, memory_order_acquire);
    if (!(req & REQUEST_CLOSING)) return owner;
    const uint64_t app = atomic_load_explicit(&classic.app_close_by, memory_order_relaxed);
    return owner ? earlier(owner, app) : app;
}

/* The application's close releases the peer so the application can connect
 * another one. During OS shutdown only the owner can end the service. */
static int released(void)
{
    return !classic.closing && requested_close_by() != 0;
}

static uint64_t close_by(void)
{
    const uint64_t close = requested_close_by();
    if (!close) return classic.teardown_by;
    return classic.teardown_by ? earlier(close, classic.teardown_by) : close;
}

static void retire_request(void)
{
    /* The close flag belongs to this generation. Change both in one store so
     * a disconnect racing retirement cannot set the next request's flag. */
    const uint64_t req = atomic_load_explicit(&classic.request, memory_order_relaxed);
    const uint64_t generation = req & ~(REQUEST_GENERATION_STEP - 1);
    atomic_store_explicit(&classic.request, generation + REQUEST_GENERATION_STEP, memory_order_release);
}

static struct bt_acl_link *link(void)
{
    if (!classic.link) return NULL;
    for (unsigned i = 0; i < classic.acl.link_count; ++i)
        if (classic.acl.links[i].generation == classic.link)
            return &classic.acl.links[i];
    return NULL;
}

static int authorized(void *context, uint64_t acl, uint16_t psm_id, unsigned incoming)
{
    uint64_t generation;
    unsigned sc;
    (void)context;
    (void)psm_id;
    (void)incoming;
    if (acl != classic.link) return 0;
    return bt_security_authorized(&classic.security, acl, &generation, &sc) == 1 ? 1 : -1;
}

static int link_ended(void);

/* SDP needs no link security (Core 5.4 Vol 3 Part C 5.2.2.8, security level
 * 0; Linux opens SDP at BT_SECURITY_SDP, net/bluetooth/hci_conn.c:2385 in
 * sources bluetooth-audio): the Hands-Free unit reads the gateway's record
 * before it secures the link for RFCOMM. Only the configured peer's link. */
static int sdp_policy(void *context, uint64_t acl, uint16_t psm_id, unsigned incoming)
{
    (void)context;
    return acl == classic.link && psm_id == 1 && incoming && resident() && !link_ended() &&
        classic.state < CLOSING ? 1 : -1;
}

static int psm(void *context, uint64_t acl, uint16_t psm_id, unsigned incoming)
{
    if (resident() && incoming && psm_id == 1)
        return classic.server.initialized ? bt_sdp_server_admit(&classic.server, acl, psm_id, incoming) : 0;
    int r = authorized(context, acl, psm_id, incoming);
    if (r < 0 && resident() && incoming && psm_id == 3) classic.unsecured = 1;
    if (r != 1) return r;
    if (resident() && incoming) return psm_id == 3 && classic.incoming && classic.state < CLOSING;
    if (classic.profile & AUDIO_PROFILES)
        return os_classic_audio_admit(acl, psm_id, incoming);
    if (incoming)
        return classic.profile == SS_CLASSIC_HID && classic.peer.accept_hid_channels &&
            classic.state < CLOSING &&
            (!classic.restore_only || classic.encrypted) &&
            bt_hid_host_admit(&classic.hid, acl, psm_id);
    if (psm_id == 1) return 1;
    if (classic.profile == SS_CLASSIC_HID)
        return !classic.peer.accept_hid_channels &&
            (psm_id == BT_HID_CONTROL_PSM || psm_id == BT_HID_INTERRUPT_PSM);
    return (classic.profile == SS_CLASSIC_SPP || classic.profile == SS_CLASSIC_HFP_AG) && psm_id == 3;
}

static int service(void *context, uint64_t acl, uint16_t uuid, uint8_t server)
{
    if (resident() && classic.incoming) {
        /* The gateway's own server channel. Until the link is secured the
         * listener waits (0) and admits nothing. */
        if (uuid != BT_HFP_AG_SERVICE || server != OS_CLASSIC_HFP_CHANNEL || acl != classic.link) return -1;
        return authorized(context, acl, 3, 1) == 1 ? 1 : 0;
    }
    const uint16_t expected = classic.profile == SS_CLASSIC_HFP_AG ?
        BT_HFP_HANDS_FREE_SERVICE : BT_SPP_SERVICE;
    if (uuid != expected || !server || server > 30) return 0;
    return psm(context, acl, 3, 0);
}

void os_classic_set_tx_mtu(size_t mtu)
{
    atomic_store_explicit(&classic.tx_mtu, mtu, memory_order_release);
    atomic_store_explicit(&classic.accepting_io, mtu != 0, memory_order_release);
}

/* Only this owner enqueues. Check space before retiring the request,
 * then publish its final event so the woken task can immediately reconnect.
 * When full, arm queue_blocked and recheck tail before returning 0 so a
 * concurrent release either wakes the owner or becomes visible here. */
static int event_space(void)
{
    const uint64_t head = atomic_load_explicit(&classic.head, memory_order_relaxed);
    const uint64_t capacity = os_classic_declaration->events;
    if (head - atomic_load_explicit(&classic.tail, memory_order_acquire) < capacity)
        return 1;
    atomic_store_explicit(&classic.queue_blocked, 1, memory_order_seq_cst);
    if (head - atomic_load_explicit(&classic.tail, memory_order_seq_cst) < capacity) {
        atomic_store_explicit(&classic.queue_blocked, 0, memory_order_relaxed);
        return 1;
    }
    return 0;
}

static int enqueue(enum ss_classic_event_type type, unsigned status, unsigned restored,
                   const void *data, size_t bytes)
{
    if (classic.closing) return 1;
    const struct ss_bluetooth_classic *d = os_classic_declaration;
    if (bytes > d->payload_bytes) return -1;
    /* The gateway's CONNECTED (published by its HFP worker) names who opened
     * the connection. */
    if (type == SS_CLASSIC_CONNECTED && resident()) restored = classic.incoming ? SS_CLASSIC_ACCEPTED : 0;
    if (!event_space()) return 0;
    const uint64_t head = atomic_load_explicit(&classic.head, memory_order_relaxed);
    const unsigned slot = head % d->events;
    uint8_t *payload = d->payload_storage + (size_t)slot * d->payload_bytes;
    if (bytes) memcpy(payload, data, bytes);
    d->event_storage[slot] = (struct ss_classic_event){type, status, restored, bytes,
                                                     bytes ? payload : NULL};
    if (type == SS_CLASSIC_CONNECTED) {
        size_t tx_mtu = classic.profile == SS_CLASSIC_HID ? classic.hid.output_mtu :
            classic.profile == SS_CLASSIC_SPP ? classic.serial.mtu :
            classic.profile == SS_CLASSIC_AVRCP ? 2u :
            classic.profile == SS_CLASSIC_HFP_AG && (classic.peer.hfp_features & SS_CLASSIC_HFP_VOICE_RECOGNITION) ? 1u : 0u;
        if (tx_mtu > d->payload_bytes) tx_mtu = d->payload_bytes;
        os_classic_set_tx_mtu(tx_mtu);
    } else if (type == SS_CLASSIC_AUDIO_CONFIG && classic.profile == SS_CLASSIC_A2DP_SOURCE) {
        os_classic_set_tx_mtu(status);
    } else if (type == SS_CLASSIC_DISCONNECTED) {
        os_classic_set_tx_mtu(0);
    }
    atomic_store_explicit(&classic.head, head + 1, memory_order_release);
    /* Keep the handle protected through notification so the waiter cannot
     * return and retire its task while the owner still holds the handle.
     * When a worker is the exclusive registered waiter, skip the duplicate main wake. */
    taskENTER_CRITICAL();
    const int worker = event_waiter && event_waiter != os_application_main_task();
    if (worker) os_application_wake_task(event_waiter);
    taskEXIT_CRITICAL();
    if (!worker) os_application_wake_main();
    return 1;
}

static int hid_event(void *context, enum bt_hid_host_event event, const uint8_t *data,
                     size_t bytes)
{
    (void)context;
    if (event == BT_HID_HOST_DISCONNECTED) return 1; /* ACL owner publishes the final event. */
    enum ss_classic_event_type type = event == BT_HID_HOST_CONNECTED ? SS_CLASSIC_CONNECTED :
        event == BT_HID_HOST_REPORT ? SS_CLASSIC_HID_REPORT : SS_CLASSIC_HID_UNPLUG;
    return enqueue(type, 0, 0, data, bytes);
}

void *os_classic_memory(enum os_classic_memory slot, size_t bytes)
{
    if (classic.memory[slot]) return memset(classic.memory[slot], 0, bytes);
    return classic.memory[slot] = os_owner_memory(bytes, 0, 0);
}

/* End the pending request when the controller goes away. Return 1 when the
 * owner can initialize again, or 0 while callers or a full event queue block reset. */
int os_classic_ended(void)
{
    atomic_store_explicit(&classic.ready, 0, memory_order_seq_cst);
    atomic_store_explicit(&classic.accepting_io, 0, memory_order_seq_cst);
    /* A call that found the host ready still writes its request; its end wakes the owner (leave). */
    if (atomic_load_explicit(&classic.callers, memory_order_seq_cst)) return 0;
    classic.closing = 0;
    const unsigned req = request_kind(atomic_load_explicit(&classic.request, memory_order_acquire));
    if (req != NO_REQUEST) {
        const enum ss_classic_event_type end =
            req == DISCOVER_REQUEST ? SS_CLASSIC_DISCOVERY_DONE : SS_CLASSIC_DISCONNECTED;
        if (enqueue(end, SS_CLASSIC_CONTROLLER_RESTARTED, 0, NULL, 0) != 1) return 0;
    }
    bt_security_abandon(&classic.security);
    os_classic_hfp_ended();
    os_classic_audio_ended();
    memset((char *)&classic + offsetof(__typeof__(classic), fault), 0, sizeof(classic) - offsetof(__typeof__(classic), fault));
    memset(&request, 0, sizeof(request));
    memset(os_classic_declaration->bond_storage, 0,
           os_classic_declaration->pairings * sizeof(*os_classic_declaration->bond_storage));
    atomic_store_explicit(&classic.queue_blocked, 0, memory_order_release);
    atomic_store_explicit(&classic.output_pending, 0, memory_order_release);
    atomic_store_explicit(&classic.closing_by, 0, memory_order_release);
    retire_request();
    return 1;
}

int os_classic_init(struct bt_hci *hci, uint64_t deadline)
{
    const struct ss_bluetooth_classic *d = os_classic_declaration;
    if (!os_classic_selected() || classic.acl.hci || !d->links ||
        d->links > BT_CLASSIC_HANDLES || d->channels > BT_L2CAP_DYNAMIC_CIDS ||
        !d->events || d->payload_bytes < sizeof(struct ss_classic_bond) ||
        !d->event_storage || !d->payload_storage || !d->output_storage ||
        !d->pairings || !d->bond_storage || (d->profiles & ~ALL_PROFILES))
        return -1;

    /* HID has control and interrupt channels. Audio reserves an SDP server
     * channel beside AVRCP or AVDTP. AVDTP uses signaling and media channels.
     * The HFP gateway serves its SDP record beside the RFCOMM channel. */
    unsigned channels_required = d->profiles & (SS_CLASSIC_HID | SS_CLASSIC_AVRCP | SS_CLASSIC_HFP_AG) ? 2 : 1;
    if (d->profiles & (SS_CLASSIC_A2DP_SOURCE | SS_CLASSIC_A2DP_SINK))
        channels_required = 3 + ((d->profiles & SS_CLASSIC_AVRCP) != 0);
    if (d->channels < channels_required) return -1;
    if (os_classic_hfp_selected() && (!d->synchronous_links ||
        d->synchronous_links > BT_CLASSIC_HANDLES - d->links ||
        d->payload_bytes < hci->identity.buffer_size[2] || !hci->synchronous_ready))
        return -1;

    struct bt_acl_link *links = os_classic_memory(OS_CLASSIC_LINKS, (size_t)d->links * sizeof(*links));
    struct bt_l2cap_link *l2links = os_classic_memory(OS_CLASSIC_L2CAP_LINKS, (size_t)d->links * sizeof(*l2links));
    struct bt_l2cap_channel *channels = os_classic_memory(OS_CLASSIC_CHANNELS, (size_t)d->channels * sizeof(*channels));
    struct bt_rfcomm **sessions = os_classic_memory(OS_CLASSIC_SESSIONS, (size_t)d->links * sizeof(*sessions));
    classic.connections = os_classic_memory(OS_CLASSIC_CONNECTIONS, (size_t)d->links * sizeof(*classic.connections));
    classic.keys = d->pairings ? os_classic_memory(OS_CLASSIC_KEYS, (size_t)d->pairings * sizeof(*classic.keys)) : NULL;
    if (!links || !l2links || !channels || !sessions || !classic.connections ||
        (d->pairings && !classic.keys))
        return -1;
    if (bt_acl_init(&classic.acl, hci, links, d->links) != 1)
        return -1;
    if (d->profiles & SS_CLASSIC_SPP) {
        classic.spp_receive = os_classic_memory(OS_CLASSIC_SPP_RECEIVE, (uint64_t)d->events * sizeof(*classic.spp_receive));
        if (!classic.spp_receive) return -1;
        unsigned tx_slots = d->transmit_slots ? d->transmit_slots : d->events;
        if (tx_slots > classic.acl.capacity) tx_slots = classic.acl.capacity;
        if (tx_slots > BT_ACL_TX_SLOTS) tx_slots = BT_ACL_TX_SLOTS;
        classic.spp_transmit_count = tx_slots;
        classic.spp_transmit = os_classic_memory(OS_CLASSIC_SPP_TRANSMIT, (uint64_t)tx_slots * sizeof(*classic.spp_transmit));
        if (!classic.spp_transmit) return -1;
        const unsigned l2cap_tx_slots = tx_slots + BT_RFCOMM_CONTROL;
        if (l2cap_tx_slots > BT_L2CAP_PDUS) {
            classic.l2cap_tx = os_classic_memory(OS_CLASSIC_L2CAP_TRANSMIT, (uint64_t)l2cap_tx_slots * sizeof(*classic.l2cap_tx));
            if (!classic.l2cap_tx) return -1;
            classic.l2cap_tx_count = l2cap_tx_slots;
        }
    }
    uint32_t mtu = SS_CLASSIC_L2CAP_MTU;
    if ((d->profiles & SS_CLASSIC_A2DP_SINK) && d->payload_bytes < SS_CLASSIC_L2CAP_MTU - SS_CLASSIC_AUDIO_HEADER)
        mtu = d->payload_bytes + SS_CLASSIC_AUDIO_HEADER;
    if (((d->profiles & AUDIO_PROFILES) &&
         os_classic_audio_init(&classic.l2cap, enqueue,
                               authorized, NULL) != 1) ||
        bt_rfcomm_registry_init(&classic.registry, &classic.l2cap, psm,
                                service, NULL,
                                sessions, d->links) != 1 ||
        bt_l2cap_init_with_tx(&classic.l2cap, &classic.acl, (uint16_t)mtu, CLASSIC_RTX_US, CLASSIC_ERTX_US,
                              bt_rfcomm_admit, &classic.registry, l2links, channels, d->channels,
                              classic.l2cap_tx, classic.l2cap_tx_count) != 1)
        return -1;
    if (os_classic_hfp_selected() && os_classic_hfp_init(&classic.acl, &classic.security, enqueue) != 1)
        return -1;
    if (os_classic_hfp_selected() &&
        !(classic.server_sessions = os_classic_memory(OS_CLASSIC_SERVER, (size_t)d->links * sizeof(*classic.server_sessions))))
        return -1;
    classic.deadline = deadline;
    return 1;
}

/* The watchdog keeps this word after losing DRAM. It holds only
 * the failing step, protocol state, HCI status and HCI opcode. */
static int failed(enum fault_site site)
{
    if (!classic.failure) {
        const struct bt_hci *hci = classic.acl.hci;
        /* The search has no L2CAP step to say what stopped the controller link: whether a command was outstanding,
         * whether the authority check refused, and the transport's reason. Elsewhere the last command's status. */
        const unsigned detail = site == INQUIRY_HCI ? (unsigned)hci->command << 5 | (hci->authority_fault & 1u) << 4 |
                                                          hci->transport.fault_reason
                                                    : hci->last_status & 0xffu;
        classic.failure = (uint32_t)site << 28 | (uint32_t)classic.state << 24 | detail << 16 | hci->opcode;
    }
    return -1;
}

/* A failed ACL dispatch retains its serial. HCI also records the serial
 * of a malformed event that failed before dispatch. Capture only a typed
 * status or length, or the link key type from a complete notification. */
static int failed_event(enum fault_site site, uint64_t serial)
{
    if (classic.failure) return -1;
    struct bt_hci *hci = classic.acl.hci;
    const struct bt_h4_record *fault_record = NULL;
    for (unsigned i = 0; serial && i < hci->transport.count; ++i) {
        const struct bt_h4_record *r = &hci->transport.records[i];
        if (r->serial != serial) continue;
        fault_record = r;
        if (r->type != 4 || r->length < 2) break;
        const uint8_t *p = r->storage.bytes;
        unsigned detail = p[1], marker = 0x800;
        const unsigned status_offset = p[0] == 0x0e ? 5 :
            (p[0] == 0x01 || p[0] == 0x03 || p[0] == 0x05 || p[0] == 0x06 ||
             p[0] == 0x08 || p[0] == 0x0f || p[0] == 0x30 || p[0] == 0x36) ? 2 : 0;
        if (status_offset && r->length > status_offset && p[status_offset]) {
            detail = p[status_offset];
            marker |= 0x400;
        } else if (p[0] == 0x18 && r->length == 25 && p[1] == 23) {
            detail = p[24];
            marker |= 0x200;
        }
        classic.failure = (uint32_t)hci->opcode << 16 | (unsigned)p[0] << 8 | detail;
        classic.failure_site = marker | (unsigned)site << 4 | (unsigned)classic.state;
        return -1;
    }
    if (site == LOWER_STEP && classic.l2cap.fault_stage == BT_L2CAP_FAULT_ACL && classic.acl.fault_stage) {
        const struct bt_h4 *h4 = &hci->transport;
        const struct a733_uart *uart = h4->binding.uart;
        if (!fault_record && h4->assembling < h4->count)
            fault_record = &h4->records[h4->assembling];
        unsigned type = 0, length = 0;
        if (fault_record && fault_record->type >= 2 && fault_record->type <= 5) {
            type = fault_record->type;
            length = fault_record->length > 0x7fff ? 0x7fff : (unsigned)fault_record->length;
        }
        /* A synchronous owner's fault has no record: the length field
         * carries the SCO error, link phase, ACL state and late bit instead,
         * and the type field the IDENTITY check. */
        if (!type && (classic.acl.fault_stage == BT_ACL_FAULT_SYNC_BEFORE_HCI ||
                      classic.acl.fault_stage == BT_ACL_FAULT_SYNC_AFTER_HCI) && os_classic_hfp_selected()) {
            const unsigned sco = os_classic_hfp_sco_fault();
            length = sco & 0x7fffu;
            type = sco >> 16 & 7u;
        }
        /* An unanswered command faults the transport's step with no record: the length field carries its opcode. */
        if (!type && classic.acl.fault_stage == BT_ACL_FAULT_HCI_STEP && hci->command != BT_HCI_IDLE)
            length = hci->opcode & 0x7fffu;
        const unsigned uart_errors = uart ? uart->errors : 0;
        const unsigned line_errors = ((uart_errors & 0x1e) >> 1) | ((uart_errors & 0x80) >> 3);
        /* There are no packet bytes in this word. The record type was accepted
         * by H4 before assembly and length is the retained byte count. */
        classic.failure = UINT32_C(0x80000000) | length << 16 | type << 13 | line_errors << 8 |
            hci->authority_fault << 7 | (uart ? (unsigned)uart->fault_reason << 4 : 0) | h4->fault_reason;
        classic.failure_site = 0x200 | (unsigned)classic.acl.fault_stage << 4 | (unsigned)classic.state;
        return -1;
    }
    if (site == LOWER_STEP && classic.l2cap.fault_stage) {
        /* Distinguish an L2CAP step failure from the typed HCI event above.
         * Three bytes hold the lower error, processing stage and safe header. */
        classic.failure = (uint32_t)classic.l2cap.error << 16 |
            (uint32_t)classic.l2cap.fault_stage << 8 | classic.l2cap.fault_header;
        classic.failure_site = 0x100 | (unsigned)site << 4 | (unsigned)classic.state;
        return -1;
    }
    return failed(site);
}

int os_classic_share(const struct bt_acl_le_ops *host, unsigned links)
{
    return bt_acl_le_register(&classic.acl, host, NULL, links);
}

void os_classic_encryption_counts(uint16_t *changes, uint16_t *refreshes)
{
    *changes = classic.security.encryption_changes;
    *refreshes = classic.security.encryption_refreshes;
}

uint32_t os_classic_fault_detail(void)
{
    return classic.failure;
}

unsigned os_classic_stage(void) { return (unsigned)classic.state; }

uint32_t os_classic_fault_site(void)
{
    return classic.failure_site;
}

/* The resident gateway takes the configured Hands-Free unit's own connection
 * (HFP 1.9 section 4.2.2) besides paging it: incoming ACL is enabled before
 * any attempt, and its SDP record names the gateway's RFCOMM channel
 * (section 6.3) with the features its +BRSF answer gives. */
static int begin_incoming(void)
{
    const unsigned brsf = os_classic_hfp_brsf(classic.peer.hfp_features);
    const struct bt_sdp_ag_profile ag = {.handle = 0x10000u, .version = 0x0109u,
        .rfcomm_channel = OS_CLASSIC_HFP_CHANNEL, .brsf_features = brsf,
        .supported_features = (uint16_t)((brsf & 31u) | ((brsf >> 4) & 32u))};
    return bt_sdp_server_init(&classic.server, &classic.l2cap, &ag, CLASSIC_RTX_US, 2 * CLASSIC_RTX_US,
                              sdp_policy, NULL,
                              classic.server_sessions, os_classic_declaration->links);
}

static int begin_security(void)
{
    const struct ss_bluetooth_classic *d = os_classic_declaration;
    /* ACL admission is configured before the first page, even when the
     * application selects the gateway later. Its SDP features belong to this request. */
    const int again = classic.security.self != NULL;
    if (!again && os_classic_hfp_selected() && bt_acl_incoming(&classic.acl, INCOMING_RESPONSE_US) != 1) return -1;
    if (resident() && begin_incoming() != 1) return -1;
    /* The resident gateway's page scan starts after the security module's
     * Secure Connections setup, which the controller refuses while it scans. */
    struct bt_security_policy policy = {.deadline = classic.deadline, .report_refusal = 1, .page_scan = resident(),
        .allow_just_works = classic.peer.allow_just_works, .minimum_level = classic.peer.minimum_security};
    memcpy(policy.peer, classic.peer.address, sizeof(policy.peer));
    memcpy(policy.pin, classic.peer.pin, sizeof(policy.pin));
    const int started = again ? bt_security_bind(&classic.security, &policy) : bt_security_init(&classic.security, &classic.acl,
        xTaskGetCurrentTaskHandle(), &classic.fault, &policy, classic.acl.hci->command_timeout_us,
        classic.connections, classic.keys, d->pairings);
    memset(&policy, 0, sizeof(policy));
    memset(classic.peer.pin, 0, sizeof(classic.peer.pin));
    int imported = started == 1;
    for (size_t i = 0; imported && i < classic.bonds; ++i)
        imported = bt_security_import_bond(&classic.security, &d->bond_storage[i]) == 1;
    if (classic.bonds)
        memset(d->bond_storage, 0, classic.bonds * sizeof(*d->bond_storage));
    if (!imported) return -1;
    classic.state = SECURE_SETUP;
    return 1;
}

static void close_connecting(uint64_t now, uint32_t status)
{
    classic.disconnect_status = status;
    classic.state = CLOSING;
    if (resident()) {
        /* This connection ends; the gateway serves on. */
        if (!classic.teardown_by) classic.teardown_by = limit(now, TEARDOWN_US);
        return;
    }
    const uint64_t by = limit(now, CLASSIC_RTX_US);
    if (!requested_close_by())
        atomic_store_explicit(&classic.closing_by, by, memory_order_release);
}

/* A step failed on this connection: the link ends and the controller stays, unless the layers every link shares failed
 * (-1). */
static int link_fault(uint32_t status)
{
    if (classic.acl.state == BT_ACL_FAULT || classic.l2cap.state == BT_L2CAP_FAULT) return -1;
    if (classic.state < CLOSING) {
        close_connecting(classic.acl.hci->transport.now, status);
        return 1;
    }
    return 0;
}

static int secure_link(void)
{
    const struct bt_acl_link *connected = link();
    if (!connected) return -1;
    if (connected->state == BT_ACL_CLOSED && !connected->handle_valid) {
        /* A failed page completed without giving the host a handle. Return
         * the controller's refusal without retaining the HCI transport. */
        classic.disconnect_status = connected->status ? connected->status : 0x02;
        classic.state = DISCONNECTING;
        return 1;
    }
    const int refusal = bt_security_refusal(&classic.security, classic.link);
    if (refusal < 0) return -1;
    if (refusal) {
        classic.disconnect_status = (uint32_t)refusal;
        if (connected->state == BT_ACL_CLOSED) {
            classic.state = DISCONNECTING;
        } else {
            close_connecting(classic.acl.hci->transport.now, classic.disconnect_status);
        }
        return 1;
    }
    if (connected->state == BT_ACL_CLOSED) {
        classic.disconnect_status = connected->reason;
        classic.state = DISCONNECTING;
        return 1;
    }
    if (connected->state != BT_ACL_CONNECTED) return 0;
    if (resident() && classic.incoming && classic.serial.phase == BT_RFCOMM_OFF) {
        /* Bound now: the Hands-Free unit asks for the channel as soon as its
         * own security completes. */
        const int r = os_classic_hfp_listen(&classic.serial, &classic.registry, classic.link,
                                            classic.peer.hfp_features, classic.operation_by);
        if (r != 1) return r;
    }
    if (!classic.auth_started) {
        /* The Hands-Free unit secures the link it opened, unless it asks for its channel without doing so. */
        const int peer = resident() && classic.incoming && !classic.unsecured;
        const int r = peer ? bt_security_expect(&classic.security, classic.link) :
            bt_security_start(&classic.security, classic.link);
        if (r != 1) return r;
        classic.auth_started = !peer;
    }

    struct ss_classic_bond bond = {0};
    unsigned restored = 0;
    int r = bt_security_bond(&classic.security, classic.link, &bond, &restored);
    if (r != 1) return r;
    if (classic.restore_only && !restored) {
        memset(&bond, 0, sizeof(bond));
        return link_fault(0x05); /* Authentication Failure */
    }
    if (!classic.encrypted) {
        r = enqueue(SS_CLASSIC_ENCRYPTED, 0, restored, NULL, 0);
        if (r != 1) {
            memset(&bond, 0, sizeof(bond));
            return r;
        }
        classic.encrypted = 1;
    }
    if (!restored && !classic.bonded) {
        r = enqueue(SS_CLASSIC_BONDED, 0, 0, &bond, sizeof(bond));
        if (r == 1) classic.bonded = 1;
    }
    memset(&bond, 0, sizeof(bond));
    if (r != 1) return r;
    if (classic.profile & AUDIO_PROFILES) {
        r = os_classic_audio_begin(classic.profile, classic.link, classic.peer.source_sbc_endpoint,
                                   classic.operation_by);
        if (r == 1) classic.state = OPENING;
        return r;
    }
    if (resident() && classic.incoming) {
        classic.state = OPENING;
        return 1;
    }
    const uint16_t uuid = classic.profile == SS_CLASSIC_HID ? BT_HID_SERVICE :
        classic.profile == SS_CLASSIC_HFP_AG ? BT_HFP_HANDS_FREE_SERVICE : BT_SPP_SERVICE;
    r = bt_sdp_begin(&classic.discovery, &classic.l2cap, classic.link, uuid, classic.operation_by);
    if (r == 1) classic.state = DISCOVERING;
    return r;
}

static int open_profile(void)
{
    struct bt_sdp *s = &classic.discovery;
    if (s->status == BT_SDP_PENDING) return 0;
    if (s->status != BT_SDP_COMPLETE)
        return link_fault(s->status == BT_SDP_EXPIRED ? SS_CLASSIC_OPERATION_TIMEOUT :
                          s->status == BT_SDP_LINK_LOST ? SS_CLASSIC_PROFILE_CLOSED : SS_CLASSIC_PROFILE_REFUSED);
    if (s->phase != BT_SDP_CLOSED) {
        if (s->phase == BT_SDP_CLOSING) return 0;
        return bt_sdp_close(s, classic.operation_by);
    }
    int r = -1;
    if (classic.profile == SS_CLASSIC_HID) {
        for (unsigned i = 0; i < s->records; ++i) {
            const uint8_t *descriptor;
            size_t bytes;
            if (!bt_hid_host_descriptor(s, i, &descriptor, &bytes)) continue;
            if (!classic.announced) {
                r = enqueue(SS_CLASSIC_HID_DESCRIPTOR, 0, 0, descriptor, bytes);
                if (r != 1) return r;
                classic.announced = 1;
            }
            r = bt_hid_host_begin(&classic.hid, s, i, classic.operation_by, hid_event, NULL);
            break;
        }
    } else if (classic.profile == SS_CLASSIC_HFP_AG) {
        r = os_classic_hfp_open(&classic.serial, &classic.registry, s,
                                classic.peer.hfp_rfcomm_channel, classic.peer.hfp_features, classic.operation_by);
    } else {
        const unsigned room = os_classic_declaration->payload_bytes;
        const uint16_t mtu = room < BT_RFCOMM_MTU ? (uint16_t)room : BT_RFCOMM_MTU;
        r = bt_spp_begin(&classic.serial, &classic.registry, s, mtu, classic.spp_receive,
                         os_classic_declaration->events, classic.spp_transmit, classic.spp_transmit_count,
                         classic.operation_by);
    }
    if (r != 1) return r < 0 ? link_fault(SS_CLASSIC_PROFILE_REFUSED) : r;
    if (bt_sdp_release(s) != 1) return -1;
    classic.state = OPENING;
    return 1;
}

static int serial_events(void)
{
    struct bt_rfcomm *s = &classic.serial;
    int progress = 0;
    if (s->phase == BT_RFCOMM_OPEN && !classic.connected) {
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        for (unsigned i = 0; i < classic.l2cap.channel_count; ++i) {
            const struct bt_l2cap_channel *c = &classic.l2cap.channels[i];
            if (c->generation != s->channel || c->link != classic.link) continue;
            classic.spp_measurement.l2cap_rx_mtu = c->local_mtu;
            classic.spp_measurement.l2cap_tx_mtu = c->remote_mtu;
            break;
        }
        classic.spp_measurement.rfcomm_mtu = s->mtu;
        classic.spp_measurement.rfcomm_receive_slots = s->receive_count;
        classic.spp_measurement.rfcomm_transmit_slots = s->transmit_count;
        classic.spp_measurement.hci_acl_tx_mtu = classic.acl.mtu;
        classic.spp_measurement.hci_acl_tx_slots = classic.acl.capacity;
        bt_acl_diag_stream(&classic.acl, 1);
#endif
        int r = enqueue(SS_CLASSIC_CONNECTED, 0, 0, NULL, 0);
        if (r != 1) return r;
        classic.connected = 1;
        progress = 1;
    }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    if (s->phase == BT_RFCOMM_OPEN) {
        const unsigned inflight = classic.acl.capacity - classic.acl.credits;
        if (classic.spp_measurement.hci_acl_sampled_tx_peak < inflight)
            classic.spp_measurement.hci_acl_sampled_tx_peak = inflight;
    }
#endif
    const struct bt_rfcomm_buffer *rx;
    while ((rx = bt_rfcomm_receive(s))) {
        int r = classic.state >= CLOSING ? 1 : enqueue(SS_CLASSIC_SPP_DATA, 0, 0, rx->bytes, rx->length);
        if (r < 0) return -1;
        if (!r) break;
        if (bt_rfcomm_release_receive(s, rx->serial) != 1) return -1;
        progress = 1;
    }
    const struct bt_rfcomm_buffer *tx;
    while ((tx = bt_rfcomm_result(s))) {
        const unsigned status = tx->state == BT_RFCOMM_RETIRED ? 0 : 1;
        int r = classic.state >= CLOSING ? 1 : enqueue(SS_CLASSIC_TRANSMITTED, status, 0, NULL, 0);
        if (r < 0) return -1;
        if (!r) break;
        if (bt_rfcomm_release_result(s, tx->serial) != 1) return -1;
        progress = 1;
    }
    return progress;
}

static int link_ended(void)
{
    const struct bt_acl_link *l = link();
    return !l || l->state == BT_ACL_CLOSED;
}

static int profile_security(void)
{
    if (classic.state < DISCOVERING || classic.state >= DISCONNECTING) return 1;
    /* Its channels ended with the link: the profiles close without security. */
    if (link_ended()) return 1;
    /* A listener bound before authentication must be able to retire even
     * when authentication fails. In CLOSING it can only drain and close. */
    if (classic.state == CLOSING && classic.hid.incoming &&
        classic.hid.state == BT_HID_HOST_CLOSING && classic.discovery.phase == BT_SDP_OFF)
        return 1;
    uint64_t generation;
    unsigned sc;
    return bt_security_authorized(&classic.security, classic.link, &generation, &sc);
}

static int serial_open_failed(void)
{
    const struct bt_rfcomm *serial = &classic.serial;
    if (resident() && link_ended()) return 0; /* advance() reports the link's reason. */
    if (classic.state != OPENING ||
        (serial->error != BT_RFCOMM_REFUSED && serial->phase != BT_RFCOMM_CLOSED))
        return 0;
    const unsigned status = serial->error == BT_RFCOMM_EXPIRED ?
        SS_CLASSIC_OPERATION_TIMEOUT : SS_CLASSIC_PROFILE_REFUSED;
    close_connecting(classic.acl.hci->transport.now, status);
    return 1;
}

/* A connection that the peer, its link or the time allowed for it has ended closes before its profile is served again:
 * 1 closing now. advance() does this for the resident gateway. */
static int cancel_profile(void)
{
    if (resident() || classic.state < DISCOVERING || classic.state > ACTIVE)
        return 0;
    const struct bt_acl_link *acl = link();
    if (!acl || !classic.encrypted) return -1;
    const uint64_t now = classic.acl.hci->transport.now;
    /* L2CAP confirmed the channels closed when it processed Disconnection
     * Complete. Preserve that reason even if the application bound also ran out. */
    if (acl->state == BT_ACL_CLOSED) {
        close_connecting(now, acl->reason);
        return 1;
    }
    const int refusal = bt_security_refusal(&classic.security, classic.link);
    if (refusal) {
        if (refusal > 0) close_connecting(now, (uint32_t)refusal);
        return refusal > 0 ? 1 : -1;
    }
    if (classic.state != ACTIVE && now >= classic.operation_by &&
        !requested_close_by()) {
        close_connecting(now, SS_CLASSIC_OPERATION_TIMEOUT);
        return 1;
    }
    return 0;
}

static int profiles(void)
{
    const int cancelled = cancel_profile();
    if (cancelled) return cancelled;
    const int security = profile_security();
    if (security != 1) return security;
    if (classic.profile & AUDIO_PROFILES) {
        int r = os_classic_audio_pump();
        if (r < 0) return link_fault(SS_CLASSIC_PROTOCOL_ERROR);
        if (r == 1) classic.connected = 1;
        return r;
    }
    if (classic.discovery.phase != BT_SDP_OFF && classic.discovery.phase != BT_SDP_CLOSED &&
        bt_sdp_pump(&classic.discovery) < 0)
        return link_fault(SS_CLASSIC_PROTOCOL_ERROR);
    if (classic.profile == SS_CLASSIC_HFP_AG) {
        unsigned audio_end;
        const int r = os_classic_hfp_pump(&classic.serial, &audio_end);
        if ((audio_end || os_classic_hfp_broken(&classic.serial)) && !link_ended() &&
            classic.state >= DISCOVERING && classic.state <= ACTIVE) {
            close_connecting(classic.acl.hci->transport.now, audio_end ? audio_end : SS_CLASSIC_OPERATION_TIMEOUT);
            return 1;
        }
        if (serial_open_failed()) return 1;
        if (r == 1) classic.connected = 1;
        return r < 0 ? link_fault(SS_CLASSIC_PROTOCOL_ERROR) : r;
    }
    if (classic.hid.state != BT_HID_HOST_OFF && classic.hid.state != BT_HID_HOST_CLOSED) {
        int r = bt_hid_host_pump(&classic.hid);
        if (r < 0) return link_fault(SS_CLASSIC_PROTOCOL_ERROR);
        if (r) ++classic.progress;
    }
    if (classic.hid.state == BT_HID_HOST_OPEN) classic.connected = 1;
    if (classic.state == OPENING && classic.hid.state == BT_HID_HOST_CLOSED) {
        close_connecting(classic.acl.hci->transport.now, SS_CLASSIC_PROFILE_REFUSED);
        return 1;
    }
    struct bt_rfcomm *serial_link = &classic.serial;
    int result = 0;
    if (serial_link->phase != BT_RFCOMM_OFF && serial_link->phase != BT_RFCOMM_CLOSED)
        result = bt_rfcomm_pump(serial_link);
    if (serial_open_failed()) return 1;
    if (result < 0) return link_fault(SS_CLASSIC_PROTOCOL_ERROR);
    const int serial = serial_events();
    if (serial > 0) ++classic.progress;
    return serial;
}

static int send_output(void)
{
    /* HID can close or shrink its interrupt channel while the ACL stays up.
     * Recheck queued reports. A submitted report waits for its L2CAP result. */
    size_t limit = os_classic_declaration->payload_bytes;
    if (classic.profile == SS_CLASSIC_HID) {
        const struct bt_hid_host *h = &classic.hid;
        if (h->state != BT_HID_HOST_OPEN || h->unplugged || h->output_failed) limit = 0;
        else if (h->output_mtu < limit) limit = h->output_mtu;
        if (limit != atomic_load_explicit(&classic.tx_mtu, memory_order_relaxed)) os_classic_set_tx_mtu(limit);
    }
    const unsigned pending = atomic_load_explicit(&classic.output_pending, memory_order_acquire);
    if (!pending || (pending == HID_SUBMITTED && classic.hid.output)) return 0;
    uint8_t *p = os_classic_declaration->output_storage;
    if (pending == OUTPUT_FAILED || pending == HID_SUBMITTED ||
        classic.output_bytes > limit || classic.output_by <= classic.acl.hci->transport.now) {
        const unsigned failed = pending != HID_SUBMITTED || classic.hid.output_failed;
        /* Once refused, only event space can make progress. The old deadline
         * must neither wake the controller nor allow a retry after an MTU change. */
        if (pending == OUTPUT_QUEUED)
            atomic_store_explicit(&classic.output_pending, OUTPUT_FAILED, memory_order_release);
        int r = enqueue(SS_CLASSIC_TRANSMITTED, failed, 0, NULL, 0);
        if (r == 1) atomic_store_explicit(&classic.output_pending, 0, memory_order_release);
        return r;
    }
    if (classic.profile & AUDIO_PROFILES) {
        const size_t bytes = classic.output_bytes + (classic.profile == SS_CLASSIC_A2DP_SOURCE ?
            SS_CLASSIC_AUDIO_HEADER : 0);
        const int r = os_classic_audio_send(p, bytes, classic.output_by);
        if (r == 1) atomic_store_explicit(&classic.output_pending, 0, memory_order_release);
        return r;
    }
    if (os_classic_hfp_selected() && classic.profile == SS_CLASSIC_HFP_AG) {
        /* A voice recognition request; SS_CLASSIC_HFP_VOICE reports its effect. */
        const int r = os_classic_hfp_voice(p[1]);
        if (r == 1) {
            atomic_store_explicit(&classic.output_pending, 0, memory_order_release);
            ++classic.progress;   /* this pass has pumped the gateway already: the next one acts on the request */
        }
        return r;
    }
    if (classic.profile == SS_CLASSIC_SPP) {
        uint64_t serial = 0;
        const int r = bt_rfcomm_send(&classic.serial, p + 1, classic.output_bytes, classic.output_by, &serial);
        if (r == 1) {
            atomic_store_explicit(&classic.output_pending, 0, memory_order_release);
            os_application_wake_main();
            ++classic.progress;
        }
        return r;
    }
    const int r = bt_hid_host_output(&classic.hid, p + 1, classic.output_bytes, p,
                                     (size_t)os_classic_declaration->payload_bytes + 1, classic.output_by);
    if (r == 1) atomic_store_explicit(&classic.output_pending, HID_SUBMITTED, memory_order_release);
    return r;
}

static int close_profile(uint64_t by)
{
    if (classic.profile & AUDIO_PROFILES) return os_classic_audio_close(by);
    struct bt_sdp *s = &classic.discovery;
    if (s->phase == BT_SDP_CLOSED) {
        if (bt_sdp_release(s) != 1) return -1;
    } else if (s->phase != BT_SDP_OFF) {
        if (s->phase != BT_SDP_CLOSING && bt_sdp_close(s, by) != 1) return -1;
        return 0;
    }
    if (resident())
        return final_close() ? os_classic_hfp_close(&classic.serial, by) : os_classic_hfp_end(&classic.serial, by);
    if (classic.hid.state == BT_HID_HOST_OPEN || classic.hid.state == BT_HID_HOST_OPENING ||
        classic.hid.state == BT_HID_HOST_LISTENING) {
        if (bt_hid_host_close(&classic.hid, by) != 1) return -1;
        return 0;
    }
    if (classic.hid.state == BT_HID_HOST_CLOSING) return 0;
    if (classic.serial.phase == BT_RFCOMM_CLOSED) {
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        const struct bt_rfcomm_receive_measurement *rx = &classic.serial.receive_measurement;
        classic.spp_measurement.rx_frames = rx->frames;
        classic.spp_measurement.credit_grant_frames = rx->grant_frames;
        classic.spp_measurement.credits_granted = rx->credits_granted;
        classic.spp_measurement.empty_credit_windows = rx->empty_windows;
        classic.spp_measurement.empty_credit_us = rx->empty_us;
        classic.spp_measurement.empty_credit_max_us = rx->empty_max_us;
#endif
        int r = bt_rfcomm_release(&classic.serial);
        if (r != 1) return r;
    } else if (classic.serial.phase != BT_RFCOMM_OFF) {
        if (classic.serial.phase != BT_RFCOMM_CLOSING && bt_rfcomm_close(&classic.serial, by) != 1)
            return -1;
        return 0;
    }
    return 1;
}

static int cancel_page(const struct bt_acl_link *l, uint64_t by)
{
    if (!l || (l->state != BT_ACL_CONNECT_QUEUED && l->state != BT_ACL_CONNECTING)) return 0;
    return bt_acl_cancel(&classic.acl, classic.link, by);
}

static int connection_expired(uint64_t now)
{
    const struct bt_acl_link *acl = link();
    if (!acl) return -1;
    if (acl->state == BT_ACL_CLOSED) return secure_link();
    if (cancel_page(acl, limit(now, TEARDOWN_US)) < 0) return -1;
    close_connecting(now, SS_CLASSIC_OPERATION_TIMEOUT);
    /* The resident gateway keeps security for the peer's next connection. */
    return resident() || acl->state != BT_ACL_CONNECTED ? 1 : bt_security_stop(&classic.security, classic.deadline);
}

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
static void capture_tx_diag(void)
{
    const struct bt_acl_tx_diag *a = &classic.acl.diag;
    const struct bt_rfcomm_transmit_measurement *tm = &classic.serial.transmit_measurement;
    struct ss_classic_tx_diag *out = &classic.tx_diag;
    memset(out, 0, sizeof(*out));
    out->nocp_gap_min_us = a->nocp_gap_min_us;
    out->nocp_gap_max_us = a->nocp_gap_max_us;
    out->nocp_gap_sum_us = a->nocp_gap_sum_us;
    out->submit_to_nocp_min_us = a->submit_to_nocp_min_us;
    out->submit_to_nocp_max_us = a->submit_to_nocp_max_us;
    out->submit_to_nocp_sum_us = a->submit_to_nocp_sum_us;
    out->sent_to_nocp_min_us = a->sent_to_nocp_min_us;
    out->sent_to_nocp_max_us = a->sent_to_nocp_max_us;
    out->sent_to_nocp_sum_us = a->sent_to_nocp_sum_us;
    out->rfcomm_tx_frames = tm->frames;
    out->rfcomm_tx_credit_grants_in = tm->credit_grants_in;
    out->rfcomm_tx_credits_in = tm->credits_in;
    out->rfcomm_tx_credit_stalls = tm->credit_stalls;
    out->rfcomm_tx_credit_empty_us = tm->empty_us;
    out->rfcomm_tx_credit_empty_max_us = tm->empty_max_us;
    if (tm->empty_since_us) {
        const uint64_t now = classic.acl.hci->transport.now;
        const uint64_t elapsed = now > tm->empty_since_us ? now - tm->empty_since_us : 0;
        out->rfcomm_tx_credit_empty_us += elapsed;
        if (elapsed > out->rfcomm_tx_credit_empty_max_us)
            out->rfcomm_tx_credit_empty_max_us = elapsed;
    }
    out->nocp_events = a->nocp_events;
    out->nocp_packets = a->nocp_packets;
    out->nocp_max_batch = a->nocp_max_batch;
    out->nocp_gap_count = a->nocp_gap_count;
    out->tx_samples = a->tx_samples;
    out->rfcomm_tx_credits_init = tm->credits_init;
    out->rfcomm_tx_credits_min = tm->credits_min;
    out->rfcomm_tx_credits_last = tm->credits_last;
    out->max_slots_events = a->max_slots_events;
    out->pkt_type_events = a->pkt_type_events;
    out->role_change_events = a->role_change_events;
    out->mode_change_events = a->mode_change_events;
    memcpy(out->nocp_gap_hist, a->nocp_gap_hist, sizeof(out->nocp_gap_hist));
    memcpy(out->submit_to_nocp_hist, a->submit_to_nocp_hist, sizeof(out->submit_to_nocp_hist));
    memcpy(out->sent_to_nocp_hist, a->sent_to_nocp_hist, sizeof(out->sent_to_nocp_hist));
    out->requested_packet_types = a->requested_packet_types;
    out->pkt_type_last = a->pkt_type_last;
    out->failed_contact_counter = a->failed_contact_counter;
    out->mode_interval = a->mode_interval;
    memcpy(out->local_features, a->local_features, sizeof(out->local_features));
    memcpy(out->remote_features, a->remote_features, sizeof(out->remote_features));
    memcpy(out->remote_ext_features0, a->remote_ext_features0, sizeof(out->remote_ext_features0));
    memcpy(out->remote_ext_features1, a->remote_ext_features1, sizeof(out->remote_ext_features1));
    out->max_slots_min = a->max_slots_min;
    out->max_slots_last = a->max_slots_last;
    out->pkt_type_status = a->pkt_type_status;
    out->role = a->role;
    out->role_last = a->role_last;
    out->mode_last = a->mode_last;
    out->link_quality = a->link_quality;
    out->remote_ext_max_page = a->remote_ext_max_page;
    out->rssi = a->rssi;
    out->tx_power_current = a->tx_power_current;
    out->tx_power_max = a->tx_power_max;
    out->status_link_quality = a->status_link_quality;
    out->status_failed_contact = a->status_failed_contact;
    out->status_rssi = a->status_rssi;
    out->status_tx_power_cur = a->status_tx_power_cur;
    out->status_tx_power_max = a->status_tx_power_max;
    out->status_role = a->status_role;
    out->status_remote_features = a->status_remote_features;
    out->status_remote_ext0 = a->status_remote_ext0;
    out->status_remote_ext1 = a->status_remote_ext1;
}
#endif

/* After explicit termination (HCI 0x13 Remote User Terminated Connection,
 * 0x15 Remote Device Terminated due to Power Off, or the Hands-Free unit's
 * release of the service level connection) the gateway waits for the
 * Hands-Free unit's own connection: HFP 1.9 section 4.2.2 has both sides wait
 * for an explicit user action then, and section 4.3 makes switching the
 * unit's Bluetooth off such a release. A security or profile refusal (0x05
 * Authentication Failure, 0x06 PIN or Key Missing, 0x18 Pairing Not Allowed)
 * waits as well: paging again would repeat it. After link loss or a failed
 * page the gateway pages again on the backoff (BlueZ reconnects only after
 * link loss too, plugins/policy.c:751). */
static unsigned pages_after(uint32_t status)
{
    switch (status) {
    case 0x05: case 0x06: case 0x13: case 0x15: case 0x18:
    case SS_CLASSIC_PROFILE_REFUSED: case SS_CLASSIC_PROFILE_CLOSED:
        return 0;
    default:
        return 1;
    }
}

/* Detach and retire the ended or unanswered link: 1 done, 0 pending. */
static int retire_link(void)
{
    if (!classic.link) return 1;
    if (!classic.detached) {
        const int detached = bt_security_detach(&classic.security, classic.link);
        if (detached != 1) return detached;
        classic.detached = 1;
    }
    const int retired = bt_l2cap_retire_link(&classic.l2cap, classic.link);
    if (retired != 1) return retired;
    classic.link = 0;
    classic.detached = 0;
    classic.auth_started = classic.unsecured = classic.encrypted = classic.bonded = classic.connected = 0;
    classic.incoming = classic.announced = 0;
    classic.teardown_by = 0;
    classic.hid = (struct bt_hid_host){0};
    atomic_store_explicit(&classic.output_pending, 0, memory_order_release);
    return 1;
}

/* Release what the ended connection held, so the peer's next one starts afresh:
 * its audio slot, the SDP server sessions, its security record (the link key
 * stays) and its ACL slot. 1 done, 0 pending, -1 fault. */
static int recover(uint64_t now)
{
    /* A listener or channel the link's end left open closes first. */
    const int ended = os_classic_hfp_end(&classic.serial, limit(now, TEARDOWN_US));
    if (ended != 1) return ended;
    const int audio = os_classic_hfp_recover();
    if (audio != 1) return audio;
    for (unsigned i = 0; i < classic.server.session_count; ++i) {
        const struct bt_sdp_server_session *q = &classic.server.sessions[i];
        if (!q->channel || q->link != classic.link) continue;
        if (!q->closing && bt_sdp_server_close(&classic.server, q->channel, limit(now, TEARDOWN_US)) != 1)
            return -1;
        if (bt_sdp_server_pump(&classic.server) < 0) return -1;
        if (q->tx_serial) return 0;
        const int released = bt_sdp_server_release_channel(&classic.server, q->channel);
        if (released != 1) return released;
    }
    return retire_link();
}

/* Answer the Hands-Free unit's SDP queries and free each session its peer
 * closed (or that failed), so the next query on any link finds one. */
static int serve_sdp(void)
{
    if (!classic.server.initialized) return 1;
    if (bt_sdp_server_pump(&classic.server) < 0) return -1;
    const uint64_t now = classic.acl.hci->transport.now;
    for (unsigned i = 0; i < classic.server.session_count; ++i) {
        const struct bt_sdp_server_session *q = &classic.server.sessions[i];
        if (!q->channel || q->tx_serial) continue;
        const struct bt_l2cap_channel *c = NULL;
        for (unsigned j = 0; j < classic.l2cap.channel_count; ++j)
            if (classic.l2cap.channels[j].generation == q->channel &&
                classic.l2cap.channels[j].state != BT_L2CAP_UNUSED) c = &classic.l2cap.channels[j];
        if (!c) continue;
        if (q->error && !q->closing && c->state == BT_L2CAP_OPEN &&
            bt_sdp_server_close(&classic.server, q->channel, limit(now, CLASSIC_RTX_US)) != 1)
            return -1;
        if (c->state == BT_L2CAP_CLOSED && c->completion == BT_L2CAP_CONFIRMED &&
            bt_sdp_server_release_channel(&classic.server, q->channel) < 0)
            return -1;
    }
    return 1;
}

/* Wait for the configured peer's own connection and, when the gateway pages,
 * for the next page on the backoff. */
static int await_peer(uint64_t now)
{
    const int r = bt_acl_listen(&classic.acl, classic.peer.address, classic.deadline, &classic.link);
    if (r != 1) return r;
    if (bt_security_attach(&classic.security, classic.link) != 1) return -1;
    const unsigned at = classic.attempt < sizeof(reconnect_seconds) ? classic.attempt :
        (unsigned)sizeof(reconnect_seconds) - 1u;
    classic.retry_at = classic.paging ? limit(now, reconnect_seconds[at] * UINT64_C(1000000)) : 0;
    if (classic.attempt < UINT32_MAX) ++classic.attempt;
    classic.state = WAITING;
    return 1;
}

static int page_peer(uint64_t operation_by)
{
    struct bt_acl_peer p = {.page_scan_mode = classic.peer.page_scan_mode,
        .role_switch = classic.peer.role_switch, .clock_offset = classic.peer.clock_offset};
    memcpy(p.address, classic.peer.address, sizeof(p.address));
    const int r = bt_acl_connect(&classic.acl, &p, operation_by, &classic.link);
    if (r != 1) return r;
    if (bt_security_attach(&classic.security, classic.link) != 1) return -1;
    classic.operation_by = operation_by;
    classic.incoming = 0;
    return 1;
}

/* Take requests again. A close the application asked for is done; it is
 * cleared last, as ss_classic_disconnect refuses a close without a request. */
static void restart(void)
{
    classic.state = INITIAL;
    classic.discovering = classic.profile = 0;
    memset(&classic.peer, 0, sizeof(classic.peer));
    if (!classic.closing) atomic_store_explicit(&classic.closing_by, 0, memory_order_release);
    retire_request();
}

/* The service stops between connections. */
static int finish(void)
{
    const int retired = retire_link();
    if (retired != 1) return retired;
    classic.state = TERMINAL;
    return 1;
}

/* Forget the released peer and its key, stop answering pages, and take the
 * next request as the first one was taken. */
static int release_peer(void)
{
    /* A page the peer made before page scan stopped is refused first: an
     * inquiry does not serve ACL events. */
    for (unsigned i = 0; i < classic.acl.link_count; ++i)
        if (classic.acl.links[i].state != BT_ACL_UNUSED) return 0;
    if (!classic.security.configured) return 0;
    if (classic.security.bound) return bt_security_unbind(&classic.security);
    if (final_close()) return finish();
    if (!event_space()) return 0;
    const unsigned status = resident() ? 0 : classic.disconnect_status;
    classic.server = (struct bt_sdp_server){0};
    classic.attempt = classic.outage = classic.paging = 0;
    classic.retry_at = 0;
    classic.disconnect_status = 0;
    restart();
    return enqueue(SS_CLASSIC_DISCONNECTED, status, 0, &classic.security.trace, sizeof(classic.security.trace));
}

static int advance(void)
{
    struct bt_hci *hci = classic.acl.hci;
    const uint64_t now = hci->transport.now;
    const uint64_t closing_by = requested_close_by();
    if (classic.state == INITIAL && released()) {
        /* The application closed its request before the owner took it. */
        const unsigned req = request_kind(atomic_load_explicit(&classic.request, memory_order_acquire));
        if (!event_space()) return 0;
        memset(&request, 0, sizeof(request));
        memset(os_classic_declaration->bond_storage, 0,
               os_classic_declaration->pairings * sizeof(*os_classic_declaration->bond_storage));
        restart();
        return req == DISCOVER_REQUEST ? enqueue(SS_CLASSIC_DISCOVERY_DONE, 0, 1, NULL, 0) :
                                         enqueue(SS_CLASSIC_DISCONNECTED, 0, 0, NULL, 0);
    }
    if (closing_by && classic.state < CLOSING) {
        os_classic_set_tx_mtu(0);
        classic.state = CLOSING;
    }
    if (resident() && classic.state >= CONNECTING && classic.state <= ACTIVE && !close_by() &&
        bt_l2cap_link_broken(&classic.l2cap, classic.link)) {
        close_connecting(now, SS_CLASSIC_PROTOCOL_ERROR);
        return 1;
    }
    if (resident() && classic.state >= DISCOVERING && classic.state <= ACTIVE && !close_by()) {
        /* The peer turned encryption off, or began another pairing. */
        const int refusal = bt_security_refusal(&classic.security, classic.link);
        if (refusal < 0) return -1;
        if (refusal) {
            close_connecting(now, (uint32_t)refusal);
            return 1;
        }
        /* This connection ends when its link does, or when the Hands-Free
         * unit releases the service level connection. */
        const struct bt_acl_link *l = link();
        if (!l) return -1;
        if (l->state == BT_ACL_CLOSED) {
            classic.disconnect_status = l->reason ? l->reason : l->status;
            classic.teardown_by = limit(now, TEARDOWN_US);
            classic.state = CLOSING;
            return 1;
        }
        if (classic.state == ACTIVE && classic.serial.phase != BT_RFCOMM_OPEN) {
            close_connecting(now, SS_CLASSIC_PROFILE_CLOSED);
            return 1;
        }
    }
    if (classic.state != INITIAL && classic.state < ACTIVE && now >= classic.operation_by) {
        if (classic.state == CONNECTING) return connection_expired(now);
        if (resident() && classic.state != SECURE_SETUP && classic.state != INQUIRING) {
            close_connecting(now, SS_CLASSIC_OPERATION_TIMEOUT);
            return 1;
        }
        return -1;
    }
    switch (classic.state) {
    case INITIAL:
        if (atomic_exchange_explicit(&classic.ready, 1, memory_order_release) == 0)
            os_application_wake_main();
        /* begin_security and inquiry need the command slot free of the LE host's commands. */
        if (hci->command == BT_HCI_IDLE) {
            const unsigned req = request_kind(atomic_load_explicit(&classic.request, memory_order_acquire));
            if (req == CONNECT_REQUEST || req == DISCOVER_REQUEST) {
                const struct bt_classic_inquiry_config cfg = request.discovery;
                classic.discovering = req == DISCOVER_REQUEST;
                classic.peer = request.peer;
                classic.profile = request.profile;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
                atomic_store_explicit(&classic.spp_measurement_ready, 0, memory_order_release);
                classic.spp_measurement = (struct ss_classic_spp_measurement){0};
                classic.tx_diag_done = 0;
#endif
                classic.restore_only = request.restore_only;
                classic.bonds = request.bonds;
                classic.operation_by = request.deadline;
                classic.attempt_us = request.timeout;
                memset(&request, 0, sizeof(request));
                if (cfg.periods) {
                    classic.state = INQUIRING;
                    return bt_classic_inquiry_init(&classic.inquiry, hci, &cfg, classic.operation_by);
                }
                return begin_security();
            }
        }
        break;
    case INQUIRING:
        break;
    case SECURE_SETUP:
        if (classic.security.configured) {
            const int paged = page_peer(classic.operation_by);
            if (paged != 1) return paged;
            if (classic.peer.accept_hid_channels &&
                bt_hid_host_listen(&classic.hid, &classic.l2cap, classic.link,
                                   classic.operation_by, hid_event, NULL) != 1)
                return -1;
            classic.state = CONNECTING;
        }
        break;
    case CONNECTING:
        return secure_link();
    case DISCOVERING:
        return open_profile();
    case OPENING:
        if (classic.connected) {
            classic.state = ACTIVE;
            classic.attempt = classic.outage = 0;
            classic.disconnect_status = 0;
        }
        break;
    case ACTIVE:
        if (classic.hid.state == BT_HID_HOST_CLOSED || (!resident() && classic.serial.phase == BT_RFCOMM_CLOSED) ||
            ((classic.profile & AUDIO_PROFILES) && os_classic_audio_disconnected())) {
            close_connecting(now, 0);
            return 1;
        }
        return send_output();
    case CLOSING: {
        const uint64_t by = close_by();
        struct bt_acl_link *l = link();
        if (now >= by) {
            /* Its channels did not close in time: end the link under them. */
            if (final_close() || !l || l->state != BT_ACL_CONNECTED) return -1;
            const uint64_t next_by = limit(now, TEARDOWN_US);
            const int d = bt_acl_disconnect(&classic.acl, classic.link, next_by);
            if (d != 1) return d;
            classic.teardown_by = next_by;
            classic.state = DISCONNECTING;
            return 1;
        }
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        if (!classic.closing && classic.profile == SS_CLASSIC_SPP && !classic.tx_diag_done) {
            const uint64_t diag_by = closing_by > UINT64_C(1000000) ?
                closing_by - UINT64_C(1000000) : closing_by;
            bt_acl_diag_stream(&classic.acl, 0);
            if (bt_acl_diag_poll(&classic.acl, classic.link, diag_by) != 1)
                return 0;
            capture_tx_diag();
            classic.tx_diag_done = 1;
        }
#endif
        /* A Create Connection status may have arrived during the lower step. */
        if (released() && cancel_page(l, by) < 0) return -1;
        int r = close_profile(by);
        if (r != 1) return r;
        if (l && l->state != BT_ACL_CLOSED) {
            if (l->state != BT_ACL_CONNECTED) {
                /* Wait for the controller to resolve a cancellation or incoming request. */
                if (!final_close()) return 0;
                if (!classic.acl.stopping && bt_acl_stop(&classic.acl, by) != 1) return -1;
                return 0;
            }
            r = bt_acl_disconnect(&classic.acl, classic.link, by);
            if (r != 1) return r;
        }
        classic.state = DISCONNECTING;
        break;
    }
    case DISCONNECTING: {
        const uint64_t by = close_by();
        if (by && now >= by) return -1;
        if (link() && link()->state != BT_ACL_CLOSED) return 0;
        /* A send admitted before link loss may still be copying its frame.
         * Wait for it before discarding output or changing the profile. */
        atomic_store_explicit(&classic.accepting_io, 0, memory_order_seq_cst);
        atomic_store_explicit(&classic.tx_mtu, 0, memory_order_release);
        if (atomic_load_explicit(&classic.callers, memory_order_seq_cst)) return 0;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        if (classic.spp_measurement.rfcomm_mtu) {
            if (!classic.tx_diag_done) {
                capture_tx_diag();
                classic.tx_diag_done = 1;
            }
            atomic_store_explicit(&classic.spp_measurement_ready, 1, memory_order_release);
        }
#endif
        if (resident() && !final_close()) {
            /* One event an outage: the application learns the connection ended
             * and that the gateway is reconnecting; CONNECTED follows. */
            if (!classic.outage && !released()) {
                if (enqueue(SS_CLASSIC_DISCONNECTED, classic.disconnect_status, SS_CLASSIC_RECONNECTING,
                            &classic.security.trace, sizeof(classic.security.trace)) != 1) return 0;
                classic.outage = 1;
            }
            classic.paging = pages_after(classic.disconnect_status);
            classic.state = RECOVERING;
            return 1;
        }
        if (final_close()) { classic.state = TERMINAL; return 1; }
        /* A failed page can leave a HID listener, and a forced disconnect
         * can leave channels whose closure the ACL has only now confirmed. */
        const int closed = close_profile(limit(now, TEARDOWN_US));
        if (closed != 1) return closed;
        const int retired = retire_link();
        if (retired != 1) return retired;
        classic.state = RELEASING;
        return 1;
    }
    case RECOVERING: {
        const int r = recover(now);
        if (r != 1) return r;
        if (final_close()) return finish();
        if (released()) { classic.state = RELEASING; return 1; }
        return await_peer(now);
    }
    case WAITING: {
        const struct bt_acl_link *l = link();
        if (!l) return -1;
        if (l->state != BT_ACL_WAIT_REQUEST) {
            /* The Hands-Free unit's own connection. */
            classic.incoming = 1;
            classic.operation_by = limit(now, classic.attempt_us);
            classic.state = CONNECTING;
            return 1;
        }
        if (final_close()) return finish();
        if (released()) {
            const int retired = retire_link();
            if (retired == 1) classic.state = RELEASING;
            return retired;
        }
        if (!classic.retry_at || now < classic.retry_at) return 0;
        const int retired = retire_link();
        if (retired != 1) return retired;
        const int paged = page_peer(limit(now, classic.attempt_us));
        if (paged < 0) return -1;
        /* Another device's request is still being refused, and no page may start: the next one is on the backoff. */
        if (!paged) return await_peer(now) == 1 ? 0 : -1;
        classic.retry_at = 0;
        classic.state = CONNECTING;
        return 1;
    }
    case RELEASING:
        return release_peer();
    case TERMINAL:
        break;
    }
    return 0;
}

static int publish_discovered(const struct bt_classic_inquiry_device *dev)
{
    const size_t room = os_classic_declaration->payload_bytes - sizeof(struct ss_classic_discovered);
    size_t name_len = dev->name_length;
    if (name_len > room) {
        name_len = room;
        /* Keep UTF-8 intact by dropping an incomplete trailing multi-byte sequence. */
        while (name_len > 0 && (dev->name[name_len] & 0xc0u) == 0x80u) --name_len;
    }
    struct ss_classic_discovered header = {
        .page_scan_mode = dev->peer.page_scan_mode,
        .rssi = dev->rssi,
        .clock_offset = dev->peer.clock_offset,
        .flags = name_len ? dev->flags : dev->flags & ~(SS_CLASSIC_FOUND_NAME | SS_CLASSIC_FOUND_SHORT_NAME),
        .name_length = (uint8_t)name_len,
    };
    memcpy(header.address, dev->peer.address, sizeof(header.address));
    memcpy(header.class_of_device, dev->class_of_device, sizeof(header.class_of_device));
    uint8_t payload[SS_CLASSIC_DISCOVERED_BYTES];
    memcpy(payload, &header, sizeof(header));
    if (name_len) memcpy(payload + sizeof(header), dev->name, name_len);
    return enqueue(SS_CLASSIC_DISCOVERED, 0, 0, payload, sizeof(header) + name_len);
}

static int inquiry_step(unsigned budget, uint64_t deadline)
{
    struct bt_classic_inquiry *q = &classic.inquiry;
    struct bt_hci *hci = classic.acl.hci;
    const uint64_t by = requested_close_by();
    if (by) {
        bt_classic_inquiry_stop(q);
        q->deadline = earlier(q->deadline, by);
    }
    const int inquiry_idle = q->state == BT_CLASSIC_INQUIRY_DONE ||
        (q->state == BT_CLASSIC_INQUIRY_RNR_START && !q->tag);
    if (bt_hci_step(hci, budget, inquiry_idle ? deadline : earlier(deadline, q->deadline)) != 1)
        return failed_event(INQUIRY_HCI, hci->fault_record);
    bt_acl_le_prepare(&classic.acl);
    for (const struct bt_h4_record *r; (r = bt_hci_next(hci));) {
        const int le = bt_acl_le_take(&classic.acl, r);
        if (le < 0 || (!le && bt_classic_inquiry_record(q, r) < 0) || bt_hci_release(hci, r->serial) != 1)
            return failed_event(INQUIRY_RECORD, r->serial);
    }
    if (bt_classic_inquiry_pump(q) < 0) return failed(INQUIRY_SEND);
    if (classic.discovering && !final_close()) {
        for (const struct bt_classic_inquiry_device *dev; (dev = bt_classic_inquiry_next(q));) {
            const int queued = publish_discovered(dev);
            if (queued < 0) return failed(OWNER_STEP);
            if (!queued) return 1;
            if (bt_classic_inquiry_ack(q, dev) != 1) return failed(OWNER_STEP);
        }
    }
    if (q->state != BT_CLASSIC_INQUIRY_DONE) return 1;
    if (final_close()) {
        classic.state = CLOSING;
        return 1;
    }
    const struct ss_classic_inquiry_trace trace = {q->reports, q->uuid_reports};
    const unsigned search = classic.discovering;
    unsigned status = 0;
    if (!search) {
        const struct bt_classic_inquiry_device *best = NULL;
        for (unsigned i = 0; i < q->count; ++i) {
            const struct bt_classic_inquiry_device *dev = &q->devices[i];
            if (!best || dev->rssi > best->rssi) best = dev;
        }
        const int expired = hci->transport.now >= classic.operation_by;
        if (best && !released() && !expired) {
            if (hci->command != BT_HCI_IDLE) return 1;
            memcpy(classic.peer.address, best->peer.address, sizeof(classic.peer.address));
            classic.peer.page_scan_mode = best->peer.page_scan_mode;
            classic.peer.clock_offset = best->peer.clock_offset;
            memset(q, 0, sizeof(*q));
            return begin_security() == 1 ? 1 : failed(SECURITY_STEP);
        }
        status = expired ? SS_CLASSIC_OPERATION_TIMEOUT : SS_CLASSIC_INQUIRY_UNMATCHED;
    }
    if (!event_space()) return 1;
    const unsigned cancelled = search && released();
    memset(os_classic_declaration->bond_storage, 0,
           classic.bonds * sizeof(*os_classic_declaration->bond_storage));
    memset(q, 0, sizeof(*q));
    restart();
    return enqueue(search ? SS_CLASSIC_DISCOVERY_DONE : SS_CLASSIC_DISCONNECTED,
                   status, cancelled, &trace, sizeof(trace));
}

int os_classic_step(unsigned budget, uint64_t deadline)
{
    classic.acl.hci->transport.wake = 0;
    if (classic.state == INQUIRING) return inquiry_step(budget, deadline);
    if (classic.closing && bt_hci_stopped(classic.acl.hci) == 1) return 1;
    /* Drop an unsent page before the ACL pump can issue Create Connection. */
    if (classic.state == CONNECTING && released() && cancel_page(link(), close_by()) < 0)
        return failed(OWNER_STEP);
    if (bt_l2cap_step(&classic.l2cap, budget, deadline) != 1) {
        uint64_t serial = classic.acl.hci->fault_record;
        if (!serial) serial = classic.acl.fault_record;
        return failed_event(LOWER_STEP, serial);
    }
    for (const struct bt_h4_record *unused; (unused = bt_l2cap_other(&classic.l2cap));)
        if (bt_l2cap_release_other(&classic.l2cap, unused->serial) != 1)
            return failed_event(LOWER_RELEASE, unused->serial);
    if (classic.security.self && !classic.stopped && bt_security_service(&classic.security, deadline) != 1)
        return failed(SECURITY_STEP);
    if (os_classic_hfp_selected() && !classic.stopped && os_classic_hfp_service() != 1)
        return failed(PROFILE_STEP);
    if (profiles() < 0) return failed(PROFILE_STEP);
    if (serve_sdp() < 0) return failed(PROFILE_STEP);
    const int advanced = advance();
    if (advanced < 0) return failed(OWNER_STEP);
    if (advanced == 1 && classic.profile == SS_CLASSIC_SPP && classic.serial.phase == BT_RFCOMM_OPEN &&
        bt_rfcomm_pump(&classic.serial) < 0)
        return failed(PROFILE_STEP);
    if (classic.closing && classic.state == TERMINAL && !classic.stopped) {
        if (os_classic_hfp_selected()) {
            const int audio = os_classic_hfp_close(NULL, deadline);
            if (audio < 0) return failed(PROFILE_STEP);
            if (!audio) return 1;
        }
        if (classic.security.self) {
            if (!classic.security.stopping && bt_security_stop(&classic.security, deadline) != 1)
                return failed(SECURITY_STOP);
            const int secure = bt_security_quiescent(&classic.security);
            if (secure < 0) return failed(SECURITY_STOP);
            if (!secure) return 1;
        }
        if (!classic.acl.stopping && bt_acl_stop(&classic.acl, deadline) != 1) return failed(ACL_STOP);
        const int quiet = bt_acl_quiescent(&classic.acl);
        if (quiet < 0) return failed(ACL_STOP);
        if (!quiet) return 1;
        if (bt_hci_stop(classic.acl.hci, deadline) != 1) return failed(HCI_STOP);
        classic.stopped = 1;
    }
    return 1;
}

int os_classic_stop(uint64_t deadline)
{
    if (classic.closing) return 1;
    classic.closing = 1;
    atomic_store_explicit(&classic.closing_by, deadline, memory_order_release);
    return 1;
}

int os_classic_stopped(void)
{
    return classic.stopped && bt_hci_stopped(classic.acl.hci) == 1 &&
        bt_acl_quiescent(&classic.acl) == 1;
}

uint64_t os_classic_progress(void)
{
    const struct bt_acl_link *l = link();
    const uint64_t words[] = {classic.state, classic.auth_started, classic.encrypted,
        classic.bonded, classic.connected, classic.announced, classic.stopped, classic.progress,
        classic.profile & AUDIO_PROFILES ? os_classic_audio_progress() : 0,
        os_classic_hfp_selected() ? os_classic_hfp_progress() : 0,
        classic.acl.seen_record, classic.acl.next_packet, classic.l2cap.next_serial,
        classic.hid.state, classic.hid.interrupt, classic.hid.control, classic.hid.output,
        classic.serial.next_serial, classic.serial.phase, classic.discovery.phase,
        classic.inquiry.state, classic.inquiry.tag, classic.inquiry.reports, classic.inquiry.count,
        classic.inquiry.rnr_tried,
        classic.security.configuration_stage, classic.security.tag, classic.security.configured, classic.security.bound,
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
        classic.acl.diag.step, classic.acl.diag.active_cmd,
        classic.acl.diag.waiting_event, classic.acl.diag.done, classic.tx_diag_done,
#endif
        l ? l->state : 0, atomic_load_explicit(&classic.head, memory_order_relaxed)};
    uint64_t stamp = 0;
    for (size_t i = 0; i < sizeof(words) / sizeof(*words); ++i)
        stamp = stamp * UINT64_C(0x100000001b3) ^ words[i];
    return stamp;
}

uint64_t os_classic_deadline(uint64_t until)
{
    if (!classic.acl.hci) return until;
    /* Once discovery is retired at the controller, only event queue space is needed. */
    const int inquiry_done = classic.state == INQUIRING &&
        classic.inquiry.state == BT_CLASSIC_INQUIRY_DONE &&
        (classic.discovering || classic.acl.hci->transport.now >= classic.operation_by);
    if (classic.state != INITIAL && classic.state < ACTIVE && !inquiry_done)
        until = earlier(until, classic.operation_by);
    if ((classic.state == INQUIRING && !inquiry_done) || classic.state == CLOSING || classic.state == DISCONNECTING) {
        const uint64_t by = close_by();
        if (by) until = earlier(until, by);
    }
    if (classic.state == WAITING && classic.retry_at) until = earlier(until, classic.retry_at);
    if (classic.server.initialized) until = bt_sdp_server_deadline(&classic.server, until);
    if (classic.profile & AUDIO_PROFILES) until = os_classic_audio_deadline(until);
    if (classic.acl.hci->transport.wake) until = earlier(until, classic.acl.hci->transport.wake);
    if (classic.hid.state == BT_HID_HOST_CLOSING) until = earlier(until, classic.hid.deadline);
    if (classic.security.pending) until = earlier(until, classic.security.command_deadline);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    if (classic.acl.diag.waiting_event && classic.acl.diag.event_deadline)
        until = earlier(until, classic.acl.diag.event_deadline);
#endif
    /* Only an active connection sends; one that has just ended drops the request when it is released. */
    if (classic.state == ACTIVE && atomic_load_explicit(&classic.output_pending, memory_order_acquire) == OUTPUT_QUEUED)
        until = earlier(until, classic.output_by);
    return until;
}

/* A call that leaves a request for the owner holds this from its look at the host's state to its return. The owner clears
 * that state first and then looks at callers, so either the call is refused or the restart waits for it. */
static int enter(_Atomic unsigned *state)
{
    atomic_fetch_add_explicit(&classic.callers, 1, memory_order_seq_cst);
    return atomic_load_explicit(state, memory_order_seq_cst) != 0;
}

static void leave(const int *entered)
{
    (void)entered;
    atomic_fetch_sub_explicit(&classic.callers, 1, memory_order_seq_cst);
    if (!atomic_load_explicit(&classic.ready, memory_order_seq_cst) ||
        !atomic_load_explicit(&classic.accepting_io, memory_order_seq_cst)) os_classic_notify();
}
#define CLASSIC_CALL(state) const int entered __attribute__((cleanup(leave))) = enter(&classic.state)

static int connect_request(const struct ss_classic_peer *peer, enum ss_classic_profile profile,
                           const struct ss_classic_bond *bonds, size_t count, int restore_only,
                           uint64_t timeout, const uint8_t *uuid, unsigned periods)
{
    CLASSIC_CALL(ready);
    if (!entered) return 0;
    const struct ss_bluetooth_classic *d = os_classic_declaration;
    if (!peer || !timeout || !profile || (profile & (profile - 1u)) ||
        !(profile & ALL_PROFILES) || !(d->profiles & profile) || count > d->pairings || (count && !bonds) ||
        (restore_only != 0 && restore_only != 1) || (restore_only && !count) ||
        peer->page_scan_mode > 2 || peer->role_switch > 1 || peer->allow_just_works > 1 ||
        peer->accept_hid_channels > 1 ||
        (peer->accept_hid_channels && (profile != SS_CLASSIC_HID || d->channels < 3)) ||
        !os_classic_audio_endpoint_valid(profile, peer->source_sbc_endpoint) ||
        peer->hfp_rfcomm_channel > 30 || (peer->hfp_rfcomm_channel && profile != SS_CLASSIC_HFP_AG) ||
        (peer->hfp_features & ~(SS_CLASSIC_HFP_WIDEBAND | SS_CLASSIC_HFP_VOICE_RECOGNITION)) ||
        (peer->hfp_features && profile != SS_CLASSIC_HFP_AG) ||
        ((peer->hfp_features & SS_CLASSIC_HFP_WIDEBAND) && d->payload_bytes < BT_MSBC_PCM) ||
        peer->minimum_security < 2 || peer->minimum_security > 3 || peer->pin[16])
        return -1;
    const uint64_t idle = atomic_load_explicit(&classic.request, memory_order_acquire);
    if (request_kind(idle) != NO_REQUEST) return 0;
    unsigned any = 0;
    for (unsigned i = 0; i < sizeof(peer->address); ++i) any |= peer->address[i];
    if ((!any && !uuid) || (profile == SS_CLASSIC_SPP && d->payload_bytes < 23) ||
        (uuid && (!periods || periods > 0x30 || timeout <= (uint64_t)periods * 1280000u)))
        return -1;
    request.peer = *peer;
    request.profile = profile;
    request.restore_only = (unsigned)restore_only;
    request.bonds = count;
    if (uuid) {
        request.discovery.periods = periods;
        request.discovery.filter = BT_CLASSIC_INQUIRY_FILTER_UUID;
        memcpy(request.discovery.uuid, uuid, sizeof(request.discovery.uuid));
    }
    request.deadline = limit(sunstone_deadline_now_us(), timeout);
    request.timeout = timeout;
    if (count) memmove(d->bond_storage, bonds, count * sizeof(*bonds));
    atomic_store_explicit(&classic.request, idle | CONNECT_REQUEST, memory_order_release);
    os_classic_notify();
    return 1;
}

int ss_classic_connect(const struct ss_classic_peer *peer, enum ss_classic_profile profile,
                       const struct ss_classic_bond *bonds, size_t count,
                       int restore_only, uint64_t timeout)
{
    return connect_request(peer, profile, bonds, count, restore_only, timeout, NULL, 0);
}

int ss_classic_connect_discovered(const uint8_t uuid[16], unsigned periods,
                                  const struct ss_classic_peer *policy, enum ss_classic_profile profile,
                                  const struct ss_classic_bond *bonds, size_t count,
                                  int restore_only, uint64_t timeout)
{
    unsigned any_uuid = 0;
    if (!uuid) return -1;
    for (unsigned i = 0; i < 16; ++i) any_uuid |= uuid[i];
    if (!any_uuid) return -1;
    return connect_request(policy, profile, bonds, count, restore_only, timeout, uuid, periods);
}

int ss_classic_discover(const struct ss_classic_discovery *disc, uint64_t timeout)
{
    CLASSIC_CALL(ready);
    if (!entered) return 0;
    if (!disc || !disc->periods || disc->periods > 0x30 ||
        timeout <= (uint64_t)disc->periods * 1280000u ||
        (disc->filter & ~(SS_CLASSIC_FILTER_UUID | SS_CLASSIC_FILTER_CLASS | SS_CLASSIC_FILTER_ALL)) ||
        (disc->flags & ~SS_CLASSIC_DISCOVER_RESOLVE_NAMES))
        return -1;
    unsigned any_uuid = 0;
    for (unsigned i = 0; i < sizeof(disc->uuid); ++i) any_uuid |= disc->uuid[i];
    if ((disc->filter & SS_CLASSIC_FILTER_UUID) && !any_uuid) return -1;
    if ((disc->filter & SS_CLASSIC_FILTER_CLASS) &&
        (!disc->class_mask || disc->class_mask > 0xffffffu || (disc->class_value & ~disc->class_mask)))
        return -1;
    if ((disc->filter & SS_CLASSIC_FILTER_ALL) &&
        !(disc->filter & (SS_CLASSIC_FILTER_UUID | SS_CLASSIC_FILTER_CLASS)))
        return -1;
    const uint64_t idle = atomic_load_explicit(&classic.request, memory_order_acquire);
    if (request_kind(idle) != NO_REQUEST) return 0;
    request.discovery = (struct bt_classic_inquiry_config){
        .periods = disc->periods,
        .filter = disc->filter,
        .resolve_names = (disc->flags & SS_CLASSIC_DISCOVER_RESOLVE_NAMES) != 0,
        .class_mask = disc->class_mask,
        .class_value = disc->class_value,
    };
    memcpy(request.discovery.uuid, disc->uuid, sizeof(request.discovery.uuid));
    request.deadline = limit(sunstone_deadline_now_us(), timeout);
    request.timeout = timeout;
    atomic_store_explicit(&classic.request, idle | DISCOVER_REQUEST, memory_order_release);
    os_classic_notify();
    return 1;
}

const struct ss_classic_event *ss_classic_event(void)
{
    const uint64_t tail = atomic_load_explicit(&classic.tail, memory_order_relaxed);
    if (tail == atomic_load_explicit(&classic.head, memory_order_acquire)) return NULL;
    return &os_classic_declaration->event_storage[tail % os_classic_declaration->events];
}

/* Final failure leaves queued events readable. A restart uses os_classic_ended instead. */
void os_classic_failed(void)
{
    atomic_store_explicit(&classic.ready, 0, memory_order_seq_cst);
    atomic_store_explicit(&classic.accepting_io, 0, memory_order_seq_cst);
    atomic_store_explicit(&classic.terminal, 1, memory_order_release);
    taskENTER_CRITICAL();
    /* The controller also wakes main when it publishes failure. */
    if (event_waiter && event_waiter != os_application_main_task())
        os_application_wake_task(event_waiter);
    taskEXIT_CRITICAL();
}

static int event_ready(void)
{
    if (os_application_live() < 0) return -1;
    const int failed = atomic_load_explicit(&classic.terminal, memory_order_acquire);
    if (ss_classic_event()) return 1;
    return failed ? -1 : 0;
}

int ss_classic_event_wait_until(uint64_t until_us)
{
    if (!os_classic_selected()) return -1;
    taskENTER_CRITICAL();
    if (event_waiter) {
        taskEXIT_CRITICAL();
        return -1;
    }
    event_waiter = xTaskGetCurrentTaskHandle();
    taskEXIT_CRITICAL();

    /* The OS rechecks the queue after registering the task. An earlier
     * enqueue is visible there even if its wake found no registered wait. */
    int result;
    for (;;) {
        const int expired = sunstone_deadline_now_us() >= until_us;
        result = event_ready();
        if (result || expired) break;
        if (os_application_wait_unless(until_us, event_ready) == SUNSTONE_DEADLINE_ERROR) {
            result = -1;
            break;
        }
    }
    taskENTER_CRITICAL();
    event_waiter = NULL;
    taskEXIT_CRITICAL();
    /* Recheck after unregistering so an event whose main wake this worker
     * suppressed just before exit is still reported as ready. */
    if (!result) result = event_ready();
    return result;
}

int ss_classic_event_release(const struct ss_classic_event *event)
{
    if (!event || ss_classic_event() != event) return -1;
    if (event->type == SS_CLASSIC_BONDED) {
        volatile uint8_t *p = (uint8_t *)event->data;
        for (size_t i = 0; i < event->length; ++i) p[i] = 0;
    }
    atomic_fetch_add_explicit(&classic.tail, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&classic.queue_blocked, memory_order_seq_cst) &&
        atomic_exchange_explicit(&classic.queue_blocked, 0, memory_order_seq_cst))
        os_classic_notify();
    return 1;
}

size_t ss_classic_tx_mtu(void)
{
    if (!atomic_load_explicit(&classic.accepting_io, memory_order_acquire)) return 0;
    return atomic_load_explicit(&classic.tx_mtu, memory_order_acquire);
}

int ss_classic_send(const void *data, size_t length, uint64_t timeout)
{
    CLASSIC_CALL(accepting_io);
    if (!entered) return -1;
    if (atomic_load_explicit(&classic.output_pending, memory_order_acquire)) return 0;
    const size_t tx_mtu = atomic_load_explicit(&classic.tx_mtu, memory_order_acquire);
    if (!data || !length || !timeout || length > os_classic_declaration->payload_bytes ||
        length > tx_mtu || (classic.profile == SS_CLASSIC_HFP_AG && *(const uint8_t *)data > 1))
        return -1;
    classic.output_bytes = length;
    classic.output_by = limit(sunstone_deadline_now_us(), timeout);
    const size_t headroom = classic.profile == SS_CLASSIC_A2DP_SOURCE ? SS_CLASSIC_AUDIO_HEADER :
                            classic.profile & AUDIO_PROFILES ? 0u : 1u;
    memmove(os_classic_declaration->output_storage + headroom, data, length);
    atomic_store_explicit(&classic.output_pending, OUTPUT_QUEUED, memory_order_release);
    os_classic_notify();
    return 1;
}

int ss_classic_disconnect(uint64_t timeout)
{
    CLASSIC_CALL(ready);
    if (!timeout || !entered) return -1;
    uint64_t req = atomic_load_explicit(&classic.request, memory_order_acquire);
    if (request_kind(req) == NO_REQUEST || (req & REQUEST_CLOSING) ||
        atomic_load_explicit(&classic.closing_by, memory_order_acquire))
        return 0;
    const uint64_t by = limit(sunstone_deadline_now_us(), timeout);
    /* The application's single task writes the deadline before setting the
     * close flag. The owner reads it only when the flag belongs to its request. */
    atomic_store_explicit(&classic.app_close_by, by, memory_order_relaxed);
    if (!atomic_compare_exchange_strong_explicit(&classic.request, &req, req | REQUEST_CLOSING,
                                                  memory_order_release, memory_order_relaxed))
        return 0;
    os_classic_notify();
    return 1;
}

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
int ss_classic_spp_measurement(struct ss_classic_spp_measurement *result)
{
    if (!result) return -1;
    if (!atomic_load_explicit(&classic.spp_measurement_ready, memory_order_acquire)) return 0;
    *result = classic.spp_measurement;
    return 1;
}

int ss_classic_tx_diag(struct ss_classic_tx_diag *result)
{
    if (!result) return -1;
    if (!atomic_load_explicit(&classic.spp_measurement_ready, memory_order_acquire)) return 0;
    *result = classic.tx_diag;
    return 1;
}
#endif
