/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_SCO_H
#define SUNSTONE_BT_SCO_H
#include "bt_hfp_ag.h"
#define BT_SCO_PACKETS 8u
#define BT_SCO_BYTES 255u
/* The peer's host may hold a setup request until its own accept timeout, and the controller gives up after the LMP
 * response timeout, 30 s (Core 5.4 Vol 2 Part C 2.4.1; Vol 4 Part E 6.7 limits the accept timeout to 29 s). A host cannot
 * withdraw a setup, so this owner waits that long for the outcome. */
#define BT_SCO_ANSWER_US UINT64_C(30000000)
struct bt_sco_security {uint64_t generation;unsigned secure_connections;};
struct bt_sco_binding {
    uint64_t scheduling_generation,service_latency_us,response_timeout_us;
    /* Exact1 proves real current audio task/buffer/RTS-CTS service bounds for
     * this firmware/UART generation. A chosen scalar is not such proof. */
    int (*current)(void *,const struct bt_h4_binding *,uint64_t,uint64_t);
    /* Exact1 establishes actual profile security and whether AES-CCM Secure
     * Connections is in use. No default policy; output is copied on admission
     * and must match on every subsequent operation. No controller I/O here. */
    int (*security)(void *,const struct bt_hfp_ag *,struct bt_sco_security *);
    void *context;
};
enum bt_sco_phase {BT_SCO_UNUSED,BT_SCO_FEATURE_QUEUED,BT_SCO_FEATURE_STATUS,
    BT_SCO_FEATURE_WAIT,BT_SCO_LISTENING,BT_SCO_SETUP_QUEUED,BT_SCO_SETUP_STATUS,
    BT_SCO_SETUP_WAIT,BT_SCO_OPEN,BT_SCO_DISCONNECT_QUEUED,BT_SCO_DISCONNECT_STATUS,
    BT_SCO_DISCONNECT_WAIT,BT_SCO_REJECT_QUEUED,BT_SCO_REJECT_STATUS,
    BT_SCO_REJECT_WAIT,BT_SCO_CLOSED,BT_SCO_RETAINED};
enum bt_sco_packet_state {BT_SCO_FREE,BT_SCO_QUEUED,BT_SCO_PARTIAL,BT_SCO_SENT,
    BT_SCO_RETIRED,BT_SCO_FLUSHED,BT_SCO_NOT_SENT,BT_SCO_RECEIVED};
enum bt_sco_error {BT_SCO_OK,BT_SCO_LOWER,BT_SCO_IDENTITY,BT_SCO_PROTOCOL,
    BT_SCO_EXPIRED,BT_SCO_SECURITY,BT_SCO_UNSUPPORTED,BT_SCO_REFUSED};
