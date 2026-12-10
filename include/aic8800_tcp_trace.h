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
struct aic8800_tcp_trace {
    uint32_t peer, next, start[AIC8800_TCP_RANGES], end[AIC8800_TCP_RANGES];
    uint16_t peer_port, local_port;
    uint8_t have_peer, have_next, ranges;
    uint32_t count[AIC8800_TCP_COUNTS];
};
/* One Ethernet frame handed to the stack, and one the stack writes (aic8800_netdev.c). */
void aic8800_tcp_received(struct aic8800_tcp_trace *,const uint8_t *frame,size_t bytes);
void aic8800_tcp_sent(struct aic8800_tcp_trace *,const uint8_t *frame,size_t bytes);
#endif
