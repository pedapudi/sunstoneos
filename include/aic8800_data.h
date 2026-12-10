#ifndef SUNSTONE_AIC8800_DATA_H
#define SUNSTONE_AIC8800_DATA_H
#include "aic8800_wifi.h"
struct aic8800_security;
struct aic8800_ceiling;
#define AIC8800_DATA_ETHERNET_BYTES 1514u
#define AIC8800_DATA_PACKET_BYTES 1536u
/* Ordinary frames packed into one CMD53, as the vendor's aicwf_sdio_aggr does (aic8800_fdrv/aicwf_sdio.c): each frame
 * is its 4-byte SDIO header, its 28-byte host descriptor and its payload, padded to 4 bytes; the transfer ends with 4
 * zero bytes (a zero-length header) unless it fills its last 512-byte block, and is padded to whole blocks. At most
 * the vendor's tx_aggr_counter (64) frames go together, its MAX_AGGR_TXPKT_LEN of 64 packets: a full 1,514-byte frame
 * takes 1,532 bytes, so 64 of them and the end mark fit in 64 x 1,536. Each frame takes one of the chip's buffers. */
#define AIC8800_DATA_AGGREGATE 64u
#define AIC8800_DATA_REQUEST_BYTES (AIC8800_DATA_AGGREGATE*AIC8800_DATA_PACKET_BYTES)
/* A host id with bit 31 set asks the firmware for a transmit confirmation, which returns the id as its index (the
 * vendor's need_cfm, aic8800_fdrv/rwnx_tx.c; there bit 30 without bit 31 carries a fixed rate instead). EAPOL frames
 * number theirs from 0 (aic8800_data_send_class). Ordinary transfers number theirs from AIC8800_DATA_CONFIRM_BASE: no
 * EAPOL sequence reaches it, since a handshake and each group rekey send two frames. */
#define AIC8800_DATA_CONFIRM_BASE 0x1000u
enum aic8800_data_state { AIC8800_DATA_IDLE, AIC8800_DATA_REQUEST,
    AIC8800_DATA_WAITING, AIC8800_DATA_DONE, AIC8800_DATA_FAULT };
enum aic8800_data_error { AIC8800_DATA_NO_ERROR, AIC8800_DATA_TIME_ERROR,
    AIC8800_DATA_LINK_ERROR, AIC8800_DATA_TRANSPORT_ERROR };
