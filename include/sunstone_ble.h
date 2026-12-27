#ifndef SUNSTONE_BLE_H
#define SUNSTONE_BLE_H
/* Bluetooth LE for applications (docs/designs/bluetooth-le-api.md). The Bluetooth controller service runs on the radio
 * owner task and does every HCI, L2CAP and ATT step; no application code runs there. The application posts requests,
 * each of which returns at once (1 posted, 0 busy: retry after the next event, -1 invalid or failed), and takes events
 * from one queue with ss_ble_event. One application task posts requests and takes events. Both main and worker tasks can
 * wait for events with ss_ble_event_wait_until. Notification index 0 belongs to the application.
 *
 * The controller starts for an application that declares Bluetooth; it needs the radio module's firmware files on the
 * volume (/sunstone/firmware/) and nothing else. The application declares what it
 * needs with SS_BLE_DECLARE(roles, links, events, scan_unique, att_mtu), which defines the constant ss_ble and the
 * storage the service uses. A central with one link, 64 queue entries, 256 advertisers per unique scan and an ATT_MTU
 * of 247 declares SS_BLE_DECLARE(SS_BLE_CENTRAL, 1, 64, 256, 247).
 *
 * links: LE connections at once. events: queue entries for data events and scan reports; the queue adds
 * SS_BLE_LINK_EVENTS entries per link for the link events and one for SCAN_DONE, which are never dropped.
 * scan_unique: advertisers a scan with unique reports tells apart. att_mtu: the ATT_MTU offered in Exchange MTU, 23 to
 * 517.
 *
 * A full queue never stops the service. Received data waits in the service for a free entry. Responses, indications
 * and the peer's requests, which the protocol limits to one outstanding at a time, always have room and are never
 * lost. Notifications, which a peer may send without limit, are dropped when the service has no room left, and the
 * link's next NOTIFICATION event carries the number dropped. That event may be one that was already waiting when the
 * drops began, so the dropped ones can follow it in the peer's order; a reader that needs the exact place numbers its
 * notifications, as the peer of apps/bluetooth-check does. Advertising reports that find no free entry are
 * dropped and counted in the next SCAN_REPORT or SCAN_DONE event.
 * Addresses are little-endian, as the controller reports them. */
#include "sunstone_bonds.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { SS_BLE_CENTRAL = 1u, SS_BLE_PERIPHERAL = 2u };
/* ATT_MTU's largest value, as Linux's BT_ATT_MAX_LE_MTU: it carries the largest attribute value, 512 bytes
 * (Vol 3 Part F 3.2.9), in any ATT PDU. The largest value one ATT PDU carries is ATT_MTU - 3. */
#define SS_BLE_ATT_MTU_MAX 517u
#define SS_BLE_VALUE_MAX 512u
#define SS_BLE_DATA_MAX (SS_BLE_ATT_MTU_MAX - 3u)
/* Link events a link can have queued at once, each kind at most once. A parameter or transport change while an
 * earlier update is queued is delivered after the application takes it. */
#define SS_BLE_LINK_EVENTS 6u
#define SS_BLE_SECURITY_EVENTS 3u /* one prompt, encryption result and bond update per secure link */
/* GATT_DONE status for a response that breaks its procedure's rules (a wrong length, or a discovery that does not
 * advance). */
#define SS_BLE_GATT_MALFORMED 0x100u

