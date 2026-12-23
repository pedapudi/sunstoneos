# The SunstoneOS TCP

SunstoneOS links this TCP into OS images. The A733 radio network task runs it above
lwIP IP and shared-ring sockets give applications access to its connections.
Board runs cover LAN transfers, HTTP downloads and SSH. [The network task](network-task.md)

The TCP is in `network/tcp/`. It is about 4,000 lines of C11 that include only the C library's headers. It takes TCP
segments with the two IPv4 addresses of the pseudo-header and a monotonic clock in microseconds, and it returns TCP
segments. The network stack's own code is in `network/`, so the TCP is there. It depends on nothing else in the
OS, so the host checks compile the same files the image will. Paths beginning `linux:` are in the Linux source at
`~/.cache/sunstoneos/sources/linux-net/linux/` (commit e844957). Linux is under the GPL, so this TCP follows its
behaviour where cited and copies no code.

## A socket is two rings indexed by sequence number

Each connection owns a TX ring and an RX ring whose sizes the caller chooses when it opens the connection; memory is
the only bound. A byte with sequence number `s` sits at a fixed offset from `s` in its ring, so there are no segment
buffers or segment lists:

- Sent data stays in the TX ring until it is acknowledged. A retransmission copies it again from the ring.
- Data that arrives out of order is written straight to its place in the RX ring. A sorted table of the received
  ranges beyond the gap gives the SACK blocks and tells when the gap fills.
- The receive window is the free space in the RX ring. The window scale is the smallest shift that covers the ring,
  at most 14. A ring larger than the largest scaled window can hold more
  data than the peer can send in one window.

The send side keeps one 48-byte record per segment sent. It records sequence,
length, flags, transmit time and delivery counters. Loss recovery, RTT
sampling and delivery-rate sampling use these records. The table starts
with one record per 1,024 TX ring bytes plus 16 entries and doubles if
in-flight traffic needs more entries. The receive range table has one entry
per 512 RX ring bytes plus four entries. The receiver discards an
out-of-order segment that needs a new entry when the table is full, as
RFC 9293 allows.

The public interface is `network/tcp/tcp.h`:

- `stcp_input` takes one segment and verifies its checksum.
- `stcp_pending` names a connection with something to send. `stcp_output` writes that connection's next segment into
  the caller's frame buffer. The payload is copied from the TX ring while its checksum is summed, so the data is read
  once. Output is pulled this way when the device has room, which lets the network task choose which flow sends next.
  The environment's `pending` callback reports each connection that gains something to send, so a caller that keeps
  its own flow lists need not poll `stcp_pending`.
- `stcp_timers` runs every expired deadline and returns the next one. Each connection has one-shot deadlines (the
  retransmission timer, delayed ACK, keepalive), with no periodic tick. The connections are kept in a binary heap by
  their earliest deadline, so a call costs time in proportion to the deadlines that expired. A connection that pacing
  holds back has a pacing deadline among them. `stcp_output` returns 0 for it, and `stcp_timers` reports it pending
  again when a quantum of data may depart, so a caller that sleeps until the time `stcp_timers` returns paces without
  any other call.
- `stcp_rings` gives a connection's two rings to the network task, and `STCP_EV_FREE`
  reports a connection about to be freed.
- `stcp_send`, `stcp_recv` and the reserve, commit, peek and consume calls let a stack caller move
  data by copy or in place. The public application API copies through the
  network task's shared rings.

A connection acknowledges once per batch of input. Input marks a connection as owing an ACK; the ACK goes out at the
next `stcp_output`, which the network task calls after the whole batch, so a batch of 20 segments for one connection
gives one ACK.

## Protocol behaviour and its sources

