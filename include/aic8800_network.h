#ifndef SUNSTONE_AIC8800_NETWORK_H
#define SUNSTONE_AIC8800_NETWORK_H
#include "FreeRTOS.h"
#include "queue.h"
#include "FreeRTOS_IP.h"
#include "FreeRTOS_Routing.h"
#include "aic8800_sdio_transport.h"
#include "aic8800_dispatch.h"
#include "aic8800_address_trace.h"
#include <stdatomic.h>
/* The frames queued between the IP task and the radio owner. The owner takes one for the bus once the previous frame's
 * transfer completes, which frees a slot. TCP data that finds the queue full waits in its socket's stream until the
 * owner has taken half of it (aic8800_network.c room), so the IP task never waits on the queue. The queue holds one burst
 * of the stack's transmissions (SEND_REPEATED_COUNT segments per socket check, FreeRTOS_TCP_IP.h), so the IP task writes
 * a burst in one wake and the owner finds the next frame ready after every transfer: a frame's transfer (1,536 bytes at the SD bus's 100 Mbit/s,
 * 123 us) is longer than an owner wake (about 92 us in run 1796810345882506817-37d58d46). The chip's own transmit
 * buffers (its credits) are a second queue ahead of the air; repeating them here would only lengthen the standing
 * queue, at 123 us per frame. */
#define AIC8800_NETWORK_TX_SLOTS 8u
/* The lane ahead of that queue for frames that carry no bulk data and that a peer is waiting on: ARP, ICMP and TCP
 * acknowledgements without payload (aic8800_network.c urgent). The owner takes from it first, so a ping or an ACK waits
 * for at most the frame on the bus, not for a queue of data frames. It is the same size as the data queue. A pure
 * acknowledgement goes instead to the acknowledgement slot below when the slot is empty or holds an earlier one of the
 * same connection. */
#define AIC8800_NETWORK_URGENT_SLOTS 8u
struct aic8800_network_config {
    struct aic8800_sdio_transport *transport;
    struct aic8800_dispatch *dispatcher; /* Optional already-claimed bootstrap dispatcher. */
    uint8_t address[4],netmask[4],gateway[4];
    uint64_t tx_timeout; /* Same counter units as the admitted radio transport. */
    TickType_t queue_timeout;
    /* Exact 1 on success; production cryptographic entropy. random32 may return
     * 0 for a temporary refusal; any other failure closes output. */
    int (*random32)(void *,uint32_t *);
    int (*sequence)(void *,uint32_t,uint16_t,uint32_t,uint16_t,uint32_t *);
    void *entropy_context;
    uint64_t entropy_record;
    /* Zero preserves fixed IPv4. DHCP never falls back to fixed defaults. */
    uint8_t dhcp,dns[4];
    TickType_t address_timeout; /* Finite acquisition bound; <= portMAX_DELAY/2. */
    TickType_t lease_cap; /* Conservative maximum lifetime of each acknowledged lease. */
};
struct aic8800_network_packet {uint64_t generation;TickType_t queued;uint16_t bytes;uint8_t ethernet[1514];};
/* The receive order of the TCP connection that carries data to this station, and the acknowledgements the stack sends
 * on it, kept when the adapter has a timeline (a measurement image) and listed when a phase ends (radio_timeline.h
 * RADIO_TL_TCP_COUNT). The first TCP segment with data names the connection; its peer is never recorded.
 * SEGMENTS: segments with data. OUT_OF_ORDER: those that began beyond the next byte expected, so a gap lay before
 * them, as Linux counts its out-of-order packets (tcp_info rcv_ooopack). FILLS: segments that closed a gap.
 * DUPLICATES: segments holding only bytes already received. RANGES_FULL: out-of-order segments that found the
 * AIC8800_TCP_RANGES ranges taken and were not kept, after which the order counts are approximate. ACKS: pure
 * acknowledgements the stack wrote (the adapter may replace one queued; aic8800_network acks_replaced).
 * WINDOW_MIN, WINDOW_LAST: the smallest and the last window field of those acknowledgements, unscaled.
 * WINDOW_SCALE: the window scale the stack's SYN offered, plus 1 (0: none seen). The receive side runs on the owner
 * and the transmit side on the IP task (both on the owner in the network task's device); each writes only its own
 * counts. */
enum aic8800_tcp_count { AIC8800_TCP_SEGMENTS, AIC8800_TCP_OUT_OF_ORDER, AIC8800_TCP_FILLS, AIC8800_TCP_DUPLICATES,
    AIC8800_TCP_RANGES_FULL, AIC8800_TCP_ACKS, AIC8800_TCP_WINDOW_MIN, AIC8800_TCP_WINDOW_LAST, AIC8800_TCP_WINDOW_SCALE,
    AIC8800_TCP_COUNTS };