enum ss_ble_event_type {
    SS_BLE_EVENT_SCAN_REPORT = 1,  /* address, address_type, event_type, rssi; data: advertising data */
    SS_BLE_EVENT_SCAN_DONE,        /* status: 0, or the controller's HCI status for a refused command */
    SS_BLE_EVENT_CONNECTED,        /* link, address, params and mtu; event_type: role; status nonzero on failure */
    SS_BLE_EVENT_DISCONNECTED,     /* link; status: the HCI reason. Ends any GATT operation on the link. */
    SS_BLE_EVENT_PARAMS_UPDATED,   /* link, params */
    SS_BLE_EVENT_PARAM_REQUEST,    /* link, params: the peer's request; answer with ss_ble_param_reply */
    SS_BLE_EVENT_GATT_SERVICE,     /* link, handle..end_handle, uuid */
    SS_BLE_EVENT_GATT_CHARACTERISTIC, /* link, handle (declaration), value_handle, properties, uuid */
    SS_BLE_EVENT_GATT_DESCRIPTOR,  /* link, handle, uuid */
    SS_BLE_EVENT_GATT_VALUE,       /* link, handle, data: a read's value */
    SS_BLE_EVENT_GATT_DONE,        /* link; status: 0 done, the peer's ATT error code, or SS_BLE_GATT_MALFORMED */
    SS_BLE_EVENT_NOTIFICATION,     /* link, handle, data */
    SS_BLE_EVENT_INDICATION,       /* link, handle, data; the service has confirmed it */
    SS_BLE_EVENT_ADV_STARTED,      /* status: controller status, zero on enable */
    SS_BLE_EVENT_ADV_DONE,         /* status: controller status, zero on stop or connection */
    SS_BLE_EVENT_WRITTEN,          /* link, value handle and written data */
    SS_BLE_EVENT_READ_REQUEST,     /* link, value handle, offset, token */
    SS_BLE_EVENT_WRITE_REQUEST,    /* link, value handle, data, token */
    SS_BLE_EVENT_SUBSCRIBED,       /* link, value handle, status: CCC bits */
    SS_BLE_EVENT_NOTIFIED,         /* link, value handle, status: zero when queued for transmission */
    SS_BLE_EVENT_INDICATED,        /* link, value handle, status: zero on confirmation */
    SS_BLE_EVENT_VALUE_SET,        /* value handle: the replacement is visible to peers */
    SS_BLE_EVENT_REPLIED,          /* link, value handle, token: the deferred response was queued */
    SS_BLE_EVENT_PASSKEY_DISPLAY,  /* token and passkey, displayed as six digits with leading zeros */
    SS_BLE_EVENT_PASSKEY_REQUEST,  /* token, answered with the passkey entered by the user */
    SS_BLE_EVENT_NUMERIC_COMPARE,  /* token and passkey, answered after the user compares both displays */
    SS_BLE_EVENT_ENCRYPTED,        /* status; security reached, restored when a stored key was used, address: its peer's */
    SS_BLE_EVENT_BONDED,           /* status, bond record in data on success; address: the peer's identity, on success and
                                    * for SS_BLE_BOND_EXISTS, which names the key to forget before the peer can pair */
    SS_BLE_EVENT_TRANSPORT,        /* link, current struct ss_ble_transport in data */
    SS_BLE_EVENT_PARAM_UPDATE_DONE, /* link, status, applied params, method in offset and method result in event_type */
};
/* Connection parameters in the controller's units: interval 1.25 ms, latency in connection events, supervision timeout
 * 10 ms. A request gives the interval range; an event reports the interval in both fields. */
struct ss_ble_params { uint16_t interval_min, interval_max, latency, supervision; };
enum { SS_BLE_DATA_LENGTH = 1u, SS_BLE_PHY_2M = 2u };
enum { SS_BLE_TRANSPORT_UNAVAILABLE = 0x100, SS_BLE_TRANSPORT_PENDING, SS_BLE_TRANSPORT_TIMEOUT };
/* Core Vol 6 Part B 4.5.10. Times are in microseconds. */
struct ss_ble_data_length { uint16_t tx_octets, tx_us, rx_octets, rx_us; };
/* The controller supplies the current properties. A data length status of
 * zero means the command was accepted. A later Data Length Change reports
 * the applied limits. PHY status of zero reports a completed PHY procedure.
 * Other statuses are HCI errors or SS_BLE_TRANSPORT_* values above. */
struct ss_ble_transport {
    struct ss_ble_data_length length, maximum;
    uint16_t peer_status, length_status, phy_status;
    uint8_t tx_phy, rx_phy;  /* HCI values 1 = LE 1M, 2 = LE 2M, 3 = LE Coded. */
    uint8_t local_features, peer_features; /* SS_BLE_DATA_LENGTH and SS_BLE_PHY_2M. */
};
struct ss_ble_event {
    uint8_t type, link, address_type, event_type;
    int8_t rssi;
    uint8_t uuid_length;          /* 2 or 16; 0 without a UUID */
    uint8_t properties;           /* a characteristic's properties (Vol 3 Part G 3.3.1.1) */
    uint8_t security, restored;   /* ENCRYPTED; notifications and indications carry security at receipt */
    uint8_t address[6];
    uint16_t status, handle, end_handle, value_handle, mtu, length;
    uint32_t dropped;             /* SCAN_REPORT, SCAN_DONE: advertising reports dropped since the previous one;
                                   * NOTIFICATION: the link's notifications and ATT commands dropped since the
                                   * previous NOTIFICATION event was queued */
    struct ss_ble_params params;
    uint8_t uuid[16];             /* little-endian, as ATT carries it */
    uint8_t data[SS_BLE_DATA_MAX];
    uint16_t offset;
    uint32_t token; /* On connection, parameter and transport updates, the link timing generation. */
    uint32_t passkey;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    /* Raw HCI LE Connection Complete interval in 1.25 ms units and peripheral
     * latency. Set on CONNECTED in the alignment space before received_ticks. */
    uint16_t initial_interval, initial_latency;
    /* Physical counter after framing the final HCI packet which caused this
     * scan report or ATT receive event. Zero for other events. */
    uint64_t received_ticks;
#endif
};