struct bt_sco_link {
    const struct bt_hfp_ag *ag;
    struct bt_sco_security security;
    uint64_t generation,acl_generation,channel,deadline,command_tag,acknowledgement;
    uint64_t request_serial,request_deadline,closed_after;
    uint16_t handle,acl_handle,rx_packet_length,tx_packet_length;
    uint8_t address[6],features[8],status,reason,type,interval,retransmission;
    unsigned listening,requested,request_type,profile,handle_valid,codec,fallback_allowed,local_closed,lost;
    enum bt_sco_phase phase;
};
struct bt_sco_packet {
    uint64_t serial,link,deadline,acquired;
    size_t length;
    unsigned status;
    enum bt_sco_packet_state state;
    uint8_t bytes[BT_SCO_BYTES];
};
struct bt_sco {
    struct bt_acl *acl;
    const struct bt_sco *self;
    struct bt_sco_binding binding;
    struct bt_sco_link *links;
    unsigned link_count;
    struct bt_sco_packet tx[BT_SCO_PACKETS],rx[BT_SCO_PACKETS];
    uint64_t next_link,next_packet,now,*held_rx;
    /* One Reject Synchronous Connection Request for a request no link expects:
     * 0 idle,1 queued,2 awaiting status,3 awaiting the failed completion. */
    uint64_t refuse_deadline,refuse_tag,refuse_acknowledgement;
    uint8_t refuse_address[6];
    unsigned refuse;
    unsigned capacity,credits,mtu,command_link,active_tx,initialized;
    uint64_t stop_deadline;
    unsigned stop_close;
    enum bt_sco_error error;
    /* The first link's phase when the error was recorded, before RETAINED. */
    enum bt_sco_phase fault_phase;
    /* Which check recorded BT_SCO_IDENTITY (enum bt_sco_identity_site); 0 for other errors. */
    unsigned fault_site;
};
/* Phases waiting on the remote link rather than a local HCI command reply. */
static inline unsigned bt_sco_peer_phase(enum bt_sco_phase p)
{ return p==BT_SCO_FEATURE_WAIT || p==BT_SCO_SETUP_WAIT || p==BT_SCO_DISCONNECT_QUEUED || p==BT_SCO_DISCONNECT_WAIT; }
static inline unsigned bt_sco_tx_overdue(const struct bt_sco *q,const struct bt_sco_link *l)
{
    if(q->stop_deadline)return 0;
    for(unsigned i=0;i<BT_SCO_PACKETS;++i)
        if(q->tx[i].link==l->generation && q->tx[i].state==BT_SCO_SENT && q->now>=q->tx[i].deadline)return 1;
    return 0;
}
/* A peer-wait procedure or sent audio packet timed out: disconnect the ACL link instead of faulting HCI. */
static inline unsigned bt_sco_overdue(const struct bt_sco *q,const struct bt_sco_link *l)
{
    if(q->stop_deadline)return 0;
    if(bt_sco_peer_phase(l->phase) && q->now>=l->deadline)return 1;
    return (l->phase==BT_SCO_OPEN || l->phase==BT_SCO_DISCONNECT_QUEUED || l->phase==BT_SCO_DISCONNECT_WAIT) &&
        bt_sco_tx_overdue(q,l);
}
/* The checks behind BT_SCO_IDENTITY, so a fault word can tell them apart. */
enum bt_sco_identity_site {BT_SCO_SITE_NONE,
    BT_SCO_SITE_BINDING,    /* the owner's scheduling binding (bt_sco_binding.current) no longer holds */
    BT_SCO_SITE_CODEC,      /* an open link's codec selection changed */
    BT_SCO_SITE_TX_PAYLOAD, /* the finished H4 payload is not the SCO packet in flight */
    BT_SCO_SITE_RX_SLOT,    /* a received record is not one of the transport's records */
    BT_SCO_SITE_SERIAL,     /* packet serials are exhausted */
    BT_SCO_SITE_INCOMING,   /* an incoming request cannot be answered within the accept timeout */
    BT_SCO_SITE_COMPLETE};  /* a synchronous completion names no pending link, another address or an ACL handle */
/* One serialized task owns the entire stack. Init requires optional pre-link
 * HCI audio configuration/readback; no guessed firmware/PCM routing. HCI path0,
 * CVSD uses signed16-bit8kHz PCM. A completed AG mSBC selection admits
 * transparent HCI bytes over T1/T2 eSCO; the application owns H2 and codec data.
 * All objects, callbacks, context and lower backing are disjoint and survive
 * faults. Register once per controller generation, no unregister/reinit.
 * Caller supplies the audio identities and a serial per H4 receive record. Closed
 * handles and peers stay quarantined except for explicit completed local
 * close/reopen of the same authenticated service connection. */
int bt_sco_init(struct bt_sco *,struct bt_acl *,const struct bt_sco_binding *,
                struct bt_sco_link *,unsigned link_count,uint64_t *held_rx);
