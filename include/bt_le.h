#ifndef SUNSTONE_BT_LE_H
#define SUNSTONE_BT_LE_H
#include "bt_hci.h"
#include "sunstone_ble.h"
/* LE connections in the central role over an identified HCI worker, and the L2CAP fixed channels each carries (Core 5.4
 * Vol 3 Part A 2.1): ATT (4), LE signalling (5) and the Security Manager (6). The object is the worker's exclusive ACL
 * owner. The owner task calls bt_le_record with every retained record and bt_le_advance after each worker step.
 *
 * Setup reads the LE buffers and sets the LE event mask. Controller-to-host flow control is not used: this controller
 * (AIC8800D80) refuses Host Buffer Size with 0x11 for every parameter set tried, Zephyr's included, though it lists the
 * command (docs/designs/bluetooth-le-api.md, "A full ring"). The controller therefore sends each packet when it has
 * it, and each is copied into its link's receive store at once, so a slow upper layer never stops the UART. The store
 * keeps room for one PDU of each kind the protocol limits to one outstanding at a time, BT_LE_BOUNDED kinds: the
 * response to this host's ATT request, an indication, the peer's ATT request, the confirmation of this host's
 * indication, a Security Manager PDU and an LE signalling PDU. Notifications and ATT commands, which the protocol lets
 * the peer send without limit, enter only beside that room; when the store is full they are skipped with their
 * packets and counted in overflow. A bounded PDU without room, which only a peer outside those limits causes, is
 * counted in dropped.
 *
 * The LE signalling channel's Connection Parameter Update Request and the link layer's LE Remote Connection Parameter
 * Request event both become a pending parameter request, answered with bt_le_param_reply. Any other signalling request
 * gets Command Reject. When security is enabled, SMP goes to the owner independently of backlogged ATT. Otherwise
 * pairing and security requests receive Pairing Not Supported. ATT PDUs retain their arrival order. */
#define BT_LE_CID_ATT 4u
#define BT_LE_CID_SIGNAL 5u
#define BT_LE_CID_SMP 6u
#define BT_LE_ATT_MTU_DEFAULT 23u
#define BT_LE_ATT_MTU_MAX 517u
/* The longest Security Manager PDU, Pairing Public Key (Vol 3 Part H 3.5.6). */
#define BT_LE_SMP_PDU_MAX 65u
#define BT_LE_PDU_MAX(att_mtu) ((att_mtu) > BT_LE_SMP_PDU_MAX ? (att_mtu) : BT_LE_SMP_PDU_MAX)
#define BT_LE_BOUNDED 6u
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
#define BT_LE_RX_TIMESTAMP_BYTES 8u
#else
#define BT_LE_RX_TIMESTAMP_BYTES 0u
#endif
/* The payload budget covers one PDU of each bounded kind and one for
 * notifications, including their 4-byte L2CAP headers. Measure builds
 * also reserve one timestamp per minimum-size PDU. */
#define BT_LE_RX_BYTES(links, att_mtu) ((BT_LE_BOUNDED + 1u) * (BT_LE_PDU_MAX(att_mtu) + 4u))
#define BT_LE_RX_STORAGE_BYTES(links, att_mtu) \
    (BT_LE_RX_BYTES(links, att_mtu) + (BT_LE_RX_BYTES(links, att_mtu) / 4u) * BT_LE_RX_TIMESTAMP_BYTES)
/* Frames waiting to be sent: slot 1 is reserved for the ATT server's response
 * or the client's indication confirmation (Vol 3 Part F 3.3.2); slots 0, 2 and
 * 3 pipeline ATT client requests and server notifications/indications so UART
 * TX stays fed while controller LE ACL credits are available, each up to
 * att_mtu bytes. Signalling and Security Manager replies have separate slots,
 * each at most BT_LE_SMALL_FRAME bytes with the L2CAP header. */
#define BT_LE_TX_LARGE 4u
#define BT_LE_TX_SMALL 2u
#define BT_LE_SMALL_FRAME 32u
#define BT_LE_SMP_FRAME (4u + BT_LE_SMP_PDU_MAX)
#define BT_LE_TX_FRAMES (BT_LE_TX_LARGE + BT_LE_TX_SMALL + 1u)
/* The buffers that follow each struct bt_le_link: its receive store and its large and small transmit frames. */
#define BT_LE_LINK_BUFFERS(links, att_mtu) \
    ((BT_LE_RX_STORAGE_BYTES(links, att_mtu) + BT_LE_TX_LARGE * (4u + (att_mtu)) + BT_LE_TX_SMALL * BT_LE_SMALL_FRAME + \
      BT_LE_SMP_FRAME + 15u) & ~15u)