#define SS_BLE_ADV_DATA_MAX 31u
struct ss_ble_advertising {
    uint16_t interval_min, interval_max;  /* 0.625 ms units, 0x0020 to 0x4000 */
    uint8_t connectable, length, scan_length;
    uint8_t data[SS_BLE_ADV_DATA_MAX], scan_response[SS_BLE_ADV_DATA_MAX];
};
/* One legacy procedure. A connectable procedure ends after accepting one connection. */
int ss_ble_advertise(const struct ss_ble_advertising *advertising);
int ss_ble_advertise_stop(void);

enum ss_ble_attribute_kind { SS_BLE_PRIMARY = 1, SS_BLE_CHARACTERISTIC, SS_BLE_VALUE, SS_BLE_CCC,
                             SS_BLE_DESCRIPTOR };
enum ss_ble_security_level { SS_BLE_OPEN, SS_BLE_ENCRYPTED, SS_BLE_AUTHENTICATED };
enum ss_ble_io {
    SS_BLE_DISPLAY_ONLY, SS_BLE_DISPLAY_YES_NO, SS_BLE_KEYBOARD_ONLY,
    SS_BLE_NO_INPUT_NO_OUTPUT, SS_BLE_KEYBOARD_DISPLAY,
};
#define SS_BLE_SECURITY_HCI 0x200u /* added to a controller error status */
#define SS_BLE_BOND_FULL 0x101u
#define SS_BLE_BOND_EXISTS 0x102u /* A saved identity can only be replaced after proving its current key. */
struct ss_ble_bond {
    uint8_t address_type, address[6], level, has_irk;
    uint8_t ltk[16], irk[16];
};
struct ss_ble_bond_record {
    struct ss_ble_bond bond;
    uint16_t ccc_handle;  /* zero for new keys, otherwise the CCC descriptor handle */
    uint8_t ccc_bits;
};
/* Starts pairing or reuses a sufficient stored LTK. A peripheral sends a Security Request.
 * Completion is ENCRYPTED, or DISCONNECTED if the link closes in flight. */
int ss_ble_secure(unsigned link, enum ss_ble_security_level level);
int ss_ble_security_reply(unsigned link, uint32_t token, int accept, uint32_t passkey);
/* Whether a peripheral accepts a peer's Pairing Request, as it does until told otherwise. A peer that is refused receives
 * Pairing Not Supported before any key is made, and the link's ENCRYPTED event has status 0x05. A stored key still
 * encrypts. It applies to the next request on every link. Returns 1, or -1 before the controller is ready. */
int ss_ble_pairable(int accept);
/* Manage cached keys before connecting or advertising. Import returns 1 for an applied record,
 * 0 when the declared table is full, or -1 for invalid input or state. */
int ss_ble_bonds_clear(void);
int ss_ble_bond_import(const struct ss_ble_bond_record *record);
/* Forget the saved key of one peer, by its identity address, while other links stay up (ss_ble_bonds_clear needs none).
 * The radio owner erases it between its passes over the links and the call waits for that: 1 forgotten, 0 no saved key has
 * that identity, -1 refused: the controller is not ready, no security is declared, a request of another task is under way, or
 * a link to that peer is open (disconnect it first; its key may be in use). The call changes the cached table only; a file the
 * application keeps of the bonds is the application's to rewrite. */
int ss_ble_bond_remove(unsigned address_type, const uint8_t address[6]);
/* The version-1 file codec for callers that serialize file access through a volume owner.
 * Decode yields 1 for an LE record, 0 for a Classic record, or -EBADMSG for invalid bytes. */
