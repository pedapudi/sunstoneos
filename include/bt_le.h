#ifndef SUNSTONE_BT_LE_H
#define SUNSTONE_BT_LE_H
#include "bt_hci.h"
/* LE connections in the central role over an identified HCI worker, and the L2CAP fixed channels each carries (Core 5.4
 * Vol 3 Part A 2.1): ATT (4), LE signalling (5) and the Security Manager (6). The object is the worker's exclusive ACL
 * owner. The owner task calls bt_le_record with every retained record and bt_le_advance after each worker step.
 *
 * Setup reads the LE buffers, turns on controller-to-host flow control for ACL data (Vol 4 Part E 4.2) and sets the LE
 * event mask. Host Buffer Size declares host packets of H bytes, the controller's LE ACL length capped at 251, the
 * largest LE data channel payload (Vol 6 Part B 2.4), and `share` packets per link, enough for one PDU of pdu_max + 4
 * bytes in packets of H bytes; the total is share x links. Each received packet is copied into its link's receive
 * store at once. The link returns packets to the controller with Host Number Of Completed Packets only while its store
 * keeps room for its whole share: with u packets not yet returned, (share - u) x H bytes. A link whose upper layer
 * falls behind fills its store and then keeps its share, so the controller holds what follows. The peer's L2CAP
 * fragments can be smaller than H, so a PDU can take more packets than the share; it still completes, because the
 * store holds a PDU being reassembled beside the share.
 *
 * The controller counts host packets for all links together, so a link can receive more than its share while other
 * links leave packets free. A packet that finds no room in the share's part of the store is then kept only if its PDU
 * is one the protocol limits to one outstanding at a time, BT_LE_BOUNDED kinds: the response to this host's ATT
 * request, an indication, the peer's ATT request, the confirmation of this host's indication, a Security Manager PDU
 * and an LE signalling PDU. With more than one link the store holds one PDU of each such kind beside the share.
 * Notifications and ATT commands, which the protocol lets the peer send without limit, are dropped and counted in
 * overflow; so is a packet that finds no room at all, which only a peer outside those limits causes.
 *
 * The LE signalling channel's Connection Parameter Update Request and the link layer's LE Remote Connection Parameter
 * Request event both become a pending parameter request, answered with bt_le_param_reply. Any other signalling request
 * gets Command Reject. The Security Manager answers a Pairing Request or Security Request with Pairing Failed, Pairing
 * Not Supported. ATT PDUs go to the upper layer in the order received. */
#define BT_LE_CID_ATT 4u
#define BT_LE_CID_SIGNAL 5u
#define BT_LE_CID_SMP 6u
#define BT_LE_ATT_MTU_DEFAULT 23u
#define BT_LE_ATT_MTU_MAX 517u
/* The longest Security Manager PDU, Pairing Public Key (Vol 3 Part H 3.5.6). */
#define BT_LE_SMP_PDU_MAX 65u
#define BT_LE_PDU_MAX(att_mtu) ((att_mtu) > BT_LE_SMP_PDU_MAX ? (att_mtu) : BT_LE_SMP_PDU_MAX)
/* LE data channel payloads are at most 251 bytes (Vol 6 Part B 2.4); a host packet is never longer. */
#define BT_LE_PACKET_MAX 251u
#define BT_LE_BOUNDED 6u
/* PDUs are stored with their 4-byte L2CAP header, so a packet takes at most H bytes and the share at most
 * share x H < P + 4 + H bytes for P = pdu_max, at most P + 4 + 251. Beside it: one PDU being reassembled, and with more
 * than one link one PDU of each bounded kind, each at most P + 4 bytes. */
#define BT_LE_SHARE_BYTES(att_mtu) (BT_LE_PDU_MAX(att_mtu) + 4u + BT_LE_PACKET_MAX)
#define BT_LE_RESERVE_BYTES(links, att_mtu) (((links) > 1u ? BT_LE_BOUNDED : 0u) * (BT_LE_PDU_MAX(att_mtu) + 4u))
#define BT_LE_RX_BYTES(links, att_mtu) \
    (BT_LE_SHARE_BYTES(att_mtu) + BT_LE_PDU_MAX(att_mtu) + 4u + BT_LE_RESERVE_BYTES(links, att_mtu))
/* Frames waiting to be sent, one per producer that can have one outstanding: the ATT client's request, the ATT server's
 * response or the client's confirmation (Vol 3 Part F 3.3.2), each up to att_mtu bytes, and a signalling and a
 * Security Manager reply, each at most BT_LE_SMALL_FRAME bytes with the L2CAP header. */
#define BT_LE_TX_LARGE 2u
#define BT_LE_TX_SMALL 2u
#define BT_LE_SMALL_FRAME 32u
#define BT_LE_TX_FRAMES (BT_LE_TX_LARGE + BT_LE_TX_SMALL)
/* The buffers that follow each struct bt_le_link: its receive store and its large and small transmit frames. */
#define BT_LE_LINK_BUFFERS(links, att_mtu) \
    ((BT_LE_RX_BYTES(links, att_mtu) + BT_LE_TX_LARGE * (4u + (att_mtu)) + BT_LE_TX_SMALL * BT_LE_SMALL_FRAME + 15u) & ~15u)
