# The SunstoneOS TCP

SunstoneOS links its own Transmission Control Protocol (TCP) into every OS
image built with `SUNSTONE_RADIO=ON`. The network task runs it above lwIP's
IPv4 layer, and shared-ring sockets expose connections to applications
([the network task](network-task.md)). Board runs cover Local Area Network
(LAN) transfers, HTTP downloads, and Secure Shell (SSH).

The implementation lives in `network/tcp/` as roughly 4,000 lines of standalone
C11 that depend only on standard C headers. It accepts TCP segments with their
IPv4 pseudo-header addresses and a monotonic microsecond clock, and emits TCP
segments on demand. Because it carries zero OS dependencies, host checks
compile the exact files linked into board images. Paths beginning with `linux:`
refer to Linux commit `e844957` cached under
`~/.cache/sunstoneos/sources/linux-net/linux/` as a behavioral reference only,
with no GPL code copied.

## A socket is two rings indexed by sequence number

Every connection owns a transmit ring (TX ring) and a receive ring (RX ring)
sized by the caller at open time, limited only by available memory. Each stream
byte with sequence number `s` sits at `s mod ring_size`, eliminating separate
segment buffers and linked lists.

- **Retransmissions read directly from the TX ring.** Sent data stays in place
  until cumulatively acknowledged, and any retransmission copies it again from
  the ring.
- **Out-of-order data writes straight to its final RX slot.** A sorted table of
  received ranges beyond the hole generates Selective Acknowledgement (SACK)
  blocks and detects when the gap fills.
- **Receive window equals free RX ring space.** Window scaling (RFC 7323)
  selects the smallest shift (at most 14) covering the RX ring. A ring larger
  than the maximum scaled window can still buffer more data than a peer can
  keep in flight at once.

The sender keeps one 48-byte scoreboard record per transmitted segment storing
sequence number, length, flags, transmit timestamp, and delivery counters for
loss recovery, Round-Trip Time (RTT) sampling, and delivery-rate estimation.
The scoreboard starts at 1 record per 1,024 TX ring bytes plus 16 entries and
doubles as needed. The receive range table holds 1 entry per 512 RX ring bytes
plus 4 entries and discards out-of-order segments requiring a new entry when
full, as RFC 9293 permits.

The stack interface lives in [network/tcp/tcp.h](../network/tcp/tcp.h).

- `stcp_input` validates the checksum and processes one incoming segment.
- `stcp_pending` identifies a connection with outbound work, and `stcp_output`
  writes its next segment directly into a caller-provided frame buffer while
  computing the checksum during the copy from the TX ring. Pulling output on
  demand lets the network task schedule flows by priority, and the `pending`
  environment callback alerts the task when a connection becomes runnable.
- `stcp_timers` runs every expired one-shot deadline (retransmission timeout,
  delayed ACK, keepalive, pacing) and returns the next earliest deadline.
  Connections sit in a binary min-heap ordered by earliest deadline, so timer
  processing scales with expired entries rather than total connections. When
  pacing pauses a connection, `stcp_output` returns `0` and `stcp_timers` marks
  it pending once a quantum can depart.
- `stcp_rings` hands the TX and RX rings to the network task, and
  `STCP_EV_FREE` signals that a connection is about to be freed.
- `stcp_send`, `stcp_recv`, and the zero-copy reserve, commit, peek, and
  consume functions move stream data. Public application calls copy through the
  network task's shared rings.

Incoming segments mark a connection as needing an acknowledgement, which goes
out at the next `stcp_output` call after the whole receive batch completes. A
20-segment receive burst therefore produces one ACK.

## Protocol behaviour and its sources