| Behaviour | Source | Scripted test in `checks/net-tcp.c` |
| --- | --- | --- |
| Handshake, simultaneous open, state machine, closing, TIME-WAIT | RFC 9293 3.5, 3.6, 3.10 | `active_open`, `passive_open`, `syn_sent_checks`, `close` |
| Reset to segments for no connection; checksum | RFC 9293 3.10.7.1, RFC 1071 | `closed_port`, `checksum_copy` |
| Initial sequence numbers by SipHash-2-4 of the four-tuple | RFC 6528 | `isn` |
| Acceptability, window trimming, receiver SWS avoidance | RFC 9293 3.8.6.2.2, 3.10.7.4 | `receive_window` |
| Delayed ACK, one ACK per batch, window update after a read | RFC 9293 3.8.6.3; `linux:net/ipv4/tcp.c:1596-1611` | `data_in_order` |
| Nagle algorithm and `nodelay` | RFC 9293 3.7.4 | `nagle` |
| Default MSS 536 when the peer offers none | RFC 9293 3.7.1 | `mss_default` |
| Zero-window probes with back-off | RFC 9293 3.8.6.1 | `window_scale_and_probe` |
| Keepalive; give up after 3 min of handshake or 100 s of unacknowledged data | RFC 9293 3.8.3, 3.8.4 | `keepalive_and_timeouts` |
| Window scale, timestamps, PAWS | RFC 7323 2, 3, 5 | `active_open`, `window_scale_and_probe`, `timestamps` |
| Blind reset, SYN and ACK checks | RFC 5961 3, 4, 5 | `rfc5961` |
| SACK and D-SACK as receiver | RFC 2018 4, RFC 2883 4 | `out_of_order` |
| SACK loss recovery | RFC 6675 5 | `sack_recovery` |
| RACK loss detection, reordering window, D-SACK adaptation | RFC 8985 6 | `rack_reordering` |
| Tail loss probe | RFC 8985 7 | `tlp`, `tlp_single_loss` |
| RTT estimation, retransmission timeout and back-off | RFC 6298 2, 5 | `rtt_and_rto` |
| NewReno for peers without SACK | RFC 5681 3.2, RFC 6582 3.2 | `newreno` |
| Slow start by bytes acknowledged, initial window 10, restart after idle | RFC 5681 3.1, 4.1, RFC 6928 | `slow_start_and_idle` |
| CUBIC | RFC 9438 | `cubic` |
| BBR, the default: delivery-rate samples, pacing through the connection's deadline, no reduction at a single loss | `draft-ietf-ccwg-bbr-05` 4.1, 5; [the design](designs/tcp-bbr.md) | `bbr`, and the simulations |
| Undo of a reduction that D-SACKs show was spurious | RFC 3708 3; `linux:net/ipv4/tcp_input.c:2959-2972` | simulation and Linux runs only |
| Listen backlog | | `backlog` |

Each test prints the RFC sections it checks. Choices where the RFCs leave room, and where this TCP follows Linux:

- **BBR is the default congestion control**, and NewReno and CUBIC are selectable in the stack's parameters and with
  `stcp_set_cc`. NewReno and CUBIC reduce at every loss, so the 0.2% random loss of the site's access point holds them
  near 40 Mbit/s. [The design](designs/tcp-bbr.md) gives BBR's parameters and its differences from the draft. Only
  BBR paces. The scripted tests other than `bbr` run NewReno or CUBIC, whose window arithmetic they check.
  NewReno grows the window one segment a round trip after a loss, which is slow to refill a path whose round trip is a
  few milliseconds. On the board's LAN, with a round trip of about 7 ms, NewReno connections that lost a segment in
  their first flight sent 5 segments a round trip and gained one more each round trip; their 4 MiB uploads ran at 73 to
  97 Mbit/s, against 273 to 291 Mbit/s when the first flight lost nothing (runs 1796880281152042978-d6571ac0,
  1796880372080249827-5fe78a59 and 1796880172691683106-f5644b8a).
- **Minimum retransmission timeout of 200 ms** (`linux:include/net/tcp.h:162`). RFC 6298 asks for 1 s. The chip's
  buffer releases stop for 12 to 49 ms at a time, so a shorter floor would fire spuriously.
