#ifndef SUNSTONE_BT_L2CAP_H
#define SUNSTONE_BT_L2CAP_H
#include "bt_acl.h"
#include "sunstone_classic.h"
/* Core 5.4 Vol 3 Part A 2.1: BR/EDR dynamic CIDs 0x0040 through 0xffff. */
#define BT_L2CAP_DYNAMIC_CIDS 0xffc0u
#define BT_L2CAP_PDUS 8u
#define BT_L2CAP_MTU SS_CLASSIC_L2CAP_MTU_MAX
#define BT_L2CAP_SIGNAL_MTU 64u
/* A peer that missed a response repeats its request before it sends many others. */
#define BT_L2CAP_RECENT_REQUESTS 8u
#define BT_L2CAP_EXHAUSTED (-2)
enum bt_l2cap_state { BT_L2CAP_OFF, BT_L2CAP_ACTIVE, BT_L2CAP_FAULT };
enum bt_l2cap_error { BT_L2CAP_NONE, BT_L2CAP_LOWER, BT_L2CAP_PROTOCOL,
    BT_L2CAP_TIMEOUT, BT_L2CAP_CAPACITY, BT_L2CAP_OWNERSHIP };
enum bt_l2cap_fault_stage { BT_L2CAP_FAULT_NONE, BT_L2CAP_FAULT_DEADLINE,
    BT_L2CAP_FAULT_ACL, BT_L2CAP_FAULT_RESULTS, BT_L2CAP_FAULT_RECEIVE,
    BT_L2CAP_FAULT_SIGNAL, BT_L2CAP_FAULT_CONFIGURE, BT_L2CAP_FAULT_TRANSMIT };
enum bt_l2cap_channel_state { BT_L2CAP_UNUSED, BT_L2CAP_CONNECTING,
    BT_L2CAP_CONFIGURING, BT_L2CAP_OPEN, BT_L2CAP_DISCONNECTING, BT_L2CAP_CLOSED, BT_L2CAP_QUARANTINED };
enum bt_l2cap_timer { BT_L2CAP_TIMER_NONE, BT_L2CAP_RTX, BT_L2CAP_ERTX };
enum bt_l2cap_channel_result { BT_L2CAP_CHANNEL_NONE, BT_L2CAP_CONFIRMED,
    BT_L2CAP_CALLER_EXPIRED, BT_L2CAP_RTX_EXPIRED, BT_L2CAP_ERTX_EXPIRED, BT_L2CAP_LINK_UNCERTAIN };
struct bt_l2cap_channel {
    uint64_t generation, link, deadline, request_serial, request_after, output_serial;
    uint64_t timer_deadline;
    uint16_t local_cid, remote_cid, psm, local_mtu, remote_mtu, result;
    unsigned request_id, request_code, request_sent, input_done, output_done;
    unsigned config_length, config_retries, need_config, request_reused;
    uint8_t used_ids[32];
    enum bt_l2cap_timer timer;
    enum bt_l2cap_channel_result completion;
    uint8_t config[BT_L2CAP_SIGNAL_MTU];
    enum bt_l2cap_channel_state state;
};
enum bt_l2cap_buffer_state { BT_L2CAP_FREE, BT_L2CAP_PARTIAL,
    BT_L2CAP_SIGNAL, BT_L2CAP_RECEIVED, BT_L2CAP_TRANSMITTING,
    BT_L2CAP_COMPLETED, BT_L2CAP_FAILED };
struct bt_l2cap_pdu {
    uint8_t bytes[BT_L2CAP_MTU+4];
    uint64_t serial, link, deadline, first_record, channel;
    /* Acquisition boundary captured when accepted reaches length. Valid only
     * then; immutable until explicit release/reuse, including terminal TX. */
    uint64_t accepted_after, accepted_at;
    size_t length, cursor, accepted;
    unsigned leases, application, failed, request_id;
    uint16_t cid;
    enum bt_l2cap_buffer_state state;
};
struct bt_l2cap_fragment { uint64_t acl_serial, pdu_serial; size_t length; unsigned accepted; };
struct bt_l2cap_request {
    uint64_t reply_serial, channel;
    unsigned length, reply_length;
    uint8_t request[BT_L2CAP_SIGNAL_MTU], reply[BT_L2CAP_SIGNAL_MTU];
};
struct bt_l2cap_link {
    struct bt_l2cap_request requests[BT_L2CAP_RECENT_REQUESTS];
    unsigned next_request, next_id, assembling, rotation_broken, broken;
    uint8_t local_used[32];
};
struct bt_l2cap {
    struct bt_acl *acl;
    struct bt_l2cap_channel *channels;
    struct bt_l2cap_link *links;
    unsigned channel_count;
    struct bt_l2cap_pdu *tx_pool;
    unsigned tx_count;
    struct bt_l2cap_pdu tx[BT_L2CAP_PDUS], rx[BT_L2CAP_PDUS];
    struct bt_l2cap_fragment fragments[BT_ACL_TX_SLOTS];
    uint64_t next_serial, timeout_us, ertx_us, next_channel;
    unsigned next_cid;
    uint16_t local_mtu;
    /* Exact1 authorizes this PSM on the current link, including its actual
     * security state; 0 unsupported, any negative value security refusal.
     * Bounded/non-reentrant. It must not call this worker or lower workers. */
    int (*authorize)(void *,uint64_t link,uint16_t psm,unsigned incoming);
    void *context;
    enum bt_l2cap_state state;
    enum bt_l2cap_error error;
    enum bt_l2cap_fault_stage fault_stage;
    /* RECEIVE: HCI packet boundary (0–3), or UINT8_MAX if unavailable.
     * SIGNAL: assigned signaling command code, or zero if unavailable. */
    uint8_t fault_header;
};
/* Zero-init once; one task exclusively owns the ACL/HCI/UART workers afterward.
 * Lower link establishment is completed before init. No existing ACL TX owner
 * or received ACL bytes may exist. Unrelated HCI records remain accessible below.
 * q, ACL/HCI/UART objects and H4 RX buffers must be disjoint. Callbacks and all
 * backing remain alive on fault. Public fields are read-only to callers.
 * RTX is1..60 seconds and ERTX60..300 seconds. The admitted infinite-flush
 * profile performs zero retransmissions. Caller deadlines remain independent
 * of protocol timers and lower ownership. Partial reassembly and each emitted
 * packet use separate bounds: RTX duration for reassembly, ERTX duration for
 * signaling transport ownership. Expiry does not authorize reclamation.
 * MTU48..1024; 672 is the protocol default. Exact1 success,0 busy,-1 invalid or
 * fault,-2 exhausted lifetime identity/cache/channel capacity. */