void ss_ble_bond_encode(const struct ss_ble_bond_record *, uint8_t bytes[SS_BOND_FILE_RECORD_BYTES]);
int ss_ble_bond_decode(struct ss_ble_bond_record *, const uint8_t bytes[SS_BOND_FILE_RECORD_BYTES]);
enum ss_ble_properties {
    SS_BLE_PROP_READ = 0x02, SS_BLE_PROP_WRITE_COMMAND = 0x04, SS_BLE_PROP_WRITE = 0x08,
    SS_BLE_PROP_NOTIFY = 0x10, SS_BLE_PROP_INDICATE = 0x20,
};
/* Handles are table indices plus one. A characteristic declaration immediately precedes its value.
 * A value with notify or indicate immediately precedes its CCC. Supply a GAP primary service for
 * a peripheral. UUIDs on primary and value entries are 2 or 16 octets in ATT byte order.
 * Descriptors follow the value they describe, after its CCC: a UUID, a read_security and a stored value that peers read and
 * none writes, such as the Report Reference (0x2908) of a HID report.
 * A stored value has capacity bytes at data and a mutable length initialized by the application.
 * The service owns data and length after startup. A deferred value has no data or length. */
struct ss_ble_attribute {
    uint8_t kind, uuid_length, properties, read_security, write_security, deferred;
    uint8_t uuid[16];
    uint16_t capacity;
    uint16_t *length;
    uint8_t *data;
};
int ss_ble_gatt_set(uint16_t handle, const void *data, uint16_t length);
/* Reply with the current value starting at the event offset, or an ATT error status. A successful
 * write reply carries no data. The token identifies the request even after a link number is reused. */
int ss_ble_gatt_reply(unsigned link, uint32_t token, uint8_t status, const void *data, uint16_t length);
int ss_ble_notify(unsigned link, uint16_t handle, const void *data, uint16_t length);
int ss_ble_indicate(unsigned link, uint16_t handle, const void *data, uint16_t length);

/* A scan: passive or active, the interval and window in 0.625 ms units (4 to 0x4000, window <= interval), and the
 * duration. Filters, applied before a report is queued: unique (each advertiser once, keyed on address and address type
 * as Vol 6 Part B 4.4.3.5 defines a duplicate, and a scan response once more), a service UUID that the advertising data
 * must list (uuid_length 2 or 16), an address (match_address), and a lowest RSSI. A unique scan uses the declaration's
 * scan_unique table; once it is full, reports of further advertisers are queued without the filter. A scan ends with
 * SCAN_DONE, after duration_ms or ss_ble_scan_stop. No connection attempt runs during a scan. */
struct ss_ble_scan {
    uint8_t active, unique, uuid_length, match_address, address_type;
    int8_t min_rssi;              /* -128: no lower bound */
    uint8_t address[6];
    uint16_t interval, window;
    uint32_t duration_ms;
    uint8_t uuid[16];
};
int ss_ble_scan(const struct ss_ble_scan *scan);
int ss_ble_scan_stop(void);

/* Connect as central to an advertiser: address_type 0 public or 1 random. params NULL takes Linux's defaults (interval
 * 30 to 50 ms, latency 0, supervision 420 ms). *link receives the link number. Without a connection by timeout_ms the
 * attempt is cancelled and CONNECTED reports status 0x02 (Unknown Connection Identifier). One attempt at a time, and
 * none during a scan. CONNECTED follows the ATT_MTU exchange and reports the ATT_MTU agreed. A link number is free
 * again once its CONNECTED with a nonzero status or its DISCONNECTED is taken. */
int ss_ble_connect(uint8_t address_type, const uint8_t address[6], const struct ss_ble_params *params,
                   uint32_t timeout_ms, unsigned *link);
/* Disconnect with reason 0x13 (remote user terminated connection), or cancel an attempt; DISCONNECTED follows. */
int ss_ble_disconnect(unsigned link);
/* Answer a PARAM_REQUEST: accept with the parameters to use (NULL: the peer's), or reject. A request left unanswered
 * ends the link once the peer's procedure times out (40 s, Vol 6 Part B 5.2). */
int ss_ble_param_reply(unsigned link, int accept, const struct ss_ble_params *params);
/* Change the parameters of an open link. A successful post
 * completes with PARAM_UPDATE_DONE, or DISCONNECTED if the link closes.
 * The result reports applied parameters and an HCI status, or this timeout
 * if the owner observes no result before timeout_ms. If an update has been
 * sent, the link closes after the timeout event.
 * The offset field identifies the method. The event_type is its HCI command
 * status or LE signalling result, with 0xff when neither was observed. */