| Behaviour | Source | Scripted test in `checks/net-tcp.c` |
| --- | --- | --- |
| Handshake, simultaneous open, state machine, closing, TIME-WAIT | RFC 9293 3.5, 3.6, 3.10 | `active_open`, `passive_open`, `syn_sent_checks`, `close` |
| Reset to segments for no connection, checksum | RFC 9293 3.10.7.1, RFC 1071 | `closed_port`, `checksum_copy` |
| Initial sequence numbers by SipHash-2-4 of the four-tuple | RFC 6528 | `isn` |
| Acceptability, window trimming, receiver Silly Window Syndrome (SWS) avoidance | RFC 9293 3.8.6.2.2, 3.10.7.4 | `receive_window` |
| Delayed ACK, one ACK per batch, window update after a read | RFC 9293 3.8.6.3, `linux:net/ipv4/tcp.c:1596-1611` | `data_in_order` |
| Nagle algorithm and `nodelay` | RFC 9293 3.7.4 | `nagle` |
| Default Maximum Segment Size (MSS) 536 when peer offers none | RFC 9293 3.7.1 | `mss_default` |
| Zero-window probes with back-off | RFC 9293 3.8.6.1 | `window_scale_and_probe` |
| Keepalive and failure after 3 min handshake or 100 s unacknowledged data | RFC 9293 3.8.3, 3.8.4 | `keepalive_and_timeouts` |
| Window scale, timestamps, Protection Against Wrapped Sequences (PAWS) | RFC 7323 2, 3, 5 | `active_open`, `window_scale_and_probe`, `timestamps` |
| Blind reset, SYN, and ACK checks | RFC 5961 3, 4, 5 | `rfc5961` |
| SACK and Duplicate SACK (D-SACK) as receiver | RFC 2018 4, RFC 2883 4 | `out_of_order` |
| SACK loss recovery | RFC 6675 5 | `sack_recovery` |
| Recent Acknowledgement (RACK) loss detection, reordering window, D-SACK adaptation | RFC 8985 6 | `rack_reordering` |
| Tail Loss Probe (TLP) | RFC 8985 7 | `tlp`, `tlp_single_loss` |
| RTT estimation, Retransmission Timeout (RTO), and back-off | RFC 6298 2, 5 | `rtt_and_rto` |
| NewReno for peers without SACK | RFC 5681 3.2, RFC 6582 3.2 | `newreno` |
| Slow start by bytes acknowledged, initial window 10, restart after idle | RFC 5681 3.1, 4.1, RFC 6928 | `slow_start_and_idle` |
| CUBIC | RFC 9438 | `cubic` |
| BBR (default) with delivery-rate sampling, deadline pacing, and tolerance of isolated loss | `draft-ietf-ccwg-bbr-05` 4.1, 5, [BBR design](designs/tcp-bbr.md) | `bbr`, and simulations |
| Undo of spurious reduction proved by D-SACKs | RFC 3708 3, `linux:net/ipv4/tcp_input.c:2959-2972` | simulation and Linux runs |
| Listen backlog | | `backlog` |

Each scripted test prints the RFC sections it verifies. Where RFCs leave room
for policy, this stack adopts Linux conventions adapted to the Wi-Fi link.

- **BBR is the default congestion control**, while NewReno and CUBIC remain
  selectable per stack or via `stcp_set_cc`. Loss-based algorithms cut their
  window on every drop, holding throughput near 40 Mbit/s under the bench
  access point's 0.2% random loss ([BBR design](designs/tcp-bbr.md)). Only BBR
  paces segments. Scripted unit tests other than `bbr` use NewReno or CUBIC to
  check exact window arithmetic. On the 7 ms RTT bench LAN, NewReno uploads
  that lost a segment in their first flight grew by only 1 segment per round
  trip, finishing 4 MiB uploads at 73 to 97 Mbit/s versus 273 to 291 Mbit/s
  without an early loss (runs `1796880281152042978-d6571ac0`,
  `1796880372080249827-5fe78a59`, and `1796880172691683106-f5644b8a`).
- **Minimum RTO of 200 ms** (`linux:include/net/tcp.h:162`). RFC 6298
  recommends 1 second, while a floor below 200 ms would fire spuriously across
  the Wi-Fi chip's 12 to 49 ms buffer-release pauses.
