#ifndef SUNSTONE_BT_ACL_H
#define SUNSTONE_BT_ACL_H
#include "bt_hci.h"
/* Core 5.4 Vol 4 Part E 5.4.2: connection handles 0x0000 through 0x0eff. */
#define BT_CLASSIC_HANDLES 0x0f00u
#define BT_ACL_TX_SLOTS 16u
/* Outbound and admitted attempts keep their slot, address and handle until the
 * caller retires the closed link (bt_acl_retire); only then may the peer connect
 * again or the controller's handle name a new link. Only the same peer may
 * retake a slot whose attempt closed before any handle existed, under a fresh
 * generation. A rejected unknown peer's slot is freed once its failed
 * Connection Complete is matched. */
enum bt_acl_link_state { BT_ACL_UNUSED, BT_ACL_CONNECT_QUEUED,
    BT_ACL_CONNECT_STATUS, BT_ACL_CONNECTING, BT_ACL_CONNECTED,
    BT_ACL_DISCONNECT_QUEUED, BT_ACL_DISCONNECT_STATUS, BT_ACL_DISCONNECTING,
    BT_ACL_CLOSED, BT_ACL_WAIT_REQUEST, BT_ACL_ACCEPT_QUEUED,
    BT_ACL_ACCEPT_STATUS, BT_ACL_ACCEPTING, BT_ACL_REJECT_QUEUED,
    BT_ACL_REJECT_STATUS, BT_ACL_REJECTING, BT_ACL_CANCEL_QUEUED,
    BT_ACL_CANCEL_STATUS, BT_ACL_CANCELLING };
enum bt_acl_tx_state { BT_ACL_TX_FREE, BT_ACL_QUEUED, BT_ACL_PARTIAL,
    BT_ACL_SENT, BT_ACL_CREDIT_RETIRED, BT_ACL_FLUSHED, BT_ACL_NOT_SENT };
struct bt_acl_peer { uint8_t address[6], page_scan_mode, role_switch; uint16_t clock_offset; };
struct bt_acl_link {
    struct bt_acl_peer peer;
    uint64_t generation, deadline, command_tag, acknowledgement, request_serial;
    uint16_t handle;
    uint8_t status, reason, encryption, class_of_device[3];
    unsigned flush_seen, incoming, handle_valid;
    unsigned cancel_event;
    unsigned lost;   /* Disconnection Complete came before the status of our own Disconnect */
    enum bt_acl_link_state state;
};
struct bt_acl_packet {
    const uint8_t *bytes;
    size_t length;
    uint64_t serial, link_generation, deadline;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    uint64_t submit_us, sent_us;
#endif
    uint16_t handle_flags;
    unsigned uncertain;
    enum bt_acl_tx_state state;
};
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
/* Measurement-build Classic BR/EDR link and NOCP diagnostics. Carries no
 * Bluetooth addresses or peer names. Status bytes hold 0xff when unsupported
 * or not queried, 0xfe on soft timeout, else the controller's HCI status. */
struct bt_acl_tx_diag {
    uint64_t nocp_prev_us, nocp_gap_min_us, nocp_gap_max_us, nocp_gap_sum_us;
    uint64_t submit_to_nocp_min_us, submit_to_nocp_max_us, submit_to_nocp_sum_us;
    uint64_t sent_to_nocp_min_us, sent_to_nocp_max_us, sent_to_nocp_sum_us;
    uint64_t cmd_tag, event_deadline;
    uint32_t nocp_events, nocp_packets, nocp_max_batch, nocp_gap_count, tx_samples;
    uint32_t max_slots_events, pkt_type_events, role_change_events, mode_change_events;
    uint32_t nocp_gap_hist[8], submit_to_nocp_hist[8], sent_to_nocp_hist[8];
    uint16_t requested_packet_types, pkt_type_last, failed_contact_counter, mode_interval;
    uint16_t cmd_opcode;
    uint8_t local_features[8], remote_features[8];
    uint8_t remote_ext_features0[8], remote_ext_features1[8];
    uint8_t max_slots_min, max_slots_last, pkt_type_status, role, role_last, mode_last;
    uint8_t link_quality, remote_ext_max_page;
    int8_t rssi, tx_power_current, tx_power_max;
    uint8_t status_link_quality, status_failed_contact, status_rssi;
    uint8_t status_tx_power_cur, status_tx_power_max, status_role;
    uint8_t status_remote_features, status_remote_ext0, status_remote_ext1;
    uint8_t stream_active, step, active_cmd, waiting_event, done;
};
#endif
enum bt_acl_state { BT_ACL_OFF, BT_ACL_ACTIVE, BT_ACL_FAULT };
/* One static synchronous protocol owner shares unmaskable controller events.
 * Every callback is bounded, non-reentrant and runs on the stack owner task.
 * prepare observes final UART acceptance before event/credit dispatch.
 * owns includes retired handles. validate_credits is read-only; commit_credits
 * cannot fail and changes only this owner's entries in the already validated
 * whole packet. event returns0 retained/unrelated,1 consumed,-1 fault.
 * disconnect validates first; commit cannot fail or invoke other stack steps.
 * Immutable table/context/backing outlive the controller generation. */