enum bt_le_state { BT_LE_OFF, BT_LE_SETUP, BT_LE_IDLE, BT_LE_FAULT };
enum bt_le_link_state { BT_LE_FREE, BT_LE_CONNECTING, BT_LE_CANCELLING, BT_LE_CONNECTED, BT_LE_DISCONNECTING,
    BT_LE_CLOSED };
/* Where a pending parameter request came from: the link layer (LE Remote Connection Parameter Request) or the LE
 * signalling channel (Connection Parameter Update Request, with its identifier). */
enum bt_le_request { BT_LE_REQUEST_NONE, BT_LE_REQUEST_LL, BT_LE_REQUEST_L2CAP };
struct bt_le_params { uint16_t interval_min, interval_max, latency, supervision; };
struct bt_le_frame { uint16_t length, sent; uint8_t *bytes; };
struct bt_le_link {
    enum bt_le_link_state state;
    uint16_t handle, want;
    uint8_t peer_type, peer[6];
    /* status: the failed connection's or first refused command's HCI status; reason: the disconnection's. */
    uint8_t status, reason;
    uint64_t connect_by;
    struct bt_le_params requested;     /* this host's connection parameters */
    /* Interval (in both interval fields), latency and supervision timeout as LE Connection Complete set them and as
     * they stand; updates counts the successful LE Connection Update Completes, params_changed is set by each. */
    struct bt_le_params connected, current;
    uint32_t updates, params_changed;
    /* A pending request from the peer, and this host's answer. */
    enum bt_le_request request;
    uint8_t request_id;
    struct bt_le_params request_params, reply_params;
    /* Transmission: frames in order of queuing, each sent in packets of at most the controller's LE ACL length;
     * unacked counts this link's packets the controller has not completed. */
    struct bt_le_frame tx[BT_LE_TX_FRAMES];
    unsigned tx_head, tx_tail, large_used, small_used, unacked;
    /* Reception: PDUs as [u16 length][u16 cid][bytes]. rx_open is where the complete PDUs end and the incomplete one,
     * if any, starts. held counts the packets kept from the controller, to_return those due back to it. */
    uint8_t *rx, *large, *small;
    unsigned rx_capacity, rx_used, rx_open, held, to_return;
    /* Counts. */
    uint32_t frames_in, frames_out, dropped, overflow, signal_replies, smp_replies;
};
struct bt_le {
    struct bt_hci *hci;
    enum bt_le_state state;
    /* The one command in flight, matched by its tag and opcode, and the link it serves. */
    uint16_t op;
    unsigned setup, awaiting, op_link;
    uint64_t tag, command_timeout_us;
    /* The controller's LE ACL buffers (shared by every link) and the host buffers declared to it. */
    uint16_t acl_length, host_length;
    unsigned acl_capacity, acl_credits, share, att_mtu, pdu_max, reserve;
    /* The links: count entries of stride bytes from base, each a struct bt_le_link followed by
     * BT_LE_LINK_BUFFERS(count, att_mtu) bytes. */
    uint8_t *base;
    size_t stride;
    unsigned count, connecting, next_tx, sending, sending_link;
    uint32_t unknown;  /* ACL packets and completions for handles no link holds */
    /* Packets returned to the controller, the Host Number Of Completed Packets commands that returned them, and the most
     * packets one link kept at once. */
    uint32_t returned, returns, held_max;
    /* The command whose completion ended the session with a fault: its opcode in bits 16 to 31, the event code in bits 8
     * to 15 and the status in bits 0 to 7; 0 when the fault had another cause. */
    uint32_t fault_detail;
    /* The Host Buffer Size probe of a diagnostic build (BT_LE_HOST_BUFFER_PROBE, drivers/bluetooth/bt_le.c): the set
     * being sent, and the three sets' statuses and flow control's. */
    unsigned probe_at;
    uint8_t probe[4];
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
/* Disconnect link i with reason 0x13 (remote user terminated connection), or cancel its attempt. 1 accepted, -1 refused. */
int bt_le_disconnect(struct bt_le *, unsigned i);
/* Answer link i's pending parameter request: accept with params (NULL: the peer's), or reject.
 * 1 accepted, 0 no frame free for the signalling response yet, -1 nothing pending or invalid. */
int bt_le_param_reply(struct bt_le *, unsigned i, int accept, const struct bt_le_params *);
/* Free a CLOSED link for a new connection. */
void bt_le_link_free(struct bt_le *, unsigned i);
/* Queue one frame for cid on link i: ATT frames carry at most att_mtu bytes and go to large slot `large` (0 the client's
 * request, 1 the response or confirmation); signalling and SMP frames at most BT_LE_SMALL_FRAME - 4.
 * 1 queued, 0 no room, -1 refused. */
int bt_le_send(struct bt_le *, unsigned i, unsigned cid, unsigned large, const uint8_t *payload, size_t n);
/* One retained record: 1 consumed (release it), -1 not this object's, -2 fault. */
int bt_le_record(struct bt_le *, const struct bt_h4_record *);
/* Issue the next command, packet or credit return when the worker can take it. -1 on fault. */
int bt_le_advance(struct bt_le *, uint64_t now);
/* Link i's oldest received ATT PDU, or 0; release it once handled, which returns its packets to the controller. */
const uint8_t *bt_le_receive(const struct bt_le *, unsigned i, size_t *n);
void bt_le_receive_release(struct bt_le *, unsigned i);
/* Earliest connect deadline before until. */
uint64_t bt_le_next_deadline(const struct bt_le *, uint64_t until);
#endif
