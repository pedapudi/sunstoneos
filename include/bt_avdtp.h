/* SPDX-License-Identifier: Apache-2.0 */
#ifndef SUNSTONE_BT_AVDTP_H
#define SUNSTONE_BT_AVDTP_H
#include "bt_l2cap.h"
#define BT_AVDTP_PSM 0x19u
#define BT_AVDTP_SEID 1u
/* Largest supported signal is SET_CONFIGURATION: two header bytes, two
 * SEIDs, a two-byte Media Transport TLV and an eight-byte SBC codec TLV. */
#define BT_AVDTP_RESPONSE (2u + 2u + 2u + 8u)
#define BT_AVDTP_PAYLOAD BT_L2CAP_MTU
/* The A2DP media packet has a 12-byte RTP header and a 1-byte SBC header. */
#define BT_AVDTP_SBC_HEADER 13u
/* Stream endpoint states from AVDTP 1.3 section 9. */
enum bt_avdtp_stream { BT_AVDTP_IDLE, BT_AVDTP_CONFIGURED, BT_AVDTP_OPEN,
    BT_AVDTP_STREAMING, BT_AVDTP_CLOSING, BT_AVDTP_ABORTING };
enum bt_avdtp_error { BT_AVDTP_OK, BT_AVDTP_LOWER, BT_AVDTP_EXPIRED,
    BT_AVDTP_PROTOCOL, BT_AVDTP_IDENTITY, BT_AVDTP_SECURITY, BT_AVDTP_REMOTE };
/* One copied media packet: whole SBC frames after the RTP and media payload
 * headers. gap counts packets the application never received before this
 * one, including invalid and dropped packets. pdu is the L2CAP serial. */
struct bt_avdtp_media {
    uint64_t serial, pdu;
    uint32_t timestamp;
    uint16_t sequence;
    unsigned frames, length, gap, published;
    uint8_t bytes[BT_AVDTP_PAYLOAD];
};
struct bt_avdtp_rtp {
    uint32_t ssrc, timestamp;
    uint16_t sequence;
};
struct bt_avdtp {
    struct bt_l2cap *l2cap;
    int (*policy)(void *,uint64_t,uint16_t,unsigned);
    void *context;
    int (*receive)(void *,const uint8_t *,size_t,unsigned frames,unsigned gap);
    uint64_t response_us;
    struct bt_avdtp_media *slots;
    unsigned slot_count, initialized, lower_checked;
    uint8_t capabilities[4], source;
    /* The Classic audio owner clears the link state below after channel retirement. */
    uint64_t link, signal, media, tx_serial, deadline, close_deadline;
    uint64_t next_serial, dropped, invalid, gaps;
    uint64_t source_setup_by, request_by, remote_endpoints, media_retired;
    struct bt_avdtp_rtp rtp;
    uint8_t configuration[4], source_sbc_endpoint[4], response[BT_AVDTP_RESPONSE];
    unsigned response_length, int_seid, closing, sequence_valid;
    uint8_t incoming, source_phase, remote_seid, label, request;
    uint16_t sequence;
    enum bt_avdtp_stream stream;
    enum bt_avdtp_error error;
};
/* Zero-init before L2CAP. Acceptor-only A2DP1.3 sink over AVDTP1.3 with one
 * SBC endpoint, SEID1; this side sends no AVDTP commands. Capabilities use
 * the A2DP SBC information element and must include every sink-mandatory
 * value: 44.1 and 48 kHz, all channel modes, block lengths, subband counts
 * and allocation methods, with bitpool2<=min<=max<=250. Delay reporting,
 * content protection, reconfiguration and fragmented signaling are refused.
 * The caller publishes the matching SDP sink record. Policy establishes the
 * actual link security for PSM0x19 and delegates other PSMs; it is bounded
 * and non-reentrant. One task owns all workers; objects and backing are
 * disjoint and stay alive on fault. response_us is1..60000000. Exact1/-1. */