#define AIC8800_TCP_RANGES 16u
/* Measures of the connection over an interval, which the image's sampler takes and clears (apps/board/radio.c
 * sample_follow); times in microseconds, kept only when the callers give a time (the network task's device does).
 * SEGMENTS: data segments received. ACKS: pure acknowledgements written. ACK_DELAY: from the oldest data segment an
 * acknowledgement covers reaching the stack to the acknowledgement's write. ACKED: the bytes each newly acknowledges.
 * BUS: from an acknowledgement's write to the end of the bus transfer that carries it. CONFIRM: from its write to the
 * chip's confirmation of that transfer, which marks the 802.11 acknowledgement (docs/radio-data.md). RTT: from the
 * first acknowledgement carrying a timestamp value to the arrival of a data segment that echoes it (RFC 7323), the
 * round trip the sender's clock sees. */
enum aic8800_tcp_sample { AIC8800_TCPS_SEGMENTS, AIC8800_TCPS_ACKS, AIC8800_TCPS_ACK_DELAY_SUM, AIC8800_TCPS_ACK_DELAY_MAX,
    AIC8800_TCPS_ACKED_SUM, AIC8800_TCPS_ACKED_MAX, AIC8800_TCPS_BUS_N, AIC8800_TCPS_BUS_SUM, AIC8800_TCPS_BUS_MAX,
    AIC8800_TCPS_CONFIRM_N, AIC8800_TCPS_CONFIRM_SUM, AIC8800_TCPS_CONFIRM_MAX, AIC8800_TCPS_RTT_N, AIC8800_TCPS_RTT_SUM,
    AIC8800_TCPS_RTT_MIN, AIC8800_TCPS_RTT_MAX, AIC8800_TCPS_COUNT };
#define AIC8800_TCP_STAMPS 32u   /* timestamp values written, the newest kept with their first write */
#define AIC8800_TCP_FLIGHT 128u  /* acknowledgements written and not yet confirmed */
struct aic8800_tcp_trace {
    uint32_t peer, next, start[AIC8800_TCP_RANGES], end[AIC8800_TCP_RANGES];
    uint16_t peer_port, local_port;
    uint8_t have_peer, have_next, ranges, have_ack;
    uint32_t count[AIC8800_TCP_COUNTS];
    uint32_t sample[AIC8800_TCPS_COUNT];
    uint64_t pending_since; /* the first data segment since the last acknowledgement, 0 for none */
    uint32_t last_ack;
    uint32_t stamp[AIC8800_TCP_STAMPS]; uint64_t stamp_at[AIC8800_TCP_STAMPS]; unsigned stamps;
    struct { uint64_t at, frame; } flight[AIC8800_TCP_FLIGHT];
    uint64_t flight_next, flight_bus, flight_confirmed; /* written, past the bus, past confirmation (counts) */
};
/* One Ethernet frame handed to the stack, and one the stack writes, the frame-th the device has committed
 * (aic8800_network.c; the network task's device calls them too, aic8800_netdev.c); now 0 keeps no times. progress
 * gives the frames whose transfer has left on the bus and whose transfer the chip has confirmed. */