- **FIN-WAIT-2 after release.** After the peer acknowledges our FIN, an application can keep reading indefinitely.
  Once the application releases the socket, TCP waits for the peer’s FIN only until one TIME-WAIT interval
  (60 seconds by default) after the acknowledgement. This gives the peer the same grace period as a normal
  close and prevents an absent FIN from tying up both rings forever. A later release permits immediate cleanup.
- **Delayed ACK of at most 40 ms** (`linux:include/net/tcp.h:154`).
- **Only the min_RTT test for retransmitted segments in RACK** (`linux:net/ipv4/tcp_input.c:1620-1646`). RFC 8985 also
  ignores a SACK whose timestamp echo predates the retransmission. A receiver echoes TS.Recent, which an out-of-order
  segment does not update (RFC 7323 4.3), so that test would ignore the SACK of every retransmission beyond a hole.
- **The first lost segment is retransmitted on entering recovery even when the pipe is full** (RFC 6675 5 step 4.3),
  and so is the next segment after a NewReno partial ACK (RFC 6582 3.2 step 5).
- **A retransmission beyond a shrunken peer window waits** unless it is the first unacknowledged segment
  (`linux:net/ipv4/tcp_output.c:3657-3666`).
- **cwnd grows only while the sender is limited by it** (RFC 7661; `linux:include/net/tcp.h:1658-1670`), so an
  application that sends little does not inflate it.
- **A duplicate ACK without SACK counts as one delivered segment** in the NewReno pipe, as Linux's `tcp_add_reno_sack`
  does (`linux:net/ipv4/tcp_input.c:2489`).
- **A reduction starts from the smaller of FlightSize and cwnd.** RFC 5681 (4) uses FlightSize, which counts the
  SACKed bytes beyond a hole and can be several times cwnd while the peer's window is large; the reduction would then
  raise cwnd. Linux reduces from cwnd (`linux:net/ipv4/tcp_cong.c:518-523`, `tcp_cubic.c:352`). In the network task's
  simulation without receive reordering, reducing from FlightSize alone made the peer retransmit 250,781
  segments in a 10 s download, against 956 with the smaller value. The scripted test `reduction_with_open_hole` checks the reduction after a timeout.
- **The minimum RTT is a windowed minimum over 10 s**, the window of Linux's BBR filter
  (`linux:net/ipv4/tcp_bbr.c:136`), so a move to a longer path is followed.

## The two-endpoint simulation

`checks/net-tcp-sim.c` runs two stacks against each other in simulated time. Endpoint A is the board. Its network task
takes every frame that arrived during its previous pass as one batch, then pulls segments while its device has room. A
pass costs 16 µs plus 4.2 µs per frame (design section 7). Endpoint B is a host on the wired side of the access point.
The paths follow the chip's measured behaviour ([radio data path](radio-data.md),
[radio service stages](designs/radio-service-stages.md)):

- **Upload:** the host keeps at most 64 frames in the chip. The chip frees 16 to 32 frames every 0.54 ms, and 1% of
  releases are followed by a pause of 12 to 49 ms.
- **Download:** the access point's queue holds 256 frames, drops on overflow, and sends in the same bursts.
- **Both directions:** 1 ms one-way delay. Loss and reordering are applied to the data direction: a reordered frame
  is delayed by 0.2 to 3 ms.

A 64-byte control message goes every 10 ms on a second connection with `nodelay`, beside the bulk flow, and its
latency is measured. Every delivered byte is checked against the sent pattern. Results of 10 s runs (the first second is
warm-up), with the congestion control of the sending endpoint:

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