struct bt_acl_synchronous_ops {
    int (*prepare)(void *);
    int (*acknowledgement_pending)(void *);
    int (*owns)(void *,uint16_t);
    int (*validate_credits)(void *,const uint8_t *entries,unsigned count);
    void (*commit_credits)(void *,const uint8_t *entries,unsigned count);
    int (*validate_disconnect)(void *,const struct bt_h4_record *);
    void (*commit_disconnect)(void *,const struct bt_h4_record *);
    int (*event)(void *,const struct bt_h4_record *);
};
/* Security events share this same serialized HCI owner. Callbacks cannot
 * advance lower transport or submit a command; they copy/validate records.
 * Exact0 leaves an unrelated event for existing ACL/SCO classification. */
struct bt_acl_security_ops {
    int (*prepare)(void *);
    int (*event)(void *,const struct bt_h4_record *);
};
/* An LE host on the same controller. Commands, the transmit slot and the
 * event stream are shared; packet credits are not, because the controller
 * gives LE buffers of its own. prepare observes final UART acceptance, as for
 * the other owners. take sees every record before the Classic owners:1 LE's
 * and finished with,0 not LE's, or a credit report that may also have Classic
 * entries,-1 fault. owns names LE's live handles: the controller may give one
 * the number of a Classic or audio link that has ended and is not retired. */
struct bt_acl_le_ops {
    void (*prepare)(void *);
    int (*take)(void *,const struct bt_h4_record *);
    int (*owns)(void *,uint16_t);
};
enum bt_acl_fault_stage { BT_ACL_FAULT_NONE,
    BT_ACL_FAULT_SECURITY_BEFORE_HCI, BT_ACL_FAULT_SYNC_BEFORE_HCI, BT_ACL_FAULT_HCI_STEP,
    BT_ACL_FAULT_SECURITY_AFTER_HCI, BT_ACL_FAULT_SYNC_AFTER_HCI, BT_ACL_FAULT_DISPATCH,
    BT_ACL_FAULT_LINK_COMMAND, BT_ACL_FAULT_TRANSMIT };
struct bt_acl {
    struct bt_hci *hci;
    const void *l2cap_owner;
    const struct bt_acl_synchronous_ops *synchronous;
    const struct bt_acl_security_ops *security;
    const struct bt_acl_le_ops *le;
    void *le_context;
    void *security_context;
    void *synchronous_context;
    struct bt_acl_link *links;
    unsigned link_count, synchronous_links, le_links;
    struct bt_acl_packet packets[BT_ACL_TX_SLOTS];
    uint64_t next_link, next_packet, seen_record, incoming_timeout_us;
    uint64_t fault_record; /* Record whose dispatch failed, if any. */
    enum bt_acl_fault_stage fault_stage;
    unsigned capacity, credits, mtu, active_tx, command_link;
    uint64_t return_deadline;
    unsigned admission_closed, stopping;
    enum bt_acl_state state;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    struct bt_acl_tx_diag diag;
#endif
};
/* One serialized task exclusively owns this object and the IDENTIFIED HCI
 * worker. Init requires a fresh bootstrap or completed incoming configuration,
 * no earlier external command/ACL owner and packet-based controller flow control.
 * The configured path retains staged, partial and owned incoming RX through
 * handoff. The ordinary bootstrap path requires all RX storage free. HCI keeps
 * the exact ACL owner address; a duplicate or copied owner is refused.
 * Objects and immutable borrowed payloads must be disjoint from UART, HCI, RX
 * storage and each other. Keep all backing alive on FAULT. Public structure
 * fields are read-only to callers. Exact1 success,0 capacity/busy,-1 refusal. */
int bt_acl_init(struct bt_acl *, struct bt_hci *, struct bt_acl_link *, unsigned link_count);
/* Install once after configured audio support, before any synchronous handle.
 * Existing ACL links may remain. Exact owner identity is retained on fault. */
int bt_acl_security_register(struct bt_acl *,const struct bt_acl_security_ops *,void *context);
int bt_acl_synchronous_register(struct bt_acl *,const struct bt_acl_synchronous_ops *,void *context,unsigned links);
/* Install once, before the LE host sends its first command. */
int bt_acl_le_register(struct bt_acl *,const struct bt_acl_le_ops *,void *context,unsigned links);
/* For an owner that steps HCI itself (inquiry): one record to the LE host,
 * as the ACL step does. 1 taken,0 left,-1 fault; the caller releases it. */
void bt_acl_le_prepare(struct bt_acl *);
int bt_acl_le_take(struct bt_acl *,const struct bt_h4_record *);
/* Nonzero Bluetooth peer address; known page-scan mode0..2 and clock offset
 * supplied by a trusted discovery/configuration owner. Requests DM1 only.
 * A peer whose earlier attempt closed without a handle retakes that slot.
 * Output pointers must be disjoint from every owned object and buffer. */