void aic8800_tcp_received(struct aic8800_tcp_trace *,const uint8_t *frame,size_t bytes,uint64_t now);
void aic8800_tcp_sent(struct aic8800_tcp_trace *,const uint8_t *frame,size_t bytes,uint64_t now,uint64_t frame_index);
void aic8800_tcp_progress(struct aic8800_tcp_trace *,uint64_t bus_frames,uint64_t confirmed_frames,uint64_t now);
struct aic8800_network {
    struct aic8800_network_config config;
    struct aic8800_dispatch local_dispatcher;
    struct aic8800_dispatch *receive;
    NetworkInterface_t interface;
    NetworkEndPoint_t endpoint;
    QueueHandle_t tx;
    StaticQueue_t tx_queue;
    uint8_t tx_storage[AIC8800_NETWORK_TX_SLOTS*sizeof(struct aic8800_network_packet)];
    QueueHandle_t urgent;
    StaticQueue_t urgent_queue;
    uint8_t urgent_storage[AIC8800_NETWORK_URGENT_SLOTS*sizeof(struct aic8800_network_packet)];
    /* The acknowledgement slot: one pure TCP acknowledgement, replaced by a later one of the same connection that
     * acknowledges more. Acknowledgements are cumulative, so the later one carries everything the replaced one did.
     * With the IP task on its own core, one received burst makes it write an acknowledgement for every second segment
     * faster than the owner takes them. The eight-slot urgent lane refused 193 frames in run
     * 1796856392531798646-cd122e86's download, where the sender's acknowledged bytes stood still for up to 50 ms. A
     * repeated acknowledgement number (a duplicate, which tells the sender of a loss) is never replaced: it goes to the
     * urgent lane. Written by the IP task and taken by the owner inside the kernel's critical section, which excludes
     * across cores. */
    struct aic8800_network_packet ack;
    uint32_t ack_number;
    uint8_t ack_full;
    uint64_t acks_replaced;
    struct aic8800_tcp_trace tcp;
    struct aic8800_network_packet current;
    uint64_t generation,rx_packets,tx_bus_completions,rx_dropped,tx_dropped,tx_refused;
    uint64_t seen_sent,seen_expired; /* the data worker's frames_sent and frames_expired as last counted */
    atomic_uint ready,failed,address_ready,address_failed,address_sequence;
    atomic_uint offline_request,offline_ack,offline,resume_request;
    atomic_uint lost; /* Offline after a clean unsolicited link loss, until resume. */
    unsigned offline_queued; /* Sole IP task; private FIFO marker identity below. */
    uint8_t offline_marker;
    atomic_uint_least32_t address_value,mask_value,gateway_value,dns_value;
    atomic_uint_fast64_t address_started,lease_started,lease_ticks;
    uint32_t leased_address; /* IP task: fixed within each online DHCP lifetime. */
    struct aic8800_address_trace address_trace; /* Owner task: DHCP and DNS frames as they pass (aic8800_address_trace.h). */
    atomic_uint ip_wakes,ip_empty_wakes,ip_cores; /* IP task: its wakes and the cores it woke on (aic8800_network_ip_event). */
    uint8_t initialized,owns_current,active,down_sent,stack_started;
    struct radio_timeline *timeline; /* as the transport's (aic8800_sdio_transport.h) */
    struct aic8800_ceiling *ceiling; /* the driver-level measurement (aic8800_ceiling.h), or NULL */
    uint8_t current_urgent; /* current came from the urgent queue: it goes ahead of the data frames packed unsent */
    atomic_uint room_wanted,room_ready;
    uint64_t room_posts; /* owner: wakes sent to the IP task for room */ /* TCP data waits for room; the IP task is to re-check (aic8800_network.c room) */
};
/* One stack instance for its image lifetime. Fresh storage; sole radio task
 * calls activate/poll. Stack callbacks only enqueue copied packets. Contexts,
 * transport and config spans must remain private and separate. No auto reinit.
 * Activation requires idle DATA and no outstanding SDIO/security TX. Any held
 * RX record transfers with the transport. The native dispatcher copies events
 * and retires unclaimed records; ordinary Ethernet stays with this adapter. */
int aic8800_network_storage_valid(const void *,size_t,const struct aic8800_network_config *);
int aic8800_network_activate(struct aic8800_network *,const struct aic8800_network_config *);
void aic8800_network_poll(struct aic8800_network *);
void aic8800_network_fault(struct aic8800_network *);
int aic8800_network_ready(const struct aic8800_network *);
/* IP-task-only lease checks, called by the existing stack event trace hook. */
void aic8800_network_ip_step(void);
/* Healthy, quiescent lifetime only. IP-task receipt follows actual down
 * processing and every earlier FIFO event. No failed flag is cleared. */
void aic8800_network_ip_event(unsigned,void *);
int aic8800_network_offline(struct aic8800_network *);
/* An unsolicited disconnection indication with nothing outstanding (no packet
 * transfer, Wi-Fi command or security operation) takes the interface offline
 * through the same IP-task fence as aic8800_network_offline instead of faulting.
 * Any outstanding work, unresolved roaming or another generation still faults.
 * True from that point until resume; offline_ready and resume apply unchanged. */
int aic8800_network_lost(const struct aic8800_network *);
/* Frames the adapter holds for transmission: those queued for the radio owner and the one it has taken (0 to
 * AIC8800_NETWORK_TX_SLOTS + 1). */
unsigned aic8800_network_tx_depth(const struct aic8800_network *);
/* The stack's shared pools, for the record: network buffers free now and at their lowest since start, and the IP task's
 * free event-queue entries (a received frame needs one of each). Zero before the stack starts. Any task. */
void aic8800_network_pools(unsigned *free,unsigned *lowest,unsigned *events);
/* Frames the IP task's output gave up on after waiting the queue's whole bound for a slot (a stalled radio). */
/* Nonzero while the queue has room for another frame; IP task only (sunstone_net_tx_room). */
int aic8800_network_tx_room(void);
uint64_t aic8800_network_tx_refused(const struct aic8800_network *);
int aic8800_network_offline_ready(struct aic8800_network *);
int aic8800_network_resume(struct aic8800_network *);
int aic8800_network_address(const struct aic8800_network *,uint8_t [4]);
int aic8800_network_status(const struct aic8800_network *,uint32_t [4]);
#endif