#define SS_BLE_PARAM_UPDATE_TIMEOUT 0x100u
enum ss_ble_param_update_method { SS_BLE_PARAM_UPDATE_HCI = 1, SS_BLE_PARAM_UPDATE_L2CAP };
int ss_ble_update_params(unsigned link, const struct ss_ble_params *params, uint32_t timeout_ms);

/* One GATT client operation on a link at a time (ATT allows one outstanding request per bearer, Vol 3 Part F 3.3.2).
 * Results arrive as GATT_* events and the operation ends with GATT_DONE. Discovery covers start..end; a discovery that
 * finds nothing more ends with status 0. READ reads a value of up to 512 bytes, with Read Blob after a full first
 * response. READ_BY_UUID reads the values of the characteristics with uuid in start..end. WRITE writes up to mtu - 3
 * bytes and waits for the Write Response; WRITE_COMMAND does not wait and ends once sent. Subscribing is a WRITE of
 * 0x0001 (notifications) or 0x0002 (indications) to the Client Characteristic Configuration descriptor (UUID 0x2902)
 * that DISCOVER_DESCRIPTORS finds. A request without a response in 30 s ends ATT on the link (Vol 3 Part F 3.3.3),
 * which the service then disconnects. */
enum ss_ble_gatt_kind {
    SS_BLE_DISCOVER_SERVICES = 1,  /* primary services, all or those with uuid */
    SS_BLE_DISCOVER_CHARACTERISTICS,
    SS_BLE_DISCOVER_DESCRIPTORS,
    SS_BLE_READ,
    SS_BLE_READ_BY_UUID,
    SS_BLE_WRITE,
    SS_BLE_WRITE_COMMAND,
};
struct ss_ble_gatt_op {
    uint8_t kind, uuid_length;
    uint16_t start, end, handle, length;
    uint8_t uuid[16];
    const uint8_t *data;
};
int ss_ble_gatt(unsigned link, const struct ss_ble_gatt_op *op);

/* Signal local work to the single LE reader from an application task.
 * Signals coalesce and survive a signal just before the reader waits.
 * Store the work in application memory before calling. No event slot is used. */
void ss_ble_event_wake(void);
enum { SS_BLE_WAKE_LOCAL = 2 };
/* The first task to wait or read after LE declaration owns the queue across controller restarts.
 * Wait until an absolute deadline in microseconds as for ss_wait_until. Return 1 with the event
 * still queued, SS_BLE_WAKE_LOCAL for local work, 0 on timeout or -1 for another reader,
 * failure or observed shutdown. Check both work sources after each wake.
 * Use finite deadlines to stop a worker. Finishing main does not wake it. */
int ss_ble_event_wait_until(uint64_t until_us);
/* Copy and remove the oldest event. Return 1 on success or 0 if empty or called by another task. */
int ss_ble_event(struct ss_ble_event *event);

#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
enum ss_bluetooth_measure_path {
    SS_BT_MEASURE_FIFO,
    SS_BT_MEASURE_HCI_EVENT,
    SS_BT_MEASURE_HCI_ACL,
    SS_BT_MEASURE_OWNER_EVENT,
    SS_BT_MEASURE_OWNER_ACL,
    SS_BT_MEASURE_PATHS
};
struct ss_bluetooth_measure_span {
    uint64_t count, interrupted;      /* all samples and those excluded from time totals */
    uint64_t cpu_ticks, max_ticks;    /* 24 MHz architectural counter ticks */
};
struct ss_bluetooth_measurement {
    uint32_t core, baud;
    uint64_t uart_interrupts, rx_bytes, tx_bytes;
    uint64_t hci_events, acl_packets, acl_payload_bytes;
    struct ss_bluetooth_measure_span path[SS_BT_MEASURE_PATHS];
};
/* Try to copy one consistent radio owner snapshot. Returns 1 on success or
 * 0 when unavailable or an update overlaps the copy. */
int ss_bluetooth_measurement(struct ss_bluetooth_measurement *result);
/* Measurement image only. Fail dispatch of the next successful LE scan disable completion. */
void ss_ble_fail_scan_disable_once(void);
/* Use the controller's empty Filter Accept List for the next scan.
 * Optionally hide HCI credits from its enable request until timeout.
 * Return whether the previous scan hid an available credit. */