struct aic8800_data_result {
    uint64_t generation;
    uint32_t sequence, raw_status, raw_index;
    uint8_t eapol, bus_transferred, firmware_status_valid;
    uint8_t tx_done, retry_required, software_retry_required, acknowledged;
    uint8_t expired; /* an ordinary frame dropped unsent at its deadline (aic8800_data_expire) */
};
struct aic8800_data_frame {
    uint64_t generation;
    const uint8_t *ethernet; /* Borrowed until generic transport consume. */
    uint16_t bytes;
    uint8_t eapol, vif, ap_index, encrypted;
    uint16_t sequence; /* the 802.11 sequence control: sequence number << 4 | fragment number */
    uint8_t tid, amsdu; /* the QoS TID, 0xff for a non-QoS frame; a subframe of an A-MSDU */
    /* The firmware marks it for reordering (hw_rxhdr flags_need_reord): its TID has a block-ack agreement, under which
     * frames may arrive out of sequence (vendor rwnx_rx.c rwnx_rxdataind_aicwf reorders only these). */
    uint8_t reorder;
};
struct aic8800_data {
    const void *owner;
    const struct aic8800_wifi *wifi;
    struct aic8800_security *security;
    enum aic8800_data_state state;
    enum aic8800_data_error error;
    uint64_t last_now, deadline, completion_deadline, open_authority, open_generation;
    uint32_t next_sequence;
    uint8_t initialized, held;
    /* The PHY rate of the last unicast data frame accepted for this station, from its receive vector, in Mbit/s rounded
     * down (255 at most), 0 before any or for an undefined rate code. */
    uint8_t rx_rate;
    /* Since the worker started, the accepted unicast data MPDUs: their count, the A-MPDUs they came in (a change of
     * the receive header's 2-bit A-MPDU counter, struct hw_vect ampdu_cnt), those with the Retry bit (the access point
     * sent them again), and the sums of their PHY rates in Mbit/s and of their RSSI in dBm (receive vector 1 rssi1). The
     * last one's format and bandwidth byte (vector 1 byte 0) and its format's MCS byte (HT MCS, VHT and HE MCS and
     * streams; the legacy rate code for legacy). */
    uint64_t rx_mpdus,rx_ampdus,rx_retries,rx_rate_sum;
    int64_t rx_rssi_sum;
    uint8_t rx_vector,rx_mcs,rx_ampdu_last;
    /* Received data records for this station that the receive path refused, by the check that refused them
     * (aic8800_data.c, enum rx_drop): a record the host drops is otherwise retired as an unclaimed diagnostic and
     * leaves no other count. */
#define AIC8800_DATA_RX_DROPS 8u
    uint32_t rx_drop[AIC8800_DATA_RX_DROPS];
    /* Accepted records by a condition this host refused on until it matched the reference (aic8800_data.c, enum
     * rx_seen); a record can meet several. */
#define AIC8800_DATA_RX_SEEN 8u
    uint32_t rx_seen[AIC8800_DATA_RX_SEEN];
    size_t request_bytes; /* the lent transfer's bytes, whole blocks (aic8800_data_lend) */
    /* Frames packed in request, the first lent of them to the transfer in flight, the end of each frame's record
     * (4-byte aligned, no end mark) and each frame's deadline. An EAPOL frame goes alone. */
    unsigned frames, lent;
    uint32_t ends[AIC8800_DATA_AGGREGATE];
    uint64_t deadlines[AIC8800_DATA_AGGREGATE];
    uint8_t ahead[AIC8800_DATA_AGGREGATE]; /* packed ahead of the data frames (aic8800_data_send_ahead) */
    uint8_t mark_saved[4]; /* the bytes the lent transfer's end mark covers, restored when it completes */
    /* Ordinary frames put on the bus, frames dropped unsent at their deadline, and the transfers that carried them,
     * since the worker started: the adapter counts from these. */
    uint64_t frames_sent, frames_expired, transfers;
    const uint8_t *held_record;
    const uint8_t *amsdu; /* Held A-MSDU MPDU in the transport receive buffer. */
    size_t amsdu_next,amsdu_end;
    struct aic8800_data_result result;
    struct aic8800_data_frame frame;
    /* Set by an owner that wants the firmware to confirm each transfer of ordinary frames, a measurement only: with a
     * confirmation asked on each transfer the access point re-sent 10% of its MPDUs to the station and its MCS fell
     * from 9 to 4-8, against none without (docs/radio-data.md). The vendor asks only for EAPOL and some management
     * frames (rwnx_tx.c:649-667). The last frame lent gets the
     * host id 0x80000000 | confirm_next, counted from AIC8800_DATA_CONFIRM_BASE (aic8800_data_lend), and its
     * confirmation is counted in confirmations and consumed (aic8800_data_response). A received record ends a hold at
     * the frame cap (aic8800_sdio_transport.c CREDIT), so the confirmation tells the transport when the chip has sent
     * the transfer. */
    uint8_t confirm;
    uint32_t confirm_next;
    uint64_t confirmations;
#ifdef SUNSTONE_RADIO_CEILING
    struct aic8800_ceiling *ceiling; /* the driver-level measurement (aic8800_ceiling.h), or NULL */
#endif
    /* Those confirmations by their status (hal_desc.h union rwnx_hw_txstatus): acknowledged by the peer, sent and not
     * acknowledged after the chip's retries (retry_required), not sent (sw_retry_required); and by the size of the
     * A-MPDU that carried the transfer's last frame (struct tx_cfm_tag ampdu_size: 1 a singleton, 0 not the last of
     * its A-MPDU): singletons, and the sizes summed. */
    uint64_t confirm_acked, confirm_unacked, confirm_unsent, confirm_singles, confirm_ampdu_sum;
    /* The CMD53 write of the packed frames: whole 64-byte lines, which descriptor DMA reads. */
    _Alignas(64) uint8_t request[AIC8800_DATA_REQUEST_BYTES];
    uint8_t ethernet[AIC8800_DATA_ETHERNET_BYTES];
};
_Static_assert(AIC8800_DATA_PACKET_BYTES%64u==0,"the data frame is whole cache lines");
/* Pure initialization of fresh zero storage. Single privileged transport owner,
 * no reentry; all objects and copied packets survive FAULT until external
 * quiescence/disposal. These worker functions are transport-internal contracts.
 * Inputs/outputs must not overlap any owned object or immutable firmware blob;
 * public transport wrappers enforce this across the complete ownership graph.
 * RX profile: unfragmented station FromDS, RFC1042 SNAP, with or without CCMP.
 * Reorder-flagged MPDUs arrive in order of receipt. An A-MSDU is validated
 * whole, then each subframe is a separate view of the same held record; consume
 * advances to the next subframe and releases the record after the last.
 * Unsupported records remain in the raw transport queue.
 * There is no WPA controlled-port authorization: only EAPOL is admitted while
 * SECURITY_PENDING. Open-network authorization is explicit and generation-bound.
 */
