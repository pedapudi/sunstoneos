# The SunstoneOS TCP

**Status: implemented and host-tested; not yet linked into any image.** This is the first part of stage 3 of the
[network stack design](designs/network-stack.md#8-stages). [The network task](network-task.md), also host-tested,
carries it with lwIP below and shared-ring sockets above; the board's driver is not yet connected to either.

The TCP is in `network/tcp/`. It is about 2,800 lines of C11 that include only the C library's headers. It takes TCP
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
  at most 14.

The send side keeps one 16-byte record per segment sent: its sequence number, length, flags (SACKed, lost,
retransmitted) and transmit time. RACK, the RFC 6675 scoreboard and the RTT samples all read this array. It starts
with one record per 1,024 bytes of TX ring and doubles when a connection has more segments in flight, so small
segments are limited by cwnd and the peer's window. The table of received ranges has one entry per 512 bytes of RX
ring, enough for a hole between every two full-size segments. A segment that would need more is dropped, which RFC
9293 allows for out-of-order data, so a peer cannot make the receiver allocate.

The public interface is `network/tcp/tcp.h`:

- `stcp_input` takes one segment and verifies its checksum.
- `stcp_pending` names a connection with something to send. `stcp_output` writes that connection's next segment into
  the caller's frame buffer. The payload is copied from the TX ring while its checksum is summed, so the data is read
  once. Output is pulled this way when the device has room, which lets the network task choose which flow sends next.
  The environment's `pending` callback reports each connection that gains something to send, so a caller that keeps
  its own flow lists need not poll `stcp_pending`.
- `stcp_timers` runs every expired deadline and returns the next one. Each connection has one-shot deadlines (the
  retransmission timer, delayed ACK, keepalive), with no periodic tick. The connections are kept in a binary heap by
  their earliest deadline, so a call costs time in proportion to the deadlines that expired.
- `stcp_rings` gives a connection's two rings, which the network task maps to the application, and `STCP_EV_FREE`
  reports a connection about to be freed.
- `stcp_send`, `stcp_recv` and the reserve, commit, peek and consume calls give the application the rings, either
  by copy or in place.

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
| CUBIC, the default congestion control; NewReno by `stcp_set_cc` | RFC 9438 | `cubic` |
| Undo of a reduction that D-SACKs show was spurious | RFC 3708 3; `linux:net/ipv4/tcp_input.c:2959-2972` | simulation and Linux runs only |
| Listen backlog | | `backlog` |

Each test prints the RFC sections it checks. The tests of RFC 5681's and RFC 6675's halving set NewReno on their
connection. CUBIC is the default, as in Linux: after a loss it grows the window with elapsed time, where NewReno grows it
one segment a round trip. On the board's LAN, with a round trip of about 7 ms, a NewReno connection that lost a segment
in its first flight sent 5 segments a round trip and gained one more each round trip; its 4 MiB uploads ran at 73 to
97 Mbit/s, against 273 to 291 when the first flight lost nothing (runs 1796880281152042978-d6571ac0,
1796880372080249827-5fe78a59 and 1796880172691683106-f5644b8a).

Choices where the RFCs leave room, and where this TCP follows Linux:

- **Minimum retransmission timeout of 200 ms** (`linux:include/net/tcp.h:162`). RFC 6298 asks for 1 s. The chip's
  buffer releases stop for 12 to 49 ms at a time, so a shorter floor would fire spuriously.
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
warm-up), NewReno unless stated:

| Run | Throughput | Retransmitted | Recoveries (undone) | Control p50 / p99 |
| --- | --- | --- | --- | --- |
| Upload, no loss | 337.6 Mbit/s | 0% | 0 | 2.5 / 45.2 ms |
| Upload, 1% loss | 44.9 Mbit/s | 0.99% | 343 (0) | 1.5 / 4.6 ms |
| Upload, 1% loss, CUBIC | 42.7 Mbit/s | 1.01% | 333 (0) | 1.5 / 14.6 ms |
| Upload, 2% reordered | 296.7 Mbit/s | 0.02% | 66 (38) | 1.8 / 41.4 ms |
| Download, no loss | 335.0 Mbit/s | 0.03% | 12 (0) | 4.0 / 80.5 ms |
| Download, 1% loss | 43.9 Mbit/s | 1.03% | 341 (0) | 1.5 / 14.6 ms |
| Download, 2% reordered | 300.3 Mbit/s | 0.03% | 94 (66) | 1.7 / 50.2 ms |