int ss_ble_measure_filtered_scan(unsigned withhold_enable_credit);
struct ss_ble_tx_pacing {
    uint32_t nocp_events, nocp_packets;
    uint32_t credit_stalls, slot_stalls;
};
int ss_ble_tx_pacing(struct ss_ble_tx_pacing *result);
#endif

/* --- declaration ------------------------------------------------------------------------------------------------- */
/* Per-link storage: the service's link state (SS_BLE_LINK_STATE bytes), the receive store and the transmit frames.
 * The store holds one PDU of each of six kinds that the protocol limits to one outstanding and one more, each at most
 * P + 4 bytes for P the larger of att_mtu and 65 (the Security Manager's longest PDU). Transmit uses four ATT frames
 * (three pipelined client/notify slots and one reserved server response/confirm slot), two 32-byte signalling frames
 * and one 69-byte SMP frame. */
#define SS_BLE_LINK_STATE 3216u
#define SS_BLE_PDU(att_mtu) ((att_mtu) > 65u ? (att_mtu) : 65u)
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
#define SS_BLE_RX_TIMESTAMP_BYTES 8u
#else
#define SS_BLE_RX_TIMESTAMP_BYTES 0u
#endif
#define SS_BLE_RX_BYTES(att_mtu) ((SS_BLE_PDU(att_mtu) + 4u) * 7u)
#define SS_BLE_LINK_BYTES(links, att_mtu)                                                                        \
    ((SS_BLE_LINK_STATE + SS_BLE_RX_BYTES(att_mtu) + SS_BLE_RX_BYTES(att_mtu) / 4u * SS_BLE_RX_TIMESTAMP_BYTES +   \
      4u * ((att_mtu) + 4u) + 64u + 69u + 15u) & ~15u)
struct ss_ble {
    uint32_t roles, links, events, scan_unique, att_mtu, link_bytes;
    void *link_storage;                   /* links x link_bytes, 16-byte aligned */
    struct ss_ble_event *event_storage;   /* events + SS_BLE_LINK_EVENTS x links + 1 entries */
    uint64_t *unique_storage;             /* scan_unique entries */
    const struct ss_ble_attribute *attributes;
    uint32_t attribute_count;
    uint8_t *ccc_storage;                /* links x attribute_count bytes */
    uint32_t security, io, bonds;
    struct ss_ble_bond *bond_storage;    /* bonds entries */
    uint8_t *bond_ccc;                   /* bonds x attribute_count bytes */
    void *security_storage;             /* links x SS_BLE_SECURITY_BYTES bytes */
};
/* Weak in the OS: an image whose application declares nothing has no LE service. */
extern const struct ss_ble ss_ble;
/* Define ss_bluetooth_runtime_declaration to 1 to defer Bluetooth startup
 * until the main task selects an LE declaration, a Classic one or both.
 * Their storage must stay live until the OS stops. Returns 1 on selection
 * or -1 on refusal. */
extern const unsigned ss_bluetooth_runtime_declaration;
struct ss_bluetooth_classic;
int ss_bluetooth_declare(const struct ss_ble *le, const struct ss_bluetooth_classic *classic);
#define SS_BLE_STORAGE(roles_, links_, events_, scan_unique_, att_mtu_, security_)                             \
    static _Alignas(16) uint8_t ss_ble_link_storage_[(links_)][SS_BLE_LINK_BYTES((links_), (att_mtu_))];       \
    static struct ss_ble_event ss_ble_event_storage_[(events_) + SS_BLE_LINK_EVENTS * (links_) + 1u +          \
                                                     (((roles_) & SS_BLE_PERIPHERAL) ? 2u : 0u) +             \
                                                     ((security_) * SS_BLE_SECURITY_EVENTS * (links_))];      \
    static uint64_t ss_ble_unique_storage_[(scan_unique_) ? (scan_unique_) : 1u]
#define SS_BLE_DECLARATION(roles_, links_, events_, scan_unique_, att_mtu_, attrs_, count_, ccc_,                \
                           security_, io_, bonds_, keys_, saved_ccc_, state_)                                  \
    SS_BLE_DECLARATION_NAMED(ss_ble, roles_, links_, events_, scan_unique_, att_mtu_, attrs_, count_, ccc_,     \
                             security_, io_, bonds_, keys_, saved_ccc_, state_)