int bt_acl_connect(struct bt_acl *, const struct bt_acl_peer *, uint64_t deadline,
                   uint64_t *link_generation);
/* Enable incoming ACL handling once, before any attempt, after successful
 * bt_hci_configure_incoming. Its exact read-back controller timeout must exceed
 * authenticated receive latency plus response_timeout_us. The scheduling
 * authority is checked again here and on every HCI step. Preserved incoming
 * records are allowed: enable and reserve permitted peers before first ACL poll.
 * This scalar bounds classification through terminal completion; it is not a
 * controller setting. Unknown peers are rejected with reason0x0e; with no free
 * slot they get no reply and the controller's accept timeout refuses them. A
 * page from a reserved-elsewhere or ended peer gets no reply; uncertain command
 * outcomes retain a fault. */
int bt_acl_incoming(struct bt_acl *, uint64_t response_timeout_us);
/* Reserve one copied peer address and a generation for incoming connection
 * admission. This permits baseband connection only: the address and received
 * class are unauthenticated. Real pairing/key/encryption and PSM/service policy
 * remain mandatory at their owners. The absolute bound includes waiting for
 * Request and terminal completion. No automatic expiry/reuse or cancellation;
 * the caller may reserve the peer again after an attempt closed without a
 * handle. A matched request sends Accept with role1 (remain peripheral). */
int bt_acl_listen(struct bt_acl *, const uint8_t address[6], uint64_t deadline,
                  uint64_t *link_generation);
/* Free the slot of a CLOSED link, or of a reservation whose request has not
 * arrived, so the peer may connect again under a fresh generation and the
 * controller may give the old handle to a new link: its matched Disconnection
 * Complete ended that handle (Core 5.4 Vol 4 Part E 7.7.5). The caller first
 * retires every upper object naming the generation; packets of the link must be
 * released. Exact1 retired,0 packets still held,-1 refusal. */
int bt_acl_retire(struct bt_acl *, uint64_t link_generation);
/* Only reason0x13 (local user termination) is currently emitted. */
int bt_acl_disconnect(struct bt_acl *, uint64_t link_generation, uint64_t deadline);
/* Cancel one pending outgoing attempt without stopping controller admission. */
int bt_acl_cancel(struct bt_acl *, uint64_t link_generation, uint64_t deadline);
/* Close connection/listen admission while permitting upper-layer close data.
 * Unsent attempts close locally; received requests are rejected. Stop follows
 * upper-layer closure and also closes data admission, cancels accepted outgoing
 * attempts and disconnects every established link. No I/O in either request;
 * existing step owns progress. Deadlines only shorten. Exact1 accepted,-1 fault.
 * Quiescent returns1 only after every link and packet is terminal and no command
 * or frame is borrowed; terminal packet results still require caller release.
 * It returns0 pending,-1 fault, and does not certify SCO/security retirement. */
int bt_acl_close_admission(struct bt_acl *,uint64_t deadline);
int bt_acl_stop(struct bt_acl *,uint64_t deadline);
int bt_acl_quiescent(const struct bt_acl *);
/* One already-fragmented unicast ACL payload, PB1 continuation or PB2 start.
 * No L2CAP framing/security is supplied. Caller must retain immutable bytes
 * until an explicit terminal-result release, even after UART acceptance. */
int bt_acl_submit(struct bt_acl *, uint64_t link_generation, unsigned pb,
                  const uint8_t *, size_t, uint64_t deadline, uint64_t *serial);
/* One HCI step, at most one retained record processed, one new command/frame
 * admitted. budget1..64 bounds each UART direction and parser. Deadlines are
 * absolute microseconds in UART clock. Timeout/fault retains every owner. */
int bt_acl_step(struct bt_acl *, unsigned budget, uint64_t deadline);
const struct bt_acl_packet *bt_acl_result(const struct bt_acl *);
int bt_acl_release(struct bt_acl *, uint64_t serial);
/* Only already-classified records are exposed. ACL RX remains a raw HCI packet;
 * match its handle against links[] to find the immutable generation. Validated
 * informational and vendor events, unmatched command events, unclaimed remote
 * features, failed completions and unanswered requests are released. Unknown,
 * SCO, ISO and security events are retained for later protocol owners. */
const struct bt_h4_record *bt_acl_receive(const struct bt_acl *);
int bt_acl_receive_release(struct bt_acl *, uint64_t serial);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
void bt_acl_diag_stream(struct bt_acl *, unsigned active);
/* Run bounded non-fatal read-only HCI link queries while the link is connected.
 * Returns 0 while in progress, 1 when done or skipped. Never faults HCI/ACL. */
int bt_acl_diag_poll(struct bt_acl *, uint64_t link_generation, uint64_t deadline);
#endif
#endif