int aic8800_data_init(struct aic8800_data *);
int aic8800_data_claim(struct aic8800_data *, const void *, const struct aic8800_wifi *, uint64_t);
int aic8800_data_authorize_open(struct aic8800_data *, const void *, uint64_t record);
/* Packs a frame. An ordinary frame joins the frames already packed while none is lent and fewer than
 * AIC8800_DATA_AGGREGATE are; an EAPOL frame needs the worker idle and goes alone. */
int aic8800_data_send(struct aic8800_data *, const void *, const uint8_t *, size_t, uint64_t, uint64_t);
/* As aic8800_data_send; an ordinary frame with ahead set goes in front of the frames packed (a ping's reply or a TCP
 * acknowledgement from the adapter's urgent queue). */
int aic8800_data_send_ahead(struct aic8800_data *, const void *, const uint8_t *, size_t, uint64_t, uint64_t, int ahead);
/* As aic8800_data_send_ahead, in access category ac (lmac_mac.h enum mac_ac: 0 BK, 1 BE, 2 VI, 3 VO), with the
 * category's TID (1 for BK, 0 for BE, 4 for VI, 6 for VO) when the peer has QoS. */
int aic8800_data_send_class(struct aic8800_data *, const void *, const uint8_t *, size_t, uint64_t, uint64_t, int ahead,
    unsigned ac);
void aic8800_data_observe(struct aic8800_data *, const void *, uint64_t);
/* In-place packing for a stack that builds each frame where it goes. Room is the ordinary frames the worker can pack
 * now: 0 while a transfer has borrowed the request, while an EAPOL frame is in it or while the port is closed. Reserve
 * returns where the next frame's Ethernet header goes, with room for bytes (14 to AIC8800_DATA_ETHERNET_BYTES), or
 * NULL; the payload that follows the header lands 4-byte aligned. Commit packs the frame written there, after the frames
 * already packed, with the same checks and descriptor as aic8800_data_send_class, in access category ac. */
unsigned aic8800_data_room(const struct aic8800_data *);
uint8_t *aic8800_data_reserve(struct aic8800_data *, const void *, size_t bytes);
int aic8800_data_commit(struct aic8800_data *, const void *, size_t bytes, uint64_t now, uint64_t deadline, unsigned ac);
/* Lends the first frames packed, at most allowed (at least 1), to one transfer: writes its end mark and sets
 * request_bytes. Returns the frames lent, 0 when nothing can be lent. */
unsigned aic8800_data_lend(struct aic8800_data *, const void *, unsigned allowed);
/* The packed frames ahead of the data (aic8800_data_send_ahead) at the front, which the frame cap does not hold. */
unsigned aic8800_data_ahead(const struct aic8800_data *);
/* The lent transfer completed: its frames leave, the rest move to the front. DONE when none is left. */
int aic8800_data_sent(struct aic8800_data *, const void *);
enum aic8800_codec_result aic8800_data_response(struct aic8800_data *, const void *,
    const struct aic8800_sdio_response *, uint64_t);
/* Fast in-place receive callback for batch aggregate draining: follow is 1 on
 * continuation subframes of an A-MSDU; last is 1 on a plain MPDU or the final
 * subframe. Return 1 to continue, 0 to abort the drain as a consumer fault. */
typedef int (*aic8800_data_rx_fn)(void *ctx, const struct aic8800_data_frame *frame, int follow, int last);
/* Parses one non-EAPOL 802.11 data record in-place inside mutable record
 * storage (rewriting the 12-byte Ethernet DA/SA directly before the EtherType)
 * and delivers its frame or A-MSDU subframes to cb without staging into
 * d->ethernet. Returns 1 when consumed, 0 without mutating state or record when
 * the caller must fall back to aic8800_data_response (EAPOL, drop, fault, or
 * held record), and -1 if cb returned 0. */
int aic8800_data_drain_inplace(struct aic8800_data *, const void *owner, uint8_t *record, size_t record_bytes,
    uint8_t transport_type, aic8800_data_rx_fn cb, void *ctx);
/* Releases the record, or replaces the view with the next A-MSDU subframe. */
void aic8800_data_consumed(struct aic8800_data *, const void *, const uint8_t *);
void aic8800_data_stop(struct aic8800_data *, const void *, enum aic8800_data_error);
/* An ordinary (not EAPOL) frame still waiting to be sent at its deadline is dropped: the worker finishes it as DONE
 * with result.expired set and stays usable. The owner calls it only while no transfer has borrowed the request. */
int aic8800_data_expire(struct aic8800_data *, const void *, uint64_t now);
#endif