No run had a retransmission timeout. With random loss, NewReno and CUBIC reach what loss-based congestion control
allows: the Mathis bound 1.22 · MSS / (RTT · √p) is 45 Mbit/s at 1% loss and the simulated 3 ms RTT, and 2.2 times
that at 0.2%. BBR keeps at least 94% of its lossless rate at both loss rates, because neither reaches its 2% threshold. A BBR
recovery retransmits the lost segment and does not reduce the window, so its count of recoveries is the count of
losses. With BBR the control flow's p99 under loss is the chip's pauses, as in the lossless runs, because the chip
stays full. For NewReno, reordering costs 10% to 12% of the lossless rate. RACK's reordering window grows only after the first D-SACK, so early reorderings start recoveries that
halve cwnd; the undo restores cwnd when every retransmission of a recovery is reported as a duplicate. The control flow's p99 under a lossless bulk flow is the
queue the bulk flow builds plus the chip's pauses.

The simulated chip moves about 30,000 frames per second, more than the 21,900 frames per second that the board reached
with the same 64-frame cap (218 to 243 Mbit/s). The simulation is not fitted to that rate. Its throughput figures
compare TCP behaviours under the measured burst pattern, not the board's rate.

### The ACK policy shapes the sender's bursts but not the drops

On the board, downloads lost segments at the access point before it sent them. The simulation therefore drops at the
access point's queue on overflow. Each download ran with two receivers: one that acknowledges once per batch (design
section 3.4), and one that pulls output after every segment and so acknowledges every second segment. Each row is
three 10 s runs with different random seeds:

| Access point queue | ACK policy | Throughput, Mbit/s | Drops at the queue | Data segments sent per ACK, mean |
| --- | --- | --- | --- | --- |
| 256 frames | One per batch | 326, 337, 341 | 464, 511, 583 | 23.8 |
| 256 frames | Every second segment | 311, 336, 340 | 425, 485, 688 | 2.0 |
| 64 frames | One per batch | 294, 295, 303 | 1,997, 2,083, 2,183 | 18.7 to 19.0 |
| 64 frames | Every second segment | 275, 278, 286 | 2,200, 2,205, 2,212 | 2.0 |

One ACK per batch makes the sender send about 20 segments per ACK instead of 2, because the receiver takes a whole
chip burst as one batch. The queue drops at the same rate with either policy. Throughput is about 6% higher with one
ACK per batch at the 64-frame queue; at 256 frames the two policies overlap. The receiver that acknowledges every second segment sends ten times as many ACKs, each of which
costs pass time and a slot in the board's chip; the runs do not separate the two costs. The drops come from the
congestion window growing past the path's capacity plus the queue, which loss-based congestion control does until it
loses a segment. The access point releases frames in the chip's bursts whatever the sender does, so a burst from the
sender lands in a queue that the bottleneck drains at its own pace. The table is for a NewReno sender. A BBR sender
keeps no standing queue and loses two to three times as many segments here, 1,069 to 1,585 in 9 s over three seeds
against 464 to 583. The access point's 12 to 49 ms pauses are the cause: the ACKs that follow a pause read as
aggregation, and BBR's aggregation allowance then lets the window keep arriving through the next pause.

## The bottleneck simulation compares the congestion controls

`checks/net-tcp-bottleneck-sim.c` sends bulk data on one or more connections through one bottleneck: a queue of a fixed
number of packets that drops arrivals when full and drains at a fixed bit rate, then random loss, then a propagation
delay. Each connection has its own congestion control, the sender's application keeps every TX ring full, and every
delivered byte is checked. The rate counts IPv4 packet bytes, so 1,448-byte segments carry at most 289.6 Mbit/s of data
through a 300 Mbit/s bottleneck. Queue time is the time a packet spends in the queue, its own transmission included:
0.04 ms for one packet at 300 Mbit/s. The figures below are for 300 Mbit/s and a 7 ms round trip.

**Random loss of 0.2%**, a 256-packet queue, 20 s runs measured after 2 s, three seeds:

| Sender | Goodput, 0.2% loss | Goodput, no loss | Queue time without loss, p50 / p99 |
| --- | --- | --- | --- |
| BBR | 255.1, 257.4, 259.6 Mbit/s | 282.3 Mbit/s | 0.08 / 6.0 ms |
| CUBIC | 50.1, 50.4, 51.4 Mbit/s | 289.6 Mbit/s | 8.1 / 10.2 ms |