- **Bounded FIN-WAIT-2 after release.** Once the peer acknowledges our FIN, an
  application may keep reading indefinitely. After the application releases the
  socket, TCP waits for the peer's FIN for at most one TIME-WAIT interval
  (60 seconds by default) from that acknowledgement so a missing FIN cannot pin
  both rings forever.
- **Delayed ACK cap of 40 ms** (`linux:include/net/tcp.h:154`).
- **RACK uses only the `min_RTT` test for retransmitted segments**
  (`linux:net/ipv4/tcp_input.c:1620-1646`). Because RFC 7323 section 4.3 does
  not update `TS.Recent` on out-of-order packets, rejecting SACKs whose
  timestamp echo predates a retransmission would discard valid SACKs for
  retransmissions beyond a hole.
- **Immediate first retransmit on entering recovery** (RFC 6675 section 5 step
  4.3), even when the pipe is full, and similarly after a NewReno partial ACK
  (RFC 6582 section 3.2 step 5).
- **Retransmissions beyond a shrunken peer window wait** unless the segment is
  the first unacknowledged segment (`linux:net/ipv4/tcp_output.c:3657-3666`).
- **Congestion window (`cwnd`) grows only while congestion-limited** (RFC 7661,
  `linux:include/net/tcp.h:1658-1670`), preventing quiet senders from inflating
  `cwnd`.
- **Duplicate ACKs without SACK count as one delivered segment** in NewReno,
  matching Linux's `tcp_add_reno_sack` (`linux:net/ipv4/tcp_input.c:2489`).
- **Window reductions start from `min(FlightSize, cwnd)`.** RFC 5681 uses
  `FlightSize`, which counts SACKed bytes beyond a hole and can exceed `cwnd`
  under a large peer window, causing a reduction to raise `cwnd`. Linux reduces
  from `cwnd` (`linux:net/ipv4/tcp_cong.c:518-523`, `tcp_cubic.c:352`). In a
  10-second simulated download without receive reordering, reducing from
  `FlightSize` alone caused 250,781 retransmissions versus 956 with the smaller
  value. The `reduction_with_open_hole` test verifies this rule.
- **Windowed 10-second minimum RTT** matching Linux BBR
  (`linux:net/ipv4/tcp_bbr.c:136`) so connections adapt when routed onto a
  longer path.

## The two-endpoint simulation

`checks/net-tcp-sim.c` runs two SunstoneOS TCP stacks against each other in
simulated time. Endpoint A models the board, taking all frames arrived during
its previous pass as one batch and spending 16 µs per pass plus 4.2 µs per
frame (network stack design section 7). Endpoint B models a wired host behind
the access point. Path timing matches measured AIC8800 behavior
([radio data](radio-data.md),
[radio service stages](designs/radio-service-stages.md)).

- **Upload path.** Host admits at most 64 frames into the chip, which releases
  16 to 32 frames every 0.54 ms with a 12 to 49 ms pause after 1% of releases.
- **Download path.** Access-point queue holds 256 frames, tail-drops on
  overflow, and releases in identical bursts.
- **Both directions.** 1 ms one-way propagation delay, with optional random
  loss or 0.2 to 3 ms reordering applied to the data direction.

A second `nodelay` connection sends a 64-byte control message every 10 ms
alongside the bulk stream while every byte is verified. Results below cover
10-second runs after a 1-second warmup, labeled by the sender's congestion
control.