enum bt_le_state { BT_LE_OFF, BT_LE_SETUP, BT_LE_IDLE, BT_LE_FAULT };
enum bt_le_link_state { BT_LE_FREE, BT_LE_CONNECTING, BT_LE_CANCELLING, BT_LE_CONNECTED, BT_LE_DISCONNECTING,
    BT_LE_CLOSED };
/* Where a pending parameter request came from: the link layer (LE Remote Connection Parameter Request) or the LE
 * signalling channel (Connection Parameter Update Request, with its identifier). */
enum bt_le_request { BT_LE_REQUEST_NONE, BT_LE_REQUEST_LL, BT_LE_REQUEST_L2CAP };
enum bt_le_update { BT_LE_UPDATE_IDLE, BT_LE_UPDATE_QUEUED, BT_LE_UPDATE_COMMAND, BT_LE_UPDATE_WAIT,
    BT_LE_UPDATE_DONE, BT_LE_UPDATE_PEER_COMMAND, BT_LE_UPDATE_PEER_WAIT, BT_LE_UPDATE_L2CAP_QUEUED,
    BT_LE_UPDATE_L2CAP_WAIT };
struct bt_le_params { uint16_t interval_min, interval_max, latency, supervision; };
struct bt_le_frame { uint16_t length, sent; uint8_t *bytes; };
struct bt_le_link {
    enum bt_le_link_state state;
    uint16_t handle, want;
    uint8_t peer_type, peer[6], peripheral, confirmed;
    /* status: the failed connection's or first refused command's HCI status; reason: the disconnection's. */
    uint8_t status, reason;
    uint64_t procedure_by; /* Connection attempt or later parameter update. */
    union {
        struct bt_le_params requested; /* Before opening the link. */
        struct bt_le_params update_result;
    };
    /* Interval (in both interval fields), latency and supervision timeout as LE Connection Complete set them and as
     * they stand. Successful changes set params_changed. */
    struct bt_le_params connected, current;
    uint32_t params_changed, timing_generation;
    uint32_t update_generation;
    uint16_t update_status;
    uint8_t update, update_command_status, update_id, update_method;
    /* A pending request from the peer, and this host's answer. */
    enum bt_le_request request;
    uint8_t request_id;
    struct bt_le_params request_params, reply_params;
    struct ss_ble_transport transport;
    uint64_t transport_by;
    uint8_t transport_step, transport_changed;
    /* Transmission: frames in order of queuing, each sent in packets of at most the controller's LE ACL length;
     * unacked counts this link's packets the controller has not completed. */
    struct bt_le_frame tx[BT_LE_TX_FRAMES];
    unsigned tx_head, tx_tail, large_used, small_used, smp_used, unacked;
    /* Reception: PDUs as [u16 length][u16 cid][bytes]. rx_open is where the complete PDUs end and the incomplete one,
     * if any, starts; undecided marks an incomplete ATT PDU whose opcode has not arrived. skip counts the bytes of a
     * refused PDU still to come. */
    uint8_t *rx, *large, *small, *smp;
    unsigned rx_capacity, rx_used, rx_open, skip, undecided;
    uint8_t security;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    uint16_t rx_timestamps;
    _Static_assert(BT_LE_RX_BYTES(1, BT_LE_ATT_MTU_MAX)/4u <= UINT16_MAX, "receive timestamp count");
#endif
    /* Counts. */
    uint32_t frames_in, frames_out, dropped, overflow, signal_replies, smp_replies;
};
struct bt_le {
    struct bt_hci *hci;
    enum bt_le_state state;
    /* The one command in flight, matched by its tag and opcode, and the link it serves. */
    uint16_t op;
    unsigned setup, awaiting, op_link, security;
    uint64_t tag, command_timeout_us;
    /* The controller's LE ACL buffers, shared by every link. */
    uint16_t acl_length;
    unsigned acl_capacity, acl_credits, att_mtu, pdu_max;
    struct ss_ble_data_length maximum_length;
    uint8_t local_features, usable_features, read_peer_features, peripheral_feature_exchange, phy_events, ll_param_request;
    /* The links: count entries of stride bytes from base, each a struct bt_le_link followed by
     * BT_LE_LINK_BUFFERS(count, att_mtu) bytes. */
    uint8_t *base;
    size_t stride;
    unsigned count, connecting, accepting, next_tx, sending, sending_link;
    uint16_t reject_handle;
    unsigned reject;
    uint64_t reject_by;
    uint32_t unknown;  /* ACL packets and completions for handles no link holds */
    /* The command whose completion ended the session with a fault: its opcode in bits 16 to 31, the event code in bits 8
     * to 15 and the status in bits 0 to 7; 0 when the fault had another cause. */
    uint32_t fault_detail;
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
    uint32_t nocp_events, nocp_packets, credit_stalls;
    uint8_t credit_stalled;
#endif
};
static inline struct bt_le_link *bt_le_link(const struct bt_le *le, unsigned i)
{ return (struct bt_le_link *)(void *)(le->base + (size_t)i * le->stride); }
/* Take the ACL ownership of an identified worker and start setup. links: count entries of stride bytes, each with
 * sizeof(struct bt_le_link) + BT_LE_LINK_BUFFERS(count, att_mtu) bytes, aligned for struct bt_le_link. 1 accepted, -1 refused. */