No run had a retransmission timeout. With 1% random loss, throughput is what loss-based congestion control allows: the
Mathis bound 1.22 · MSS / (RTT · √p) is 45 Mbit/s at the simulated 3 ms RTT. Reordering costs 10% to 12% of the
lossless rate. RACK's reordering window grows only after the first D-SACK, so early reorderings start recoveries that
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
sender lands in a queue that the bottleneck drains at its own pace. Removing the drops needs a controller that keeps
no standing queue, such as a delay-based one; that is outside this stage.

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
- The guest's initramfs holds the host's static BusyBox and `checks/net-tcp-linux-peer.c`, built static. The peer
  serves four commands on port 5001 and prints the kernel's `TCP_INFO` for each connection.

Each run is an upload, a download, a connection that Linux opens to this TCP, and 2,000 (300 when impaired) 64-byte
echoes. It runs once on a clean link and once with 1% of frames dropped and 1% delayed by 1 to 3 ms in each direction.
The check passes when every byte arrives intact at both ends, each connection closes in order, and Linux reports SACK,
timestamps and window scaling negotiated on every connection. Two runs, with 16 MiB transfers (4 MiB for the
connection Linux opens) on a host loopback with an RTT of about 0.1 to 0.4 ms, gave:

| Transfer | Clean link | Impaired link |
| --- | --- | --- |
| Upload to Linux | 2,239 and 1,294 Mbit/s | 2,097 and 2,040 Mbit/s; 241 and 225 retransmitted, 55 and 51 recoveries undone |
| Download from Linux | 2,865 and 2,553 Mbit/s | 545 and 2,077 Mbit/s |
| Linux connects to this TCP | 4,933 and 2,947 Mbit/s | 3,086 and 2,488 Mbit/s |
| 64-byte echo round trip, p50 / p99 | 1.40 / 1.65 and 1.19 / 1.50 ms | 1.63 / 4.81 and 1.20 / 208 ms |

A transfer lasts tens of milliseconds, so a single 200 ms retransmission timeout on either side sets its rate, and the
rates say little beyond completion. The clean upload had one timeout in each run and retransmitted 154 and 105
segments. The loopback path drops runs of frames when the guest's receive queue or the UDP socket buffer overflows;
Linux counted 393 out-of-order segments in the first run. On the impaired link, the echo connection had 3 and 5
retransmission timeouts in 300 messages. A lost message with nothing after it waits for the timeout, because RFC 8985
adds the 200 ms delayed-ACK allowance to the loss probe when one segment is in flight, which makes the probe no
earlier than the timeout.

The runs show that this TCP and Linux's agree on the wire. They complete the handshake in both directions and
negotiate every option. Each side recovers the other's losses with SACK, and both close cleanly. The runs do not show
rates on the board: the loopback has neither the chip's bursts nor its pauses.

## Running the checks

```
python3 checks/net-tcp.py --output DIR
python3 checks/net-tcp-linux.py --kernel ~/.cache/sunstoneos/sources/linux-guest/extract/boot/vmlinuz-7.0.0-44-generic --output DIR
```

`net-tcp.py` builds the scripted tests and a short simulation with AddressSanitizer and UndefinedBehaviorSanitizer,
then runs the simulation scenarios above at `-O2` and asserts that every byte was delivered intact and that the
lossless upload keeps the chip fed. `net-tcp-linux.py` uses KVM when `/dev/kvm` is writable and takes about 10 s.

## Remaining

The network task that carries this TCP, with lwIP, UDP, the shared-ring sockets and the deadline heap, is described in
[the network task](network-task.md). Still missing from the TCP:

- ICMP: path MTU discovery and the RFC 5927 checks on ICMP errors.
- Undo of a spurious retransmission timeout (F-RTO, RFC 5682) and SYN cookies.