| Run | Throughput | Retransmitted | Recoveries (undone) | Control p50 / p99 |
| --- | --- | --- | --- | --- |
| Upload, no loss, NewReno | 337.6 Mbit/s | 0% | 0 | 2.5 / 45.2 ms |
| Upload, no loss, BBR | 342.8 Mbit/s | 0% | 0 | 2.5 / 44.9 ms |
| Upload, 0.2% loss, NewReno | 97.4 Mbit/s | 0.21% | 171 (0) | 1.5 / 4.3 ms |
| Upload, 0.2% loss, CUBIC | 92.7 Mbit/s | 0.23% | 173 (0) | 1.5 / 5.2 ms |
| Upload, 0.2% loss, BBR | 329.4 Mbit/s | 0.22% | 460 (0) | 2.2 / 45.1 ms |
| Upload, 1% loss, NewReno | 44.9 Mbit/s | 0.99% | 343 (0) | 1.5 / 4.6 ms |
| Upload, 1% loss, CUBIC | 42.7 Mbit/s | 1.01% | 333 (0) | 1.5 / 14.6 ms |
| Upload, 1% loss, BBR | 324.0 Mbit/s | 1.08% | 1,140 (2) | 1.7 / 54.9 ms |
| Upload, 2% reordered, NewReno | 296.7 Mbit/s | 0.02% | 66 (38) | 1.8 / 41.4 ms |
| Upload, 2% reordered, BBR | 297.4 Mbit/s | 0.07% | 91 (50) | 2.5 / 45.9 ms |
| Download, no loss, NewReno | 335.0 Mbit/s | 0.03% | 12 (0) | 4.0 / 80.5 ms |
| Download, no loss, BBR | 318.2 Mbit/s | 0.20% | 37 (0) | 4.5 / 61.0 ms |
| Download, 0.2% loss, NewReno | 94.2 Mbit/s | 0.23% | 172 (0) | 1.5 / 21.1 ms |
| Download, 0.2% loss, BBR | 316.4 Mbit/s | 0.34% | 424 (0) | 2.6 / 66.9 ms |
| Download, 1% loss, NewReno | 43.9 Mbit/s | 1.03% | 341 (0) | 1.5 / 14.6 ms |
| Download, 1% loss, BBR | 301.4 Mbit/s | 1.02% | 1,160 (2) | 1.5 / 43.5 ms |
| Download, 2% reordered, NewReno | 300.3 Mbit/s | 0.03% | 94 (66) | 1.7 / 50.2 ms |
| Download, 2% reordered, BBR | 312.1 Mbit/s | 0.26% | 105 (23) | 3.9 / 65.7 ms |

No run suffered a retransmission timeout. Under random loss, NewReno and CUBIC
follow the Mathis limit `1.22 · MSS / (RTT · √p)`, giving 45 Mbit/s at 1% loss
and 3 ms RTT and roughly 2.2 times that at 0.2% loss. BBR retains at least 94%
of its lossless rate because neither loss rate crosses its 2% probe threshold.
Because BBR retransmits without cutting `cwnd`, its recovery count equals its
loss count, and control p99 stays set by the chip pauses because the chip stays
full. Under 2% reordering, NewReno loses 10% to 12% because RACK expands its
reordering window only after the first D-SACK, allowing early reorderings to
halve `cwnd` until undo restores it.

The simulated chip moves roughly 30,000 frames/s compared with 21,900 frames/s
measured on hardware at `Q` = 64 (218 to 243 Mbit/s). Because the simulator is
not fitted to the board's exact speed, these numbers compare TCP algorithms
under the measured burst pattern rather than predicting physical board rates.

### The ACK policy shapes the sender's bursts but not the drops

Because board downloads lose frames when the access-point queue overflows, this
experiment compares a receiver acknowledging once per batch against one
acknowledging every second segment across three 10-second NewReno seeds.

| Access point queue | ACK policy | Throughput (Mbit/s) | Drops at queue | Mean data segments per ACK |
| --- | --- | --- | --- | --- |
| 256 frames | One per batch | 326, 337, 341 | 464, 511, 583 | 23.8 |
| 256 frames | Every second segment | 311, 336, 340 | 425, 485, 688 | 2.0 |
| 64 frames | One per batch | 294, 295, 303 | 1,997, 2,083, 2,183 | 18.7 to 19.0 |
| 64 frames | Every second segment | 275, 278, 286 | 2,200, 2,205, 2,212 | 2.0 |