/* Bind actual AG READY and live ACL. listening1 awaits an incoming synchronous
 * request after querying remote features;0 initiates. A synchronous request no
 * link awaits is refused with reason0x0d, one at a time; while a refusal is
 * outstanding, the controller's accept timeout refuses the next. Callback-proven security
 * determines S1 or S4 eSCO safe settings and whether SCO fallback is legal.
 * No active call is fabricated. Exact1 admitted,0 capacity,-1 refusal. */
int bt_sco_open(struct bt_sco *,const struct bt_hfp_ag *,unsigned listening,
                uint64_t deadline,uint64_t *generation);
/* Reopen the exact slot after matched successful local disconnect and release
 * of all its copied packets. Same live AG/ACL/security, drained H4 receive and
 * command/TX boundary, fresh nonzero generation. 0 waits for drain; -1 refuses;
 * neither changes the output or old link identity. No I/O or automatic retry. */
int bt_sco_reopen(struct bt_sco *,uint64_t old_generation,uint64_t deadline,uint64_t *generation);
/* One ACL/HCI step, bounded link scans and at most one new command or data
 * submission. Source-defined fallback follows confirmed terminal failures only;
 * uncertain timeouts retain the complete controller/audio lifetime. */
/* Rebind a never-opened mSBC attempt only after a classified remote-feature
 * refusal or matched terminal setup failure. The same AG must have completed
 * fresh CVSD selection. Returns a fresh audio generation; uncertain faults deny. */
int bt_sco_retry_cvsd(struct bt_sco *,uint64_t,uint64_t,uint64_t *);
int bt_sco_step(struct bt_sco *,unsigned uart_budget,uint64_t deadline);
/* Copy complete signed16-bit PCM samples in little-endian byte order; even
 * length2..min(controller MTU,254) for CVSD. Transparent mSBC accepts
 * arbitrary byte fragments1..min(controller MTU,255). Caller supplies actual playback/silence
 * samples. No implicit speech or silence generation. Controller credits remain
 * separate from UART acceptance and peer rendering. */
int bt_sco_send(struct bt_sco *,uint64_t link,const uint8_t *,size_t,uint64_t deadline,uint64_t *serial);
const struct bt_sco_packet *bt_sco_result(const struct bt_sco *);
const struct bt_sco_packet *bt_sco_receive(const struct bt_sco *);
/* RX preserves HCI byte segmentation and status0..3 (good, possibly invalid,
 * lost, partly lost). Odd packet lengths may split a PCM sample; callers must
 * carry bytes across packet boundaries and preserve loss metadata. Acquired is
 * the H4 record serial, not an RF timestamp. No fabricated replacement samples. */
int bt_sco_release_result(struct bt_sco *,uint64_t serial);
int bt_sco_release_receive(struct bt_sco *,uint64_t serial);
int bt_sco_close(struct bt_sco *,uint64_t link,uint64_t deadline);
/* Free a CLOSED slot whose ACL link has ended (CLOSED, or already retired), once
 * every packet of it is released, so the peer's next ACL connection can open
 * audio. The ACL's Disconnection Complete ended the synchronous handles on it
 * (Core 5.4 Vol 4 Part E 7.1.6). Exact1 retired,0 packets held,-1 refusal. */
int bt_sco_retire(struct bt_sco *,uint64_t link);
/* Permanently close setup and data admission. Unsubmitted attempts end locally;
 * accepted commands retain their original completion bounds. An accepted setup
 * completes before its resulting link is disconnected. Progress uses step().
 * Quiescence also requires explicit release of every copied RX/TX result. */
int bt_sco_stop(struct bt_sco *,uint64_t deadline);
int bt_sco_quiescent(const struct bt_sco *);
/* Close setup/data admission while an established audio link stays open for
 * recognition-off control traffic. Metadata only; step drains accepted work. */
int bt_sco_close_admission(struct bt_sco *,uint64_t deadline);
/* Retry one classified held RX record and schedule at most one pending command
 * or data frame after another upper consumer advances ACL. No UART/HCI step. */
int bt_sco_service(struct bt_sco *);
#endif
