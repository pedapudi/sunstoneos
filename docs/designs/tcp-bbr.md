# Model-based congestion control for the SunstoneOS TCP

Status: **implemented and host-tested; not yet run on the board.** The results are in
[the TCP's status](../network-tcp.md#the-bottleneck-simulation-compares-the-congestion-controls).

This document is for developers of the SunstoneOS TCP in `network/tcp/` ([the TCP](../network-tcp.md)). It specifies the
TCP's default congestion control, of the BBR family, in `tcp_bbr.c`, `tcp_rate.c` and the pacing code of `tcp_out.c`.
NewReno and CUBIC remain selectable for each connection with `stcp_set_cc`, and for a stack in its parameters. The algorithm is BBRv3 as the IETF draft `draft-ietf-ccwg-bbr-05` describes it (2 March 2026; a copy is at
`~/.cache/sunstoneos/sources/ietf-bbr/`, SHA-256 `816c99cc728b74425f10488bb33ae2622fab585cfb8ab4c18a3ec0d5185aeaa3`). Section numbers below refer to that draft.

## Loss-based control gives 40 Mbit/s on a link that carries 280

NewReno and CUBIC reduce the congestion window at every loss. The site's access point loses about 0.2% of segments at
random, whatever the load. A Linux CUBIC sender to the board then settles at 35 to 40 Mbit/s, which is the Mathis
estimate 1.22 · MSS / (RTT · √p) for that loss rate. A sender that does not reduce at random loss downloads over the
same access point at 282 Mbit/s.

BBR estimates the path instead of reacting to each loss. It measures the rate at which the receiver acknowledges data
and the smallest round-trip time, sends at the measured rate, and keeps about two round trips of data in flight. It
reduces when the loss rate over a round trip exceeds 2%, or when a loss shows that the delivery rate fell. Random loss
of 0.2% is a tenth of that threshold.

## State added to each connection

| State | Size | Purpose |
| --- | --- | --- |
| Delivery counters | 48 bytes | Bytes delivered, the time of the last delivery, the send time of the segment delivered last, bytes ever marked lost, the end of an application-limited period, and the latest sample. |
| Per transmitted segment | 32 bytes, so a record grows from 16 to 48 | The delivery counters when the segment was sent, the bytes in flight after it was sent and the bytes lost before it was sent. |
| Pacing | 24 bytes | The pacing rate, the earliest departure time of the next data segment in nanoseconds, and the pacing deadline. |
| BBR model and state machine | 232 bytes | The fields of sections 2.4 to 2.13 of the draft, without the aggregation estimate. |

The delivery counters and the per-segment fields are kept for every connection, whatever its congestion control, so
`stcp_info` reports a delivery rate for all of them.

## Delivery-rate samples come from the scoreboard on every ACK

The sampler is section 4.1 of the draft, which is `draft-cheng-iccrg-delivery-rate-estimation` carried into the BBR
draft. It reads and writes the per-segment records that RACK and the SACK scoreboard already use.

- **On transmission** of a data segment, first or repeated, its record takes a copy of the delivery counters. When
  nothing is in flight, the time of the last delivery and the first send time are set to now, so idle time is not
  counted as delivery time.
- **On an ACK**, each record that the cumulative acknowledgement removes and each record that a SACK block newly
  covers adds its length to the delivered count. The sample is taken from the record sent most recently among them.
  Its delivered bytes are the growth of the delivered count since that record was sent. Its interval is the longer of
  two times: the time over which those bytes were acknowledged, and the time over which the flight before the segment
  was sent. Taking the longer keeps a burst of compressed ACKs from reading as a high rate.
- **A sample whose interval is shorter than the minimum RTT is discarded.** A TCP acknowledgement does not say which
  transmission of a retransmitted segment arrived, and this test removes the samples that the ambiguity would make too
  high.
- **Application-limited samples are marked.** `stcp_output` marks the connection when it is called and finds less than
  one full segment to send, room in the congestion window, pacing credit and no lost segment waiting. Samples from
  segments sent until that point has been acknowledged carry the mark, and the model uses them only when they exceed
  its estimate. A sender limited by the peer's receive window is not marked: the draft treats the receiver as part of
  the path (4.1.1.3.1). A sender limited by room in the device is not marked either, because the device is then the
  bottleneck.

A peer without SACK reports deliveries only through the cumulative acknowledgement. Its duplicate ACKs are not counted
as deliveries, so samples during its recoveries are low. The maximum filter absorbs them.

## The model: bandwidth, minimum RTT and two inflight bounds

All volumes are bytes and all rates are bytes per second. A round is the time from the transmission of a segment to
its acknowledgement, counted with the delivered count (5.5.1).

- **Maximum bandwidth** is the largest sample of the current and the previous probing cycle (5.5.3). The filter is two
  slots, one per cycle, as in Linux's BBRv3.
- **Minimum RTT** is the smallest RTT sample of the last 10 s, refreshed by ProbeRTT (below). The RTT sample of an ACK
  comes from the most recently sent segment that it acknowledges and that was never retransmitted. RACK keeps its own
  minimum, which this design does not change.
- **The long-term inflight bound** is the volume in flight at which a bandwidth probe last saw more than 2% loss. A
  probe that sees no such loss raises it.
- **The short-term bounds** on bandwidth and inflight follow the delivery rate and delivered volume of the last round
  whenever a round outside a probe has a loss: each becomes the larger of the latest measurement and 0.7 times its
  previous value (5.5.10.3). The next probe discards them.

The bandwidth used for control is the smaller of the maximum bandwidth and its short-term bound. The congestion window
is the estimated bandwidth times the minimum RTT, times the state's window gain. It is at least three pacing quanta and
at least 4 segments, and at most the inflight bounds that the state applies (the table of 5.6.1).

The minimum RTT starts from the handshake's RTT only when the SYN was sent once. After a retransmitted SYN the RTT
comes from the timestamp echo, whose 1 ms clock can read 0, and a minimum that low would hold the window at its floor
for the 10 s of the filter.

## States

The state machine is the draft's (5.3), with its gains:

| State | Pacing gain | Window gain | Leaves when |
| --- | --- | --- | --- |
| Startup | 2.77 | 2 | Three rounds pass without the delivery rate growing 25%, or a round in recovery has six ACKs that marked a loss and more than 2% loss. |
| Drain | 0.5 | 2 | The bytes in flight fall to the estimated bandwidth-delay product, or after three rounds. |
| ProbeBW down | 0.9 | 2 | In flight is below the bandwidth-delay product and below 85% of the long-term bound. |
| ProbeBW cruise | 1.0 | 2 | 2 to 3 s pass, or as many rounds as the window holds segments, at most 63. |
| ProbeBW refill | 1.0 | 2 | One round. |
| ProbeBW up | 1.25 | 2.25 | The delivery rate stops growing for three rounds, or the loss rate exceeds 2%. |
| ProbeRTT | 1.0 | 0.5 | 200 ms and one round with in flight at half the bandwidth-delay product. |

ProbeRTT starts when no RTT sample in 5 s has matched or lowered the 5 s minimum. A connection that goes idle
refreshes the minimum without it.

## Pacing uses the connection's deadline, with one wake per millisecond at most

The pacing rate is the pacing gain times the estimated bandwidth, less 1% (5.6.2). Before the first bandwidth sample it
is 2.77 times the initial window per smoothed RTT.

A connection keeps the earliest departure time of its next data segment, in nanoseconds. Sending a data segment of
`n` bytes moves that time forward by `n` divided by the pacing rate. Microseconds would be too coarse: at 1 Gbit/s a
full segment takes 11.6 µs.

- **`stcp_output` sends a data segment only when the departure time has come.** Pure ACKs, SYNs, resets and window
  probes are not paced. A loss probe is sent when its timer fires and is charged to the pacing credit afterwards.
- **A late pull may catch up by one quantum.** When `stcp_output` is called later than the departure time, the
  departure time is first moved to at most one quantum before now. The connection then sends at most one quantum
  of segments back to back, and its long-run rate stays the pacing rate.
- **When pacing stops a connection that has data, `stcp_output` returns 0 and sets a pacing deadline.** The connection
  leaves the pending list as it does today. `stcp_deadline` includes the pacing deadline, so the connection takes its
  place in the deadline heap and `stcp_timers` returns the deadline to the network task as its next wake. When the
  deadline expires, `stcp_timers` marks the connection pending through the environment's `pending` callback, and the
  task pulls it. The deadline is always later than the time `stcp_output` was called with.
- **The deadline is the time at which a whole quantum may depart.** A quantum is 1 ms of data at the pacing rate and
  at least two segments (5.6.3). A paced connection therefore wakes the task at most once a millisecond for pacing,
  however high the rate.
- **ACKs that arrive between deadlines send what the credit allows** in the pass that processes them. A connection
  whose ACKs arrive more often than once a millisecond, which is the case on the board's link, never waits for the
  pacing deadline.

The interface to the network task does not change. `network/net.c` already sleeps until the time `stcp_timers`
returns and already activates a flow from the `pending` callback. No periodic tick is added.

The quantum is the draft's 1 ms without the draft's 64 KB ceiling, which is the size limit of a segmentation-offload
packet and has no counterpart here. Two measurements support 1 ms on the board. The chip releases frames every
0.54 ms, so finer spacing would not reach the air. A pass of the network task costs 16 µs, so 1,000 pacing wakes a
second cost at most 1.6% of core 0.

The congestion window is at least three quanta (5.5.8.1): one in the device, one in transit, and one that the receiver
has taken as a batch and not yet acknowledged. Without the floor, a path with a round trip under 1 ms would have a
window smaller than the burst the pacer releases.

## Response to loss and to a queue

- **A lost segment never reduces the window by itself.** Entering fast recovery saves the model for an undo and
  changes nothing else. Retransmissions are paced and counted against the window like new data.
- **Loss above 2% during a probe sets the long-term inflight bound** to the volume in flight when the loss rate
  crossed 2%, but not below 0.7 times the current target, and ends the probe (5.5.10.2). Each lost segment is tested
  when it is marked, against the bytes that were in flight when it was sent.
- **Loss outside a probe lowers the short-term bounds** at the end of the round, to the rate and volume the path
  delivered in that round. The path delivers what was sent, less the loss, and the sender paces 1% under its bound, so
  each round with a loss lowers the rate by 1% plus the loss rate. The next probe restores it. At 300 Mbit/s and 7 ms a
  round is 181 segments, so at 0.2% loss about one round in three has a loss: about 21 of the 63 rounds between probes.
  The rate ends a cycle about 22% down and averages about 11% under the lossless rate, which is what the simulation
  shows.
- **A queue is bounded by the window and drained in each cycle.** The window gain of 2 limits a queue that the flow
  builds to about one bandwidth-delay product. Each probing cycle paces at 0.9 until the bytes in flight fall below
  the bandwidth-delay product, and then holds 15% under the long-term bound. A persistent queue from other flows raises
  the RTT above the minimum, the 5 s minimum stops being matched, and ProbeRTT cuts the window to half the
  bandwidth-delay product for 200 ms.
- **A retransmission timeout sets the window to one segment**, as for the other algorithms. The window then grows by
  the bytes each ACK delivers, up to the model's target, and returns to its saved value when the recovery ends.
- **When D-SACKs show a recovery was spurious**, the bounds return to their values from before the recovery
  (5.5.11).
- **After an idle period** the connection keeps its window and paces at the estimated bandwidth (5.4). NewReno and
  CUBIC still restart from the initial window (RFC 5681 4.1).

## Parameters

Every constant of the algorithm is the draft's default. None is fitted to the simulation or to the board.

| Parameter | Value | Purpose |
| --- | --- | --- |
| Startup pacing gain | 2.77 = 4 ln 2 | The smallest gain that doubles the sending rate each round. |
| Window gain | 2; 2.25 in ProbeBW up | Lets the rate double in a round and covers delayed and aggregated ACKs. |
| Drain pacing gain | 0.5 | Removes the queue of Startup, at most one bandwidth-delay product, in about one round. |
| Probe gains | 1.25 up, 0.9 down | The draft derives 0.9 from 1.25 as the smallest value that lets flows converge to equal shares. |
| Loss threshold | 2% in a round | The largest loss rate a probe accepts. The site's random loss, measured at about 0.2%, is a tenth of it. |
| Reduction factor | 0.7 | No single response is stronger than CUBIC's. |
| Headroom | 15% of the long-term bound | Space left for other flows while cruising. |
| Minimum window | 4 segments | Keeps two segments and their ACKs in flight with a receiver that acknowledges every second segment. |
| Time between probes | 2 to 3 s, or at most 63 rounds | A Reno flow of 25 Mbit/s at 30 ms needs about 2 s without loss to regain its rate; randomised so that flows do not probe together. |
| Minimum RTT window, ProbeRTT interval and length | 10 s, 5 s, 200 ms | ProbeRTT costs about 2% of throughput; the interval is fixed by the draft so that flows drain the queue together. |
| Full-pipe test | 25% growth, 3 rounds | Three rounds give the receiver time to open its window. |
| Startup loss exit | 6 loss events in a round | Ignores a single burst of losses. |
| Pacing margin | 1% | Keeps the average rate just under the bottleneck's. |
| Pacing quantum | 1 ms, at least 2 segments | See the pacing section; the draft's default, checked against the chip's 0.54 ms release interval and the 16 µs pass. |
| Window floor in quanta | 3 | See the pacing section. |

## Differences from the draft

- **No aggregation allowance.** The draft adds to the window the largest recent excess of acknowledged bytes over the
  bytes expected at the estimated bandwidth (5.5.9), so that a sender keeps sending through the silence before an
  aggregated ACK. On the board's link the allowance has nothing to cover and costs drops:
  - the chip and the access point deliver in bursts 0.54 ms apart, which the window of two round trips and the floor
    of three quanta, 3 ms of data, already span;
  - the link also pauses for 12 to 49 ms, and the ACKs that follow a pause read as aggregation. The allowance then
    lets the sender fill the queue during the next pause, when the link delivers nothing.

  In the two-endpoint simulation, a download with the allowance lost 1,069 to 1,585 segments at the access point's
  queue in 9 s over three seeds, against 416 to 533 without it and 464 to 583 for NewReno. The download ran at 333 to
  345 Mbit/s with the allowance and 314 to 345 without. An upload was 4% slower with the allowance, and 16% slower
  at 0.2% loss. A path whose ACKs arrive more than a round
  trip and more than 3 ms apart while it still delivers would need the allowance; the board has shown none.
- **The bandwidth filter advances once in a cycle.** The draft's pseudocode for `BBRAdaptLongTermModel` never leaves the
  phase in which it advances the filter, so the filter would advance every round and forget each probe's samples
  within two rounds. Its text (5.5.6) and Linux's BBRv3 advance once, one round after a probe ends, and so does this
  code.
- **No ECN.** This TCP does not negotiate ECN, and the draft leaves BBR's ECN response unspecified (3.7).
- **A segment's send time is the time it was sent.** The draft records the scheduled departure time. The two differ by
  less than one pass of the network task.
- **The Startup loss exit counts ACKs that marked a loss** in the round, as Linux's BBRv3 does. The draft counts
  discontiguous lost ranges, which the scoreboard would have to search for.
- **Without SACK, duplicate ACKs are not counted as deliveries.** The draft allows the estimate (4.1.3.4.1). Every
  peer the board has met negotiates SACK.
- **A spurious retransmission timeout is not undone.** This TCP has no F-RTO for any algorithm.
- **The bandwidth filter is two fixed slots**, one for each cycle, as in Linux, in place of a general windowed-maximum
  filter.

## Checks

- **A scripted test** (`bbr` in `checks/net-tcp.c`) checks the initial pacing rate, that the sender is never ahead of
  its rate by more than a quantum, the pacing deadline through `stcp_deadline` and `stcp_timers`, the delivery-rate
  samples of cumulative and selective ACKs, the application-limited mark, and that a loss does not reduce the window.
- **The bottleneck simulation** (`checks/net-tcp-bottleneck-sim.c`) has a queue drained at a fixed rate, a propagation
  delay, random loss and several flows. `checks/net-tcp.py` asserts three results of it at 300 Mbit/s and 7 ms: the
  goodput with 0.2% random loss, the share and queue time beside a CUBIC flow in a 32-packet queue, and the goodput
  and queue time after the rate falls to a third.
- **The two-endpoint simulation** of the chip's bursts (`checks/net-tcp-sim.c`) runs uploads and downloads with BBR.
- **The Linux interoperation check** (`checks/net-tcp-linux.py`) runs this TCP's BBR against Linux's CUBIC and
  against Linux's BBR.