One ACK per batch yields roughly 20 segments per ACK versus 2, with matching
drop counts and about 6% higher throughput on the 64-frame queue while cutting
outbound ACK traffic tenfold. Drops come from loss-based congestion control
growing `cwnd` until overflow while the access point drains in fixed bursts. A
BBR sender here loses 2 to 3 times as many segments (1,069 to 1,585 in 9
seconds versus 464 to 583) because ACKs arriving after a 12 to 49 ms pause
register as ACK aggregation, enlarging BBR's aggregation allowance into the
next pause.

## The bottleneck simulation compares the congestion controls

`checks/net-tcp-bottleneck-sim.c` drives one or more bulk flows through a
fixed-rate tail-drop queue followed by random loss and propagation delay,
verifying every delivered byte. Measuring IPv4 packet bytes at 300 Mbit/s with
1,448-byte TCP payloads gives a maximum goodput of 289.6 Mbit/s. Queue time
includes the packet's own 0.04 ms serialization time. All figures below use
300 Mbit/s and a 7 ms RTT.

**Random loss of 0.2%** (256-packet queue, 20-second runs after 2-second
warmup, three seeds).

| Sender | Goodput, 0.2% loss | Goodput, no loss | Queue time without loss, p50 / p99 |
| --- | --- | --- | --- |
| BBR | 255.1, 257.4, 259.6 Mbit/s | 282.3 Mbit/s | 0.08 / 6.0 ms |
| CUBIC | 50.1, 50.4, 51.4 Mbit/s | 289.6 Mbit/s | 8.1 / 10.2 ms |

