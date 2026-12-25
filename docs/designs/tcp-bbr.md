# Model-based congestion control for the SunstoneOS TCP

Bottleneck Bandwidth and Round-trip propagation time (BBR) version 3 is the
default congestion control algorithm on the board. The network task page
records the Local Area Network (LAN) upload results
([board results](../network-task.md)) and the TCP page records the bottleneck
simulations
([simulation results](../network-tcp.md#the-bottleneck-simulation-compares-the-congestion-controls)).

This document specifies the BBRv3 implementation in `network/tcp/`
([the SunstoneOS TCP](../network-tcp.md)), covering `tcp_bbr.c`, `tcp_rate.c`,
and the pacing logic in `tcp_out.c`. NewReno and CUBIC remain selectable per
connection through `stcp_set_cc` and per stack through `struct stcp_params`.
The implementation follows Internet Engineering Task Force (IETF) draft
`draft-ietf-ccwg-bbr-05` (2 March 2026, cached at
`~/.cache/sunstoneos/sources/ietf-bbr/`, SHA-256
`816c99cc728b74425f10488bb33ae2622fab585cfb8ab4c18a3ec0d5185aeaa3`). Section
numbers below refer to that draft.

## Loss-based control gives 40 Mbit/s on a link that carries 280

Loss-based congestion control algorithms such as NewReno and CUBIC treat every
lost segment as congestion and reduce the congestion window (`cwnd`). On the
bench access point, about 0.2% of segments are lost at random regardless of
load. Under that loss rate, a Linux CUBIC sender settles at 35 to 40 Mbit/s,
matching the Mathis formula `1.22 · MSS / (RTT · √p)` where `MSS` is the
Maximum Segment Size, `RTT` is the Round-Trip Time, and `p` is the loss
probability. A sender that avoids cutting its window on isolated random losses
downloads over the same access point at 282 Mbit/s.

BBR models the network path directly instead of reacting to every lost packet.
It measures the rate at which the receiver acknowledges bytes and the minimum
RTT, paces segments at the measured rate, and keeps roughly two round trips of
data in flight. It lowers its bounds only when loss over a round trip exceeds
2% or when a loss coincides with a drop in delivery rate. Random 0.2% loss is
one tenth of that threshold.

## State added to each connection

| State | Size | Purpose |
| --- | --- | --- |
| Delivery counters | 48 bytes | Bytes delivered, time of the last delivery, send time of the segment delivered last, bytes ever marked lost, end of an application-limited period, and the latest sample. |
| Per transmitted segment | 32 bytes (record grows from 16 to 48 bytes) | Delivery counters when the segment was sent, bytes in flight after it was sent, and bytes lost before it was sent. |
| Pacing | 24 bytes | Pacing rate, earliest departure time of the next data segment in nanoseconds, and pacing deadline. |
| BBR model and state machine | 256 bytes | Model fields from sections 2.4 to 2.13 of the draft. |

Every connection keeps the delivery counters and per-segment fields regardless
of its congestion control algorithm so `stcp_info` always reports a delivery
rate.

## Delivery-rate samples come from the scoreboard on every ACK

The delivery-rate sampler implements draft section 4.1
(`draft-cheng-iccrg-delivery-rate-estimation`). It shares the per-segment
scoreboard records already maintained for Recent Acknowledgement (RACK) and
Selective Acknowledgement (SACK).

- **On transmission** of any new or retransmitted data segment, its record
  copies the current delivery counters. When nothing is in flight, the last
  delivery time and first send time reset to the current timestamp so idle gaps
  never count as delivery time.
- **On an Acknowledgement (ACK)**, every record removed by the cumulative ACK
  and every record newly covered by a SACK block adds its length to the
  delivered byte count. The sampler picks the most recently sent record among
  them. Its delivered volume is the increase in delivered bytes since that
  record was transmitted. Its interval is the larger of the acknowledgement
  interval and the send interval across the prior flight, preventing a burst of
  compressed ACKs from inflating the estimated rate.
- **Implausibly short samples are discarded.** Any sample whose interval is
  shorter than the minimum RTT is ignored because TCP ACKs do not identify
  which transmission of a retransmitted segment arrived.
- **Application-limited samples are marked.** `stcp_output` marks the
  connection when less than one full segment is ready to send despite room in
  the congestion window, available pacing credit, and no pending
  retransmissions. Samples from segments sent before that point is acknowledged
  carry the application-limited mark and update the model only when they exceed
  the current estimate. A sender limited by the peer's receive window is left
  unmarked because the draft treats the receiver as part of the path
  (section 4.1.1.3.1). A sender limited by device transmit room is also left
  unmarked because the local link is the bottleneck.

A peer without SACK reports deliveries through cumulative ACKs alone. Duplicate
ACKs are excluded from delivered counts, so samples during recovery read low
and the maximum bandwidth filter absorbs them.

## The model: bandwidth, minimum RTT and two inflight bounds

All volumes are measured in bytes and all rates in bytes per second. One round
is the elapsed time from transmitting a segment to receiving its
acknowledgement, tracked via the delivered byte counter (section 5.5.1).

- **Maximum bandwidth** is the largest delivery-rate sample from the current
  and previous probing cycles (section 5.5.3), held in a two-slot filter like
  Linux BBRv3.
- **Minimum RTT** is the smallest RTT sample observed over the last 10 seconds,
  refreshed by ProbeRTT. An ACK supplies an RTT sample from the most recently
  sent, never-retransmitted segment it acknowledges. RACK keeps its own
  separate minimum RTT.
- **Long-term inflight bound (`inflight_hi`)** records the inflight volume at
  which a bandwidth probe exceeded 2% loss. A probe that finishes without
  exceeding 2% loss raises this bound.
- **Short-term bounds (`bw_lo` and `inflight_lo`)** track the delivery rate and
  delivered volume of the last round whenever loss occurs outside a probe. Each
  updates to the larger of the latest measurement and 0.7 times its previous
  value (section 5.5.10.3), and the next probe clears both bounds.
- **Aggregation allowance (`extra_acked`)** tracks the largest excess of
  acknowledged bytes above the bytes expected at the estimated bandwidth over
  the last 10 rounds, or 1 round during Startup (section 5.5.9). Adding this
  allowance to the congestion window lets the sender keep transmitting across
  quiet intervals between aggregated ACKs, where the sender would otherwise
  stall before a probe can place more data in flight. On the board without this
  allowance, uploads ran at 21 to 58 Mbit/s compared with 98 to 205 Mbit/s
  under CUBIC. With the aggregation allowance restored and data transmit
  confirmations disabled, a board LAN upload reached 201 Mbit/s
  ([the network task](../network-task.md#on-the-board)).

The effective control bandwidth is the smaller of the maximum bandwidth and the
short-term bandwidth bound. The congestion window equals the control bandwidth
multiplied by the minimum RTT and the current state's window gain, plus the
aggregation allowance. It stays at least three pacing quanta and at least 4
segments, and stays within the inflight bounds active for the current state
(draft section 5.6.1).

The minimum RTT initializes from the handshake RTT only when the SYN segment
was never retransmitted. After a retransmitted SYN, the RTT comes from the
1 ms timestamp echo, which can read 0 and would pin the window at its floor for
the full 10-second filter window.

## States

The state machine follows draft section 5.3 with its standard gains.

| State | Pacing gain | Window gain | Leaves when |
| --- | --- | --- | --- |
| Startup | 2.77 | 2 | Three rounds pass without the delivery rate growing by 25%, or a recovery round sees six ACKs marking loss and more than 2% loss. |
| Drain | 0.5 | 2 | Bytes in flight fall to the estimated Bandwidth-Delay Product (BDP), or three rounds pass. |
| ProbeBW down | 0.9 | 2 | Bytes in flight fall below both the BDP and 85% of the long-term bound. |
| ProbeBW cruise | 1.0 | 2 | 2 to 3 seconds pass, or as many rounds pass as the window holds segments, capped at 63 rounds. |
| ProbeBW refill | 1.0 | 2 | One round completes. |
| ProbeBW up | 1.25 | 2.25 | Delivery rate stops growing for three rounds, or the loss rate exceeds 2%. |
| ProbeRTT | 1.0 | 0.5 | 200 ms and one round pass with bytes in flight at half the BDP. |

ProbeRTT triggers when no RTT sample in 5 seconds has matched or lowered the
current minimum. An idle connection refreshes its minimum RTT without entering
ProbeRTT.

## Pacing uses the connection's deadline, with one wake per millisecond at most

The pacing rate is the pacing gain multiplied by the control bandwidth, reduced
by a 1% margin (section 5.6.2). Before the first bandwidth sample arrives, the
pacing rate equals 2.77 times the initial window divided by the smoothed RTT.

Each connection tracks the earliest departure time of its next data segment in
nanoseconds. Transmitting `n` bytes advances that departure time by `n` divided
by the pacing rate. Nanosecond resolution avoids rounding error at high link
speeds because a full 1,448-byte segment at 1 Gbit/s takes 11.6 µs.

- **Data segments wait for their departure time.** `stcp_output` transmits a
  data segment only once the departure time has passed. Pure ACKs, SYNs,
  resets, and zero-window probes bypass pacing. A tail loss probe departs when
  its timer fires and is charged against pacing credit afterwards.
- **Late pulls catch up by at most one quantum.** If `stcp_output` runs after
  the scheduled departure time, the departure time clamps to at most one
  quantum in the past. The connection emits at most one quantum back to back
  while preserving the long-term pacing rate.
- **Pacing waits reuse the existing timer heap.** When pacing holds back ready
  data, `stcp_output` returns `0`, removes the connection from the pending
  list, and sets a pacing deadline strictly in the future. `stcp_deadline`
  includes that deadline in the stack's binary heap, so `stcp_timers` returns
  it as the network task's next wake time and invokes the environment's
  `pending` callback when it expires.
- **Deadlines wake at most once per millisecond per connection.** A pacing
  quantum holds 1 ms of data at the pacing rate, with a floor of two segments
  (section 5.6.3), and the deadline waits until a full quantum can depart.
  Incoming ACKs also trigger `stcp_output`. The `pacing_waits` counter tracks
  every output call stopped by pacing, including calls triggered by ACKs.
- **Frequent ACKs eliminate pacing wakes.** ACKs arriving between deadlines
  transmit whatever pacing credit allows during the same network pass. On the
  board's Wi-Fi link, ACKs arrive more frequently than once per millisecond, so
  active connections rarely wait for a pacing deadline.

The network task interface stays unchanged. `network/net.c` already sleeps
until the deadline returned by `stcp_timers` and reactivates flows through the
`pending` callback without any periodic tick.

The 1 ms quantum omits the draft's 64 KiB cap because that cap reflects host
segmentation-offload packets that do not exist here. Two board measurements
justify 1 ms. The Wi-Fi chip releases transmit buffers every 0.54 ms, so finer
pacing cannot reach the air, and one network pass costs about 16 µs, bounding
1,000 pacing wakes per second to at most 1.6% of one core.

The congestion window floor of three pacing quanta (section 5.5.8.1) keeps one
quantum queued in the device, one in transit, and one waiting at the receiver
for acknowledgement. Without this floor, paths with sub-millisecond RTTs would
shrink the window below a single pacer burst.

## Response to loss and to a queue

- **Isolated loss leaves the window intact.** Entering fast recovery saves the
  BBR model for a possible undo without reducing `cwnd`. Retransmissions are
  paced and counted against `cwnd` like new data.
- **Probe loss above 2% sets the long-term bound.** Each segment marked lost is
  checked against the bytes in flight when it was sent. Crossing 2% loss during
  a probe ends the probe and sets `inflight_hi` to that inflight volume,
  floored at 0.7 times the current target (section 5.5.10.2).
- **Non-probe loss lowers the short-term bounds.** At the end of a non-probe
  round with loss, `bw_lo` and `inflight_lo` drop to that round's delivered
  rate and volume. Because the sender paces 1% below its bound, each lossy
  round reduces the rate by 1% plus the loss rate until the next probe restores
  it. At 300 Mbit/s and 7 ms RTT, a round carries 181 segments, so 0.2% random
  loss hits roughly one in three rounds (about 21 of the 63 rounds between
  probes). The rate ends a cycle about 22% down and averages about 11% below
  the lossless rate, matching the bottleneck simulation.
- **Queues are bounded and drained periodically.** A window gain of 2 caps
  self-inflicted queuing to roughly one BDP. Each ProbeBW cycle paces at 0.9
  until inflight drops below the BDP, then cruises 15% below `inflight_hi`.
  When standing queues from competing flows keep RTT above the minimum for 5
  seconds, ProbeRTT cuts `cwnd` to half the BDP for 200 ms.
- **Retransmission timeouts drop `cwnd` to one segment.** As in NewReno and
  CUBIC, `cwnd` then grows by each acknowledged byte up to the model target and
  restores its saved value once recovery ends.
- **Duplicate SACKs (D-SACKs) undo spurious reductions.** When D-SACKs prove a
  recovery was spurious, the model restores its pre-recovery bounds
  (section 5.5.11).
- **Idle periods keep the estimate.** After being idle, a BBR connection keeps
  its window and paces at its estimated bandwidth (section 5.4), whereas
  NewReno and CUBIC restart from the initial window (RFC 5681 section 4.1).

## Parameters

Every constant uses the draft's default value without tuning to the simulation
or the board.

| Parameter | Value | Purpose |
| --- | --- | --- |
| Startup pacing gain | `2.77` (`4 ln 2`) | Smallest gain that doubles the sending rate each round. |
| Window gain | `2` (`2.25` in ProbeBW up) | Allows the rate to double in one round and absorbs delayed and aggregated ACKs. |
| Drain pacing gain | `0.5` | Clears Startup's queue (at most one BDP) in roughly one round. |
| Probe gains | `1.25` up, `0.9` down | Draft derives `0.9` from `1.25` as the smallest value that lets flows converge to equal shares. |
| Loss threshold | `2%` per round | Highest loss rate accepted during a probe. Bench random loss (about 0.2%) is one tenth of this value. |
| Reduction factor | `0.7` | Keeps single reductions no steeper than CUBIC. |
| Headroom | `15%` of `inflight_hi` | Capacity left for competing flows during ProbeBW cruise. |
| Minimum window | `4` segments | Keeps two segments and their ACKs in flight with a receiver acknowledging every second segment. |
| Time between probes | `2` to `3` s, or at most `63` rounds | Matches the roughly 2 seconds a 25 Mbit/s, 30 ms Reno flow needs without loss to recover, randomized to desynchronize flows. |
| Minimum RTT window, ProbeRTT interval and duration | `10` s, `5` s, `200` ms | ProbeRTT costs about 2% throughput and uses a fixed interval so competing flows drain queues together. |
| Full-pipe test | `25%` growth over `3` rounds | Gives the receiver three rounds to open its advertised window. |
| Startup loss exit | `6` loss events in a round | Prevents a single short burst of losses from ending Startup early. |
| Pacing margin | `1%` | Keeps the average sending rate just below the bottleneck rate. |
| Aggregation window | `10` rounds | Remembers the largest recent ACK burst across multiple probing cycles. |
| Pacing quantum | `1` ms, at least `2` segments | Draft default, validated against the chip's 0.54 ms release interval and 16 µs network pass. |
| Window floor in quanta | `3` | Keeps one quantum in the device, one in transit, and one at the receiver. |

## Differences from the draft

- **The bandwidth filter advances once per cycle.** The draft's pseudocode for
  `BBRAdaptLongTermModel` never exits its filter-advance phase, which would
  discard probe samples within two rounds. Both the draft prose (section 5.5.6)
  and Linux BBRv3 advance once, one round after a probe finishes, and this
  implementation matches them.
- **No Explicit Congestion Notification (ECN).** SunstoneOS TCP does not
  negotiate ECN, and the draft leaves BBR's ECN handling unspecified
  (section 3.7).
- **Segment send time records actual transmission time.** The draft records the
  scheduled departure time. The two differ by less than one pass of the network
  task.
- **Startup loss exit counts loss-marking ACKs.** Like Linux BBRv3, this code
  counts ACKs that mark a loss in the round rather than scanning the scoreboard
  for discontiguous lost ranges.
- **Duplicate ACKs without SACK do not count as deliveries.** Although the
  draft permits estimating deliveries from duplicate ACKs (section 4.1.3.4.1),
  every tested peer negotiates SACK.
- **Spurious retransmission timeouts are not undone.** SunstoneOS TCP omits
  Forward RTO-Recovery (F-RTO) across all congestion control algorithms.
- **Fixed-slot maximum filters.** The bandwidth filter uses two single-cycle
  slots and the aggregation filter uses two five-round slots, matching Linux
  instead of a general windowed-maximum filter.

## Checks

- **Scripted unit tests** (`bbr` in `checks/net-tcp.c`) verify initial pacing
  rate, burst clamping to one quantum, pacing deadlines via `stcp_deadline` and
  `stcp_timers`, delivery-rate sampling on cumulative and selective ACKs,
  application-limited marking, and unchanged `cwnd` on an isolated loss.
- **Bottleneck simulation** (`checks/net-tcp-bottleneck-sim.c`) models a
  fixed-rate draining queue, propagation delay, random loss, and multiple
  flows. `checks/net-tcp.py` checks three targets at 300 Mbit/s and 7 ms RTT.
  Those targets are goodput under 0.2% random loss, share and queuing delay
  beside a CUBIC flow in a 32-packet queue, and goodput and queuing delay after
  link rate drops by two thirds.
- **Two-endpoint chip simulation** (`checks/net-tcp-sim.c`) runs BBR uploads
  and downloads under the Wi-Fi chip's measured burst and pause timing.
- **Linux interoperation check** (`checks/net-tcp-linux.py`) tests SunstoneOS
  TCP running BBR against a QEMU Linux guest running both CUBIC and BBR.