int bt_avdtp_init(struct bt_avdtp *,struct bt_l2cap *,const uint8_t capabilities[4],uint64_t response_us,
    int (*policy)(void *,uint64_t,uint16_t,unsigned),void *context,
    struct bt_avdtp_media *,unsigned slot_count);
/* A sink that copies directly into its consumer's event ring. The callback
 * borrows only this call's verified SBC data, returns 1 for publication,
 * 0 to count a dropped packet, or -1 on terminal consumer failure. */
int bt_avdtp_init_receiver(struct bt_avdtp *,struct bt_l2cap *,const uint8_t capabilities[4],uint64_t response_us,
    int (*policy)(void *,uint64_t,uint16_t,unsigned),
    int (*receive)(void *,const uint8_t *,size_t,unsigned,unsigned),void *context);
/* One A2DP source endpoint. SBC masks describe the formats the application
 * can encode. The source initiates the stream on a secure ACL link and uses
 * the caller's RTP sequence, sample timestamp and synchronization source. */
int bt_avdtp_init_source(struct bt_avdtp *,struct bt_l2cap *,const uint8_t capabilities[4],uint64_t response_us,
    int (*policy)(void *,uint64_t,uint16_t,unsigned),void *context);
/* A fixed endpoint uses one value per SBC format field and a valid bitpool
 * range for those values. NULL leaves endpoint selection open. */
int bt_avdtp_sbc_endpoint_valid(const uint8_t capabilities[4],const uint8_t endpoint[4]);
int bt_avdtp_connect(struct bt_avdtp *,uint64_t link,const struct bt_avdtp_rtp *,
                     const uint8_t endpoint[4],uint64_t deadline);
/* Install beneath the RFCOMM registry like bt_sdp_server_admit. Incoming
 * PSM0x19 reserves the next channel generation as the signaling channel of
 * the only admitted link, then as its media channel after an accepted OPEN.
 * Outgoing PSM0x19 is admitted for the registered source. Other PSMs
 * delegate unchanged, also after a
 * sink fault, which refuses only PSM0x19. */
int bt_avdtp_admit(void *,uint64_t,uint16_t,unsigned);
/* One lower step, channel maintenance, at most one signaling command with
 * its response and one media packet. Media is copied only while STREAMING
 * and only when every SBC frame header matches the configuration; a full
 * slot set drops the packet. Return1 active,0 closed after local close,
 * -1 retained fault. A peer that closes signaling returns to IDLE. While a
 * channel is held and no local close is pending, each step first rechecks
 * the policy for PSM0x19; any result but1 is a retained SECURITY fault. */
int bt_avdtp_step(struct bt_avdtp *,unsigned uart_budget,uint64_t deadline);
/* Advance after an already completed lower step in a shared owner. */
int bt_avdtp_pump(struct bt_avdtp *);
uint64_t bt_avdtp_deadline(const struct bt_avdtp *,uint64_t until);
/* A caller-owned packet starts with BT_AVDTP_SBC_HEADER bytes for RTP/SBC,
 * followed by one to fifteen whole SBC frames. Send fills the header and the
 * lower worker copies the packet once. 1 queued, 0 backpressure, -1 refused.
 * A local refusal leaves error clear. Security and lower failures set it.
 * The size limit is the connected peer's negotiated L2CAP media MTU. */
size_t bt_avdtp_media_mtu(const struct bt_avdtp *);
int bt_avdtp_send(struct bt_avdtp *,uint8_t *packet,size_t bytes,uint64_t deadline);
/* Oldest published media; release it by serial to free the slot. */
const struct bt_avdtp_media *bt_avdtp_media(const struct bt_avdtp *);
int bt_avdtp_release_media(struct bt_avdtp *,uint64_t serial);
/* Local shutdown closes the media then the signaling channel and releases
 * them after lower completion. A streaming source first sends CLOSE.
 * Published sink media stays readable. Exact1/-1. */
int bt_avdtp_close(struct bt_avdtp *,uint64_t deadline);
#endif