BBR carries 89% of what the link can at 0.2% loss and 97% without loss. Its lossless shortfall is the 1% pacing
margin, the phase of each cycle paced at 0.9, and ProbeRTT. [The design](designs/tcp-bbr.md#response-to-loss-and-to-a-queue)
derives the further 9% under loss. CUBIC fills the queue to send at the full rate and holds a standing queue of 6 to
10 ms; BBR's queue is empty at the median.

**A shallow queue shared with a CUBIC flow.** Two flows, 60 s runs measured after 10 s, started together and 3 s
apart; the mixed pairs ran in both orders, so each mixed row is four runs and each other row two:

| Queue | Flows | Share of goodput | Total goodput | Dropped at the queue | Queue time p10 / p50 |
| --- | --- | --- | --- | --- | --- |
| 32 packets (1.28 ms) | BBR and CUBIC | BBR 47% to 50%, CUBIC 50% to 53% | 281 to 282 Mbit/s | 0.07% to 0.10% | 0.08 / 0.20 to 0.24 ms |
| 32 packets | CUBIC and CUBIC | 50% each | 282 Mbit/s | 0.03% | 0.04 to 0.08 / 0.44 ms |
| 32 packets | BBR and BBR | 48% to 52% | 284 to 285 Mbit/s | 0.13% to 0.16% | 0.08 to 0.12 / 0.16 to 0.64 ms |
| 64 packets (2.56 ms) | BBR and CUBIC | BBR 53% to 54%, CUBIC 46% to 47% | 287 to 288 Mbit/s | 0.08% | 0.20 to 0.24 / 1.3 ms |
| 64 packets | CUBIC and CUBIC | 49% to 51% | 289 Mbit/s | 0.02% | 0.16 to 0.24 / 1.5 ms |
| 64 packets | BBR and BBR | 47% to 53% | 286 Mbit/s | 0.29% to 0.32% | 0.20 / 1.2 to 1.4 ms |

BBR does not starve the CUBIC flow: CUBIC keeps 46% to 53%. The queue is no fuller with a BBR flow than with two
CUBIC flows. A BBR flow beside a CUBIC flow causes three to four times the drops of a CUBIC pair, at most 0.1%,
because each of its probes pushes the queue to overflow once; two BBR flows cause up to 0.32%.

**The bottleneck rate falls from 300 to 100 Mbit/s at 10 s**, 256-packet queue, one flow:

| Period | BBR goodput | BBR queue time p50 | BBR drops | CUBIC goodput | CUBIC queue time p50 | CUBIC drops |
| --- | --- | --- | --- | --- | --- | --- |
| 2 to 10 s | 283.5 Mbit/s | 0.08 ms | 0 | 289.6 Mbit/s | 8.2 ms | 2 |
| 10 to 11 s | 91.4 Mbit/s | 13.6 ms | 152 | 97.2 Mbit/s | 27.8 ms | 82 |
| 11 to 14 s | 96.4 Mbit/s | 13.5 ms | 118 | 96.5 Mbit/s | 23.1 ms | 1 |
| 14 to 20 s | 94.0 Mbit/s | 0.24 ms | 0 | 96.5 Mbit/s | 26.7 ms | 1 |

The new rate carries at most 96.5 Mbit/s of data. BBR delivers at that rate from the first second, but its bandwidth
filter remembers the old rate for two probing cycles, here 4 s. Until then its window, sized for the old rate, keeps
13.6 ms of queue, and each return to the old estimate overflows the queue once: after ProbeRTT and at the next probe.
After 4 s the queue is empty at the median. CUBIC keeps a standing queue of 23 to 28 ms for as long as the flow lasts.
With a 32-packet queue BBR lost 7.9% of its segments in the first second after the fall and CUBIC 4.8%.

**Host cost.** The same simulation times the sender's calls with `--cost`, on an Intel Core Ultra 7 270K Plus with
clang 21 at `-O2`, one flow at 300 Mbit/s:

| Sender | `stcp_input`, for each ACK | `stcp_output`, for each data segment sent |
| --- | --- | --- |
| BBR | 64 ns | 70 ns |
| CUBIC | 72 ns | 88 ns |

An ACK here acknowledges two segments. The `stcp_output` figure includes the copy and checksum of 1,448 bytes and the
calls that return nothing because pacing or the window holds the data. BBR's model update is integer arithmetic with
a few divisions for each ACK, and it costs no more than CUBIC here. Why CUBIC's calls take longer was not
investigated. The board's cores have not been timed.

## Interoperation with Linux

`checks/net-tcp-linux.py` boots a stock Linux kernel in QEMU and runs this TCP on the host as the guest's only link
partner, with no privilege and no user namespace:

- QEMU's `-netdev dgram` backend carries each Ethernet frame of the guest's virtio-net as one UDP datagram on the
  loopback interface. `checks/net-tcp-linux.c` answers ARP, builds IPv4 headers, and runs the TCP in the same loop as
  the network task: take every waiting frame as one batch, run timers, pull output.
- The guest is Ubuntu's `linux-image-unsigned-7.0.0-44-generic` 7.0.0-44.44 for amd64, pinned in
  `sources.lock.json` as `linux-guest-kernel`: the package's Launchpad URL and SHA-256, and the SHA-256 of the kernel
  image inside it. `python3 tools/fetch-sources.py linux-guest-kernel` downloads the package and writes the kernel
  image to `~/.cache/sunstoneos/sources/linux-guest/extract/boot/`. The check refuses a kernel that differs from the
  pin.
- Ubuntu builds Linux's BBR as a module outside the kernel image. The package `linux-modules-7.0.0-44-generic` of the
  same version is pinned as `linux-guest-modules`, with the SHA-256 of `tcp_bbr.ko.zst` inside it, and
  `python3 tools/fetch-sources.py linux-guest-modules` writes the module beside the kernel image. The check refuses a
  module that differs from the pin, and the guest's init loads it.
- The guest's initramfs holds the host's static BusyBox and `checks/net-tcp-linux-peer.c`, built static. The peer
  serves five commands on port 5001, one of which changes the guest's congestion control, and prints the kernel's
  `TCP_INFO` and congestion control for each connection.

Each run is an upload, a download, a connection that Linux opens to this TCP, and 2,000 (300 when impaired) 64-byte
echoes. There are four runs: a clean link and a link with 1% of frames dropped and 1% delayed by 1 to 3 ms in each
direction, each with Linux's CUBIC and then with Linux's BBR, which is BBRv1. This TCP runs BBR in all four. The bridge
waits for the stack's next deadline to the microsecond, as the network task does. The check passes when every byte
arrives intact at both ends, each connection closes in order, Linux reports SACK, timestamps and window scaling
negotiated on every connection, and Linux reports the congestion control each run selected. Two executions, with
16 MiB transfers (4 MiB for the connection Linux opens) on a host loopback with an RTT of about 0.1 to 0.5 ms, gave,
in Mbit/s:

| Transfer | Linux CUBIC, clean | Linux CUBIC, impaired | Linux BBR, clean | Linux BBR, impaired |
| --- | --- | --- | --- | --- |
| Upload to Linux | 2,476 and 2,472 | 2,623 and 3,046 | 3,414 and 1,621 | 2,572 and 3,138 |
| Download from Linux | 2,801 and 2,941 | 2,325 and 3,249 | 4,054 and 3,736 | 2,116 and 1,462 |
| Linux connects to this TCP | 3,130 and 3,287 | 3,393 and 3,970 | 3,128 and 4,550 | 2,482 and 3,834 |
| 64-byte echo round trip, p50 / p99 | 1.27 / 1.60 and 1.43 / 2.00 ms | 1.60 / 204 and 1.85 / 205 ms | 1.14 / 1.62 and 1.72 / 2.03 ms | 1.37 / 4.05 and 1.78 / 4.92 ms |

A transfer lasts tens of milliseconds, so a single 200 ms retransmission timeout on either side sets its rate, and the
rates say little beyond completion. The uploads had at most one timeout each and retransmitted 230 to 552 segments on
the clean link: the loopback path drops runs of frames when the guest's receive queue or the UDP socket buffer
overflows. On the impaired link, the echo connection had 1 to 7 retransmission timeouts in 300 messages. A lost
message with nothing after it waits for the timeout, because RFC 8985 adds the 200 ms delayed-ACK allowance to the
loss probe when one segment is in flight, which makes the probe no earlier than the timeout.

The runs show that this TCP and Linux's agree on the wire. They complete the handshake in both directions and
negotiate every option. Each side recovers the other's losses with SACK, and both close cleanly. The runs do not show
rates on the board: the loopback has neither the chip's bursts nor its pauses.

## Running the checks

```
python3 checks/net-tcp.py --output DIR
python3 tools/fetch-sources.py linux-guest-kernel linux-guest-modules
python3 checks/net-tcp-linux.py --kernel ~/.cache/sunstoneos/sources/linux-guest/extract/boot/vmlinuz-7.0.0-44-generic --output DIR
```

`net-tcp.py` builds the scripted tests and short runs of both simulations with AddressSanitizer and
UndefinedBehaviorSanitizer. It then runs the two-endpoint scenarios above at `-O2` and asserts that every byte was
delivered intact and that the lossless uploads keep the chip fed. Last it runs the bottleneck simulation and asserts
three results at 300 Mbit/s and 7 ms:

- with 0.2% random loss, BBR carries at least 75% of what the link can and at least three times what CUBIC does;
- beside a BBR flow in a 32-packet queue, a CUBIC flow keeps at least 35% of the goodput, and the 10th percentile of
  queue time is at most a quarter of the full queue's;
- after the rate falls to a third, BBR carries at least 90% of the new rate, and from 4 s after the fall its median
  queue time is at most a tenth of the full queue's.

`net-tcp-linux.py` uses KVM when `/dev/kvm` is writable and takes about 20 s.

## Remaining

The network task that carries this TCP, with lwIP, UDP, the shared-ring sockets and the deadline heap, is described in
[the network task](network-task.md). Still missing from the TCP:

- ICMP: path MTU discovery and the RFC 5927 checks on ICMP errors.
- Undo of a spurious retransmission timeout (F-RTO, RFC 5682) and SYN cookies.

Open for BBR:

- **The board.** BBR is the production default. Board runs have measured its
  pacing and throughput, including a 90 MB HTTP download at about 257 Mbit/s.
  The LAN run with restored ACK aggregation and transmit confirmations
  disabled measures the combined configuration. A controlled board
  comparison of congestion control and application latency under a mixed
  workload remains open. [Network task](network-task.md#on-the-board)
- **A queue that pauses.** The access point's queue stops for 12 to 49 ms at a time. The ACKs after a pause read as
  aggregation, so BBR's allowance lets the window keep arriving through the next pause: in the two-endpoint
  simulation a BBR sender loses two to three times the segments NewReno does there, at the same throughput. Without
  the allowance the counts were equal, but the board's uploads then ran at 21 to 58 Mbit/s
  ([the network task](network-task.md)), so the allowance stays. The network task's simulation keeps its wired peer
  on NewReno, so that its SACK counts measure the driver's reordering.
- **Rate after a fall.** For two probing cycles after the bottleneck rate falls, BBR's window keeps a queue sized for
  the old rate. The draft's filter length sets this.
- **The timestamp RTT sample.** A retransmitted segment's RTT comes from the timestamp echo in whole milliseconds, and
  an echo of the current millisecond gives RACK's minimum RTT a sample of 1 µs. BBR does not use these samples; the
  delivery-rate sampler's plausibility test does, and is weaker after one.
