#ifndef SUNSTONE_BT_LE_H
#define SUNSTONE_BT_LE_H
#include "bt_hci.h"
/* One LE connection in the central role over an identified HCI worker, and the L2CAP fixed channels it carries (Core 5.4
 * Vol 3 Part A 2.1): ATT (4), LE signalling (5) and the Security Manager (6). The object is the worker's exclusive ACL
 * owner. The owner task calls bt_le_record with every retained record and bt_le_advance after each worker step.
 *
 * The LE signalling channel answers a Connection Parameter Update Request with a rejection (the central keeps its
 * parameters) and any other request with Command Reject. The Security Manager answers a Pairing Request or Security
 * Request with Pairing Failed, Pairing Not Supported: this host does no pairing. Frames on ATT go to the upper layer. */
#define BT_LE_CID_ATT 4u
#define BT_LE_CID_SIGNAL 5u
#define BT_LE_CID_SMP 6u
/* ATT_MTU of LE before any exchange (Vol 3 Part F 3.2.8), which the upper layer keeps by offering no larger; the LE
 * signalling and Security Manager MTUs are 23 as well (Vol 3 Part A 4, Part H 3.2). A frame with its 4-byte L2CAP header
 * is then at most 27 bytes, the smallest LE ACL data length a controller may report (Vol 4 Part E 7.8.2), so every
 * frame is one ACL packet in each direction. */
#define BT_LE_MTU 23u
#define BT_LE_FRAME (4u + BT_LE_MTU)
/* Frames waiting to be sent: one per producer that can have one outstanding. The upper layer has one ATT request and one
 * ATT response outstanding at most (Vol 3 Part F 3.3.2); signalling and the Security Manager reply to one received
 * request each. A received request whose reply finds no room stays in the H4 pool until a frame has gone. */
#define BT_LE_TX 4u
enum bt_le_state { BT_LE_OFF, BT_LE_SETUP, BT_LE_IDLE, BT_LE_CONNECTING, BT_LE_CANCELLING, BT_LE_CONNECTED,
    BT_LE_DISCONNECTING, BT_LE_CLOSED, BT_LE_FAULT };
struct bt_le_frame { uint8_t bytes[BT_LE_FRAME]; uint8_t length; };
struct bt_le {
    struct bt_hci *hci;
    enum bt_le_state state;
    /* The one command this object has in flight, matched by its tag and opcode. */
    uint16_t want, op;
    unsigned awaiting;
    uint64_t tag, command_timeout_us;
    /* LE Read Buffer Size, or the BR/EDR buffers when the controller shares them (a count of zero). */
    uint16_t acl_length;
    unsigned acl_capacity, acl_credits;
    uint8_t peer_type, peer[6];
    uint64_t connect_by;
    /* The link's parameters: interval, latency and supervision timeout as LE Connection Complete set them
     * (connected_*) and as they stand after the Connection Update Completes that succeeded (updates counts those). */
    uint16_t handle, interval, latency, supervision;
    uint16_t connected_interval, connected_latency, connected_supervision, updates;
    /* status: the first refused command's or failed completion's HCI status; reason: the disconnection's. */
    uint8_t status, reason;
    struct bt_le_frame tx[BT_LE_TX];
    unsigned tx_head, tx_tail, sending;
    uint8_t rx[BT_LE_FRAME];
    unsigned rx_length, rx_expected, rx_ready, rx_dropping;
    /* Counts for the status record. */
    uint32_t frames_in, frames_out, dropped, signal_replies, smp_replies;
};
/* Take the ACL ownership of an identified worker and read the LE buffers. 1 accepted, -1 refused. */
int bt_le_init(struct bt_le *, struct bt_hci *, uint64_t command_timeout_us);
/* Connect to one advertiser: address type 0 public or 1 random, little-endian address. The parameters are Linux's
 * defaults: scan interval and window 60 ms, connection interval 30 to 50 ms, latency 0, supervision timeout 420 ms.
 * Without LE Connection Complete by deadline the attempt is cancelled. 1 accepted, 0 busy, -1 refused. */
int bt_le_connect(struct bt_le *, uint8_t address_type, const uint8_t address[6], uint64_t deadline);
/* Disconnect with reason 0x13 (remote user terminated connection). 1 accepted, -1 refused. */
int bt_le_disconnect(struct bt_le *);
/* Queue one frame for cid; payload at most BT_LE_MTU bytes. 1 queued, 0 no room, -1 refused. */
int bt_le_send(struct bt_le *, unsigned cid, const uint8_t *payload, size_t n);
/* One retained record: 1 consumed (release it), 0 the link's but held until there is room, -1 not the link's, -2 fault. */
int bt_le_record(struct bt_le *, const struct bt_h4_record *);
/* Issue the next command or frame when the worker can take it. -1 on fault. */
int bt_le_advance(struct bt_le *, uint64_t now);
/* The received ATT frame's payload, or 0; release it once handled. */
const uint8_t *bt_le_receive(const struct bt_le *, size_t *n);
void bt_le_receive_release(struct bt_le *);
/* Earliest time the object needs a step without an event: the connect deadline while connecting. */
uint64_t bt_le_next_deadline(const struct bt_le *, uint64_t until);
#endif