int bt_le_init(struct bt_le *, struct bt_hci *, uint64_t command_timeout_us, void *links, size_t stride,
               unsigned count, unsigned att_mtu);
/* Connect link i (FREE) to one advertiser: address type 0 public or 1 random. Without LE Connection Complete by deadline
 * the attempt is cancelled and closes with status 0x02. One attempt at a time. 1 accepted, 0 busy, -1 refused. */
int bt_le_connect(struct bt_le *, unsigned i, uint8_t address_type, const uint8_t address[6],
                  const struct bt_le_params *, uint64_t deadline);
/* Reserve a free link for one legacy connectable advertisement. Cancellation releases the reservation. */
int bt_le_accept(struct bt_le *, unsigned i);
void bt_le_accept_cancel(struct bt_le *);
/* Disconnect link i with reason 0x13 (remote user terminated connection), or cancel its attempt. 1 accepted, -1 refused. */
int bt_le_disconnect(struct bt_le *, unsigned i);
/* Answer link i's pending parameter request: accept with params (NULL: the peer's), or reject.
 * 1 accepted, 0 no frame free for the signalling response yet, -1 nothing pending or invalid. */
int bt_le_param_reply(struct bt_le *, unsigned i, int accept, const struct bt_le_params *);
int bt_le_update_params(struct bt_le *, unsigned i, const struct bt_le_params *, uint64_t deadline);
/* Free a CLOSED link for a new connection. */
void bt_le_link_free(struct bt_le *, unsigned i);
/* Queue one frame for cid on link i: ATT frames carry at most att_mtu bytes and go to large slot `large` (0 the client's
 * request, 1 the response or confirmation); signalling frames at most BT_LE_SMALL_FRAME - 4 and SMP at most 65.
 * 1 queued, 0 no room, -1 refused. */
int bt_le_send(struct bt_le *, unsigned i, unsigned cid, unsigned large, const uint8_t *payload, size_t n);
/* One retained record: 1 consumed (release it), -1 not this object's, -2 fault. */
int bt_le_record(struct bt_le *, const struct bt_h4_record *);
/* The packet H4 borrowed has gone once its last byte is accepted. bt_le_advance looks itself; a Classic host that may
 * take the transmit slot first calls this after each HCI step. */
void bt_le_sent(struct bt_le *);
/* 1 when a live link has this handle. */
int bt_le_owns(const struct bt_le *, unsigned handle);
/* Issue the next command or packet when the worker can take it. -1 on fault. */
int bt_le_advance(struct bt_le *, uint64_t now);
/* Link i's oldest received ATT PDU, or 0; release it once handled. */
const uint8_t *bt_le_receive(const struct bt_le *, unsigned i, size_t *n);
void bt_le_receive_release(struct bt_le *, unsigned i);
unsigned bt_le_receive_security(const struct bt_le *, unsigned i);
#ifdef SUNSTONE_A733_BLUETOOTH_MEASURE
uint64_t bt_le_receive_ticks(const struct bt_le *, unsigned i);
#endif
/* Take the first SMP PDU without waiting for an ATT consumer. The stored bytes remain valid until release. */
const uint8_t *bt_le_receive_smp(const struct bt_le *, unsigned i, size_t *n, unsigned *security);
void bt_le_receive_smp_release(struct bt_le *, unsigned i);
/* Earliest connect or link procedure deadline before until. */
uint64_t bt_le_next_deadline(const struct bt_le *, uint64_t until);
#endif