static inline struct bt_l2cap_pdu *bt_l2cap_tx_pdus(struct bt_l2cap *q)
{ return q->tx_pool ? q->tx_pool : q->tx; }
static inline const struct bt_l2cap_pdu *bt_l2cap_tx_pdus_const(const struct bt_l2cap *q)
{ return q->tx_pool ? q->tx_pool : q->tx; }
static inline unsigned bt_l2cap_tx_count(const struct bt_l2cap *q)
{ return q->tx_pool ? q->tx_count : BT_L2CAP_PDUS; }
int bt_l2cap_storage_disjoint(const struct bt_l2cap *,const void *,size_t);
int bt_l2cap_init(struct bt_l2cap *,struct bt_acl *,uint16_t mtu,uint64_t rtx_us,uint64_t ertx_us,
                  int (*authorize)(void *,uint64_t,uint16_t,unsigned),void *context,
                  struct bt_l2cap_link *,struct bt_l2cap_channel *,unsigned channel_count);
int bt_l2cap_init_with_tx(struct bt_l2cap *,struct bt_acl *,uint16_t mtu,uint64_t rtx_us,uint64_t ertx_us,
                          int (*authorize)(void *,uint64_t,uint16_t,unsigned),void *context,
                          struct bt_l2cap_link *,struct bt_l2cap_channel *,unsigned channel_count,
                          struct bt_l2cap_pdu *tx_pool,unsigned tx_count);
/* The initial native configured handoff may retain H4 bytes acquired before
 * upper construction. Claim this ACL once using its actual current binding;
 * no staging/partial framing or received bytes are discarded or relabeled.
 * All existing constructor checks remain. This proves ownership only; normal
 * link, handle, PSM and security validation still precede data admission. */
int bt_l2cap_init_bootstrap(struct bt_l2cap *,struct bt_acl *,uint16_t mtu,uint64_t rtx_us,uint64_t ertx_us,
    int (*authorize)(void *,uint64_t,uint16_t,unsigned),void *context,const struct bt_h4_binding *,
    struct bt_l2cap_link *,struct bt_l2cap_channel *,unsigned channel_count);
int bt_l2cap_open(struct bt_l2cap *,uint64_t link,uint16_t psm,uint64_t deadline,uint64_t *channel);
/* Select the receive MTU for this outgoing Basic channel only. The
 * caller must bound it by its receiving protocol and H4 storage. */
int bt_l2cap_open_with_mtu(struct bt_l2cap *,uint64_t link,uint16_t psm,uint16_t receive_mtu,
                          uint64_t deadline,uint64_t *channel);
int bt_l2cap_close(struct bt_l2cap *,uint64_t channel,uint64_t deadline);
/* Release a confirmed closed channel only after all its RX/TX backing and
 * partial reassembly are released. Expired/uncertain channels remain quarantined.
 * Reclaimed slots receive fresh wire CIDs and opaque generations. */
int bt_l2cap_release_channel(struct bt_l2cap *,uint64_t channel);
/* Retire an ended ACL link (CLOSED, or an unanswered incoming reservation)
 * after every channel and PDU of it is released: the link's signaling state is
 * reset and bt_acl_retire frees its slot for the peer's next connection.
 * Exact1 retired,0 something of the link is still held,-1 refusal. */
int bt_l2cap_retire_link(struct bt_l2cap *,uint64_t link);
/* Copies one basic-mode SDU. Payload length may be zero. Output serial and
 * payload must be disjoint from every worker, retained buffer and each other.
 * Completion means all controller credits retired; it does not prove delivery. */
int bt_l2cap_send(struct bt_l2cap *,uint64_t channel,const uint8_t *,size_t,uint64_t deadline,uint64_t *serial);
int bt_l2cap_step(struct bt_l2cap *,unsigned uart_budget,uint64_t deadline);
/* 1 when the peer broke the protocol on this link, until the link is retired: the owner disconnects it. */
int bt_l2cap_link_broken(const struct bt_l2cap *,uint64_t link);
const struct bt_l2cap_pdu *bt_l2cap_receive(const struct bt_l2cap *);
const struct bt_l2cap_pdu *bt_l2cap_result(const struct bt_l2cap *);
int bt_l2cap_release_receive(struct bt_l2cap *,uint64_t serial);
int bt_l2cap_release_result(struct bt_l2cap *,uint64_t serial);
/* Retains security/audio/other non-ACL records without preventing ACL progress. */
const struct bt_h4_record *bt_l2cap_other(const struct bt_l2cap *);
int bt_l2cap_release_other(struct bt_l2cap *,uint64_t serial);
#endif
