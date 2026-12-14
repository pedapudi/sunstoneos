#ifndef SUNSTONE_AIC8800_TCP_TRACE_H
#define SUNSTONE_AIC8800_TCP_TRACE_H
#include <stddef.h>
#include <stdint.h>
/* The receive order of the TCP connection that carries data to this station, and the acknowledgements the stack sends
 * on it, kept when the device traces (a measurement image) and listed when a phase ends (radio_timeline.h
 * RADIO_TL_TCP_COUNT). The first TCP segment with data names the connection; its peer is never recorded.
 * SEGMENTS: segments with data. OUT_OF_ORDER: those that began beyond the next byte expected, so a gap lay before
 * them, as Linux counts its out-of-order packets (tcp_info rcv_ooopack). FILLS: segments that closed a gap.
 * DUPLICATES: segments holding only bytes already received. RANGES_FULL: out-of-order segments that found the
 * AIC8800_TCP_RANGES ranges taken and were not kept, after which the order counts are approximate. ACKS: pure
 * acknowledgements the stack wrote.
 * WINDOW_MIN, WINDOW_LAST: the smallest and the last window field of those acknowledgements, unscaled.
 * WINDOW_SCALE: the window scale the stack's SYN offered, plus 1 (0: none seen). Both sides run on the radio owner. */
enum aic8800_tcp_count { AIC8800_TCP_SEGMENTS, AIC8800_TCP_OUT_OF_ORDER, AIC8800_TCP_FILLS, AIC8800_TCP_DUPLICATES,
    AIC8800_TCP_RANGES_FULL, AIC8800_TCP_ACKS, AIC8800_TCP_WINDOW_MIN, AIC8800_TCP_WINDOW_LAST, AIC8800_TCP_WINDOW_SCALE,
    AIC8800_TCP_COUNTS };
#define AIC8800_TCP_RANGES 16u
/* Measures of the connection over an interval, which the image's sampler takes and clears (apps/os/board-radio.c
 * sample_follow); times in microseconds, kept only when the callers give a time (the device does).
 * SEGMENTS: data segments received. ACKS: pure acknowledgements written. ACK_DELAY: from the oldest data segment an
 * acknowledgement covers reaching the stack to the acknowledgement's write. ACKED: the bytes each newly acknowledges.
 * BUS: from an acknowledgement's write to the end of the bus transfer that carries it. CONFIRM: from its write to the
 * chip's confirmation of that transfer, which marks the 802.11 acknowledgement (docs/radio-data.md); kept only when
 * data confirmations are asked for. RTT: from the first acknowledgement carrying a timestamp value to the arrival of a
 * data segment that echoes it (RFC 7323), the round trip the sender's clock sees. */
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
/* One Ethernet frame handed to the stack, and one the stack writes, the frame_index-th the device has committed
 * (aic8800_netdev.c); now 0 keeps no times. progress gives the frames whose transfer has left on the bus and whose
 * transfer the chip has confirmed. */
void aic8800_tcp_received(struct aic8800_tcp_trace *,const uint8_t *frame,size_t bytes,uint64_t now);
void aic8800_tcp_sent(struct aic8800_tcp_trace *,const uint8_t *frame,size_t bytes,uint64_t now,uint64_t frame_index);
void aic8800_tcp_progress(struct aic8800_tcp_trace *,uint64_t bus_frames,uint64_t confirmed_frames,uint64_t now);
#endif