BBR achieves 89% of link capacity at 0.2% loss and 97% without loss (the 3%
lossless gap reflects the 1% pacing margin, 0.9 drain phase, and ProbeRTT, and
[the BBR design](designs/tcp-bbr.md#response-to-loss-and-to-a-queue) explains
the further 9% drop under loss). CUBIC holds a 6 to 10 ms standing queue to
fill the link, while BBR keeps the median queue empty.

**Shallow queue shared with CUBIC** (two flows, 60-second runs after 10-second
warmup, started together and 3 seconds apart in both orders, giving four runs
per mixed row and two per homogeneous row).

| Queue | Flows | Share of goodput | Total goodput | Dropped at queue | Queue time p10 / p50 |
| --- | --- | --- | --- | --- | --- |
| 32 packets (1.28 ms) | BBR and CUBIC | BBR 47% to 50%, CUBIC 50% to 53% | 281 to 282 Mbit/s | 0.07% to 0.10% | 0.08 / 0.20 to 0.24 ms |
| 32 packets | CUBIC and CUBIC | 50% each | 282 Mbit/s | 0.03% | 0.04 to 0.08 / 0.44 ms |
| 32 packets | BBR and BBR | 48% to 52% | 284 to 285 Mbit/s | 0.13% to 0.16% | 0.08 to 0.12 / 0.16 to 0.64 ms |
| 64 packets (2.56 ms) | BBR and CUBIC | BBR 53% to 54%, CUBIC 46% to 47% | 287 to 288 Mbit/s | 0.08% | 0.20 to 0.24 / 1.3 ms |
| 64 packets | CUBIC and CUBIC | 49% to 51% | 289 Mbit/s | 0.02% | 0.16 to 0.24 / 1.5 ms |
| 64 packets | BBR and BBR | 47% to 53% | 286 Mbit/s | 0.29% to 0.32% | 0.20 / 1.2 to 1.4 ms |

CUBIC retains 46% to 53% of capacity alongside BBR with queue occupancy no
worse than two CUBIC flows. BBR probes push the queue to overflow once per
cycle, producing up to 0.10% drops beside CUBIC and up to 0.32% for two BBR
flows.

**Bottleneck rate drop from 300 to 100 Mbit/s at 10 s** (256-packet queue, one
flow, new data ceiling 96.5 Mbit/s).

| Period | BBR goodput | BBR queue time p50 | BBR drops | CUBIC goodput | CUBIC queue time p50 | CUBIC drops |
| --- | --- | --- | --- | --- | --- | --- |
| 2 to 10 s | 283.5 Mbit/s | 0.08 ms | 0 | 289.6 Mbit/s | 8.2 ms | 2 |
| 10 to 11 s | 91.4 Mbit/s | 13.6 ms | 152 | 97.2 Mbit/s | 27.8 ms | 82 |
| 11 to 14 s | 96.4 Mbit/s | 13.5 ms | 118 | 96.5 Mbit/s | 23.1 ms | 1 |
| 14 to 20 s | 94.0 Mbit/s | 0.24 ms | 0 | 96.5 Mbit/s | 26.7 ms | 1 |

BBR matches the new rate immediately while its two-cycle bandwidth filter holds
the old 300 Mbit/s peak for 4 seconds, maintaining a 13.6 ms queue until the
old peak ages out and the median queue drops to 0.24 ms. CUBIC keeps a 23 to
28 ms standing queue indefinitely. In a 32-packet queue, BBR dropped 7.9% of
segments in the first second after the drop compared with 4.8% for CUBIC.

**Host CPU cost** (`--cost`, Intel Core Ultra 7 270K Plus, Clang 21 `-O2`, one
flow at 300 Mbit/s, one ACK per two segments).

| Sender | `stcp_input` per ACK | `stcp_output` per data segment sent |
| --- | --- | --- |
| BBR | 64 ns | 70 ns |
| CUBIC | 72 ns | 88 ns |

`stcp_output` includes copying and checksumming 1,448 bytes plus calls that
return `0` due to pacing or window limits. BBR's integer model update adds no
host cost over CUBIC here. Board A55 and A76 per-call timings remain
unmeasured.

## Interoperation with Linux

`checks/net-tcp-linux.py` boots a stock Linux kernel inside QEMU with
SunstoneOS TCP running on the host as its sole link partner, requiring neither
root privileges nor user namespaces.

- QEMU's `-netdev dgram` exchanges Ethernet frames with the guest's `virtio-net`
  device over loopback UDP datagrams. `checks/net-tcp-linux.c` answers ARP,
  frames IPv4 packets, and runs the same receive-batch, timer, and pull-output
  loop as the network task.
- The guest boots Ubuntu `linux-image-unsigned-7.0.0-44-generic` (`7.0.0-44.44`,
  amd64), pinned in `sources.lock.json` as `linux-guest-kernel` and fetched by
  `python3 tools/fetch-sources.py linux-guest-kernel` into
  `~/.cache/sunstoneos/sources/linux-guest/extract/boot/`. The check refuses
  any kernel whose hash differs from the pin.
- Ubuntu ships Linux BBR (`tcp_bbr.ko.zst`) separately in
  `linux-modules-7.0.0-44-generic`, pinned as `linux-guest-modules`, fetched by
  `python3 tools/fetch-sources.py linux-guest-modules`, hash-verified, and
  loaded by the guest init script.
- The guest initial RAM filesystem (`initramfs`) packs static BusyBox and
  `checks/net-tcp-linux-peer.c`, which listens on port 5001, switches Linux
  congestion control on command, and reports `TCP_INFO` for each connection.

Four runs test a clean link and an impaired link (1% frame drop and 1% of
frames delayed 1 to 3 ms each way) against Linux CUBIC and Linux BBRv1 while
SunstoneOS TCP runs BBRv3. Each run executes an upload, a download, a
Linux-initiated connection, and 2,000 (300 when impaired) 64-byte echoes. The
check verifies intact bytes, clean shutdown, negotiated SACK, timestamps, and
window scaling, and the selected Linux congestion control. Two executions of
16 MiB transfers (4 MiB for Linux-initiated) on host loopback (0.1 to 0.5 ms
RTT) produced the rates below in Mbit/s.

| Transfer | Linux CUBIC, clean | Linux CUBIC, impaired | Linux BBR, clean | Linux BBR, impaired |
| --- | --- | --- | --- | --- |
| Upload to Linux | 2,476 and 2,472 | 2,623 and 3,046 | 3,414 and 1,621 | 2,572 and 3,138 |
| Download from Linux | 2,801 and 2,941 | 2,325 and 3,249 | 4,054 and 3,736 | 2,116 and 1,462 |
| Linux connects to this TCP | 3,130 and 3,287 | 3,393 and 3,970 | 3,128 and 4,550 | 2,482 and 3,834 |
| 64-byte echo RTT, p50 / p99 | 1.27 / 1.60 and 1.43 / 2.00 ms | 1.60 / 204 and 1.85 / 205 ms | 1.14 / 1.62 and 1.72 / 2.03 ms | 1.37 / 4.05 and 1.78 / 4.92 ms |

Because each transfer lasts tens of milliseconds, a single 200 ms timeout
dominates throughput. Clean uploads experienced 230 to 552 retransmissions from
loopback UDP socket or guest receive-queue overflows. Impaired echo runs saw 1
to 7 timeouts in 300 messages because RFC 8985 adds a 200 ms delayed-ACK
allowance to a single-segment TLP, making it no earlier than the 200 ms RTO.
These runs establish wire-level compatibility with Linux and do not model
physical Wi-Fi rates.

## Running the checks

```
python3 checks/net-tcp.py --output DIR
python3 tools/fetch-sources.py linux-guest-kernel linux-guest-modules
python3 checks/net-tcp-linux.py --kernel ~/.cache/sunstoneos/sources/linux-guest/extract/boot/vmlinuz-7.0.0-44-generic --output DIR
```

`net-tcp.py` compiles scripted tests and short simulations under
AddressSanitizer and UndefinedBehaviorSanitizer, runs the full `-O2`
two-endpoint suite, and asserts three bottleneck targets at 300 Mbit/s and
7 ms RTT.

- Under 0.2% random loss, BBR delivers at least 75% of link capacity and at
  least three times CUBIC's goodput.
- Beside BBR in a 32-packet queue, CUBIC retains at least 35% of goodput and
  10th-percentile queue time stays at or below one quarter of the full queue.
- After a drop to one third of the link rate, BBR delivers at least 90% of the
  new rate and median queue time drops to at most one tenth of the full queue
  within 4 seconds.

`net-tcp-linux.py` uses Kernel-based Virtual Machine (KVM) acceleration when
`/dev/kvm` is writable and completes in about 20 seconds.

## Remaining

The enclosing network task is documented in [the network task](network-task.md).
Missing TCP protocol features remain open.

- ICMP error delivery for path MTU discovery and RFC 5927 validation checks.
- Forward RTO-Recovery (F-RTO, RFC 5682) for spurious timeouts and SYN cookies.

Open BBR items remain.

- **Mixed-workload board comparison.** BBR is the production default and has
  board throughput results (257 Mbit/s HTTP download and 201 Mbit/s LAN upload
  with aggregation enabled and confirmations disabled). A controlled board
  comparison of congestion control and application latency under mixed traffic
  remains open ([network task](network-task.md#on-the-board)).
- **Pausing queues.** Because ACKs after 12 to 49 ms access-point pauses look
  like ACK aggregation, BBR's allowance causes 2 to 3 times NewReno's drops in
  the two-endpoint simulation at equal throughput. Keeping the allowance is
  necessary because disabling it cut board uploads to 21–58 Mbit/s
  ([network task](network-task.md)). The network task's own simulation keeps
  its wired peer on NewReno so SACK counts isolate driver reordering.
- **Rate-drop settling time.** BBR holds a queue sized for the old bottleneck
  rate for two probing cycles after a rate drop, set by the draft's filter
  length.
- **Timestamp RTT samples on retransmissions.** A retransmitted segment's RTT
  comes from 1 ms timestamp echoes, which can produce a 1 µs RACK minimum RTT
  sample. BBR ignores those samples, while the delivery-rate sampler's
  plausibility check uses RACK's minimum and weakens after one.