#define SS_BLE_DECLARATION_NAMED(name_, roles_, links_, events_, scan_unique_, att_mtu_, attrs_, count_, ccc_,   \
                                 security_, io_, bonds_, keys_, saved_ccc_, state_)                                \
    const struct ss_ble name_ = {(roles_), (links_), (events_), (scan_unique_), (att_mtu_),                    \
                                  SS_BLE_LINK_BYTES((links_), (att_mtu_)), ss_ble_link_storage_,                \
                                  ss_ble_event_storage_, ss_ble_unique_storage_, (attrs_), (count_), (ccc_),  \
                                  (security_), (io_), (bonds_), (keys_), (saved_ccc_), (state_)}
#define SS_BLE_DECLARE(roles_, links_, events_, scan_unique_, att_mtu_) \
    SS_BLE_DECLARE_NAMED(ss_ble, roles_, links_, events_, scan_unique_, att_mtu_)
#define SS_BLE_DECLARE_NAMED(name_, roles_, links_, events_, scan_unique_, att_mtu_)                                        \
    SS_BLE_STORAGE(roles_, links_, events_, scan_unique_, att_mtu_, 0);                                       \
    SS_BLE_DECLARATION_NAMED(name_, roles_, links_, events_, scan_unique_, att_mtu_, NULL, 0, NULL, 0, 0, 0, NULL, NULL, NULL)
#define SS_BLE_DECLARE_SERVER(roles_, links_, events_, scan_unique_, att_mtu_, attrs_)                         \
    SS_BLE_STORAGE(roles_, links_, events_, scan_unique_, att_mtu_, 0);                                       \
    static uint8_t ss_ble_ccc_storage_[(links_) * (sizeof(attrs_) / sizeof((attrs_)[0]))];                    \
    SS_BLE_DECLARATION(roles_, links_, events_, scan_unique_, att_mtu_, (attrs_),                             \
                       sizeof(attrs_) / sizeof((attrs_)[0]), ss_ble_ccc_storage_, 0, 0, 0, NULL, NULL, NULL)
#define SS_BLE_SECURITY_BYTES 544u
#define SS_BLE_SECURITY_STORAGE(links_, bonds_)                                                             \
    static _Alignas(16) uint8_t ss_ble_security_storage_[(links_)][SS_BLE_SECURITY_BYTES];                   \
    static struct ss_ble_bond ss_ble_bonds_[(bonds_) ? (bonds_) : 1u]
#define SS_BLE_DECLARE_SECURE(roles_, links_, events_, scan_unique_, att_mtu_, io_, bonds_)                    \
    SS_BLE_STORAGE(roles_, links_, events_, scan_unique_, att_mtu_, 1);                                      \
    SS_BLE_SECURITY_STORAGE(links_, bonds_);                                                                \
    SS_BLE_DECLARATION(roles_, links_, events_, scan_unique_, att_mtu_, NULL, 0, NULL,                         \
                       1, io_, bonds_, ss_ble_bonds_, NULL, ss_ble_security_storage_)
#define SS_BLE_DECLARE_SECURE_SERVER(roles_, links_, events_, scan_unique_, att_mtu_, attrs_, io_, bonds_) \
    SS_BLE_DECLARE_SECURE_SERVER_NAMED(ss_ble, roles_, links_, events_, scan_unique_, att_mtu_, attrs_, io_, bonds_)
#define SS_BLE_DECLARE_SECURE_SERVER_NAMED(name_, roles_, links_, events_, scan_unique_, att_mtu_, attrs_, io_, bonds_)     \
    SS_BLE_STORAGE(roles_, links_, events_, scan_unique_, att_mtu_, 1);                                      \
    SS_BLE_SECURITY_STORAGE(links_, bonds_);                                                                \
    static uint8_t ss_ble_ccc_storage_[(links_) * (sizeof(attrs_) / sizeof((attrs_)[0]))];                    \
    static uint8_t ss_ble_bond_ccc_[((bonds_) ? (bonds_) : 1u) * (sizeof(attrs_) / sizeof((attrs_)[0]))];       \
    SS_BLE_DECLARATION_NAMED(name_, roles_, links_, events_, scan_unique_, att_mtu_, (attrs_),                              \
                       sizeof(attrs_) / sizeof((attrs_)[0]), ss_ble_ccc_storage_, 1, io_, bonds_,             \
                       ss_ble_bonds_, ss_ble_bond_ccc_, ss_ble_security_storage_)

#ifdef __cplusplus
}
#endif

#endif
