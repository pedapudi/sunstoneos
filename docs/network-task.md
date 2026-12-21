# The network task

**Status: implemented, host-tested and run on the board: the OS image's Wi-Fi network.** This is stage 3 of the [network stack design](designs/network-stack.md#8-stages), sections
3.1 to 3.6. [On the board](#on-the-board) describes the integration.

The network task is one execution context that owns a network device and every socket on it. Its code is in
`network/`:

| File | Contents |
| --- | --- |
| `net.h`, `net.c`, `net_internal.h` | The task: device interface, receive demultiplexing, frame building, output order, UDP sockets, the kernel's side of the socket rings |
| `net_lwip.c`, `lwip/lwipopts.h`, `lwip/arch/cc.h` | lwIP below the transports: IPv4, ARP, ICMP, fragment reassembly, DHCP, DNS and mDNS |
| `sockring.h`, `sockring.c` | The protocol of the rings a socket shares with its application, both sides |
| `reorder.h`, `reorder.c` | 802.11 receive reordering per traffic identifier, for the driver |
| `tcp/` | [The SunstoneOS TCP](network-tcp.md) |

None of these files include an OS header, so the host checks compile the same files an image will. Paths beginning
`lwip:` are in the `src/` directory of lwIP at commit af676ca (version 2.2.2 development), pinned in
`sources.lock.json` as `lwip` and fetched by `python3 tools/fetch-sources.py lwip`.

## Discovery of the board and its services uses the IPv4 multicast link

The network owner runs the pinned lwIP mDNS responder from `src/apps/mdns`
under its BSD-3-Clause licence. The build applies the port patches and
compiles the original source with its licence headers. The responder starts with
the first service or hold of the name (the SSH listener, a service an application advertises through
`include/sunstone_mdns.h`, or the name alone) and joins the IPv4 multicast group using lwIP IGMP once
an address is available. All of them share one host name and one probe, and a service's instance carries the host's name.
The responder keeps `MDNS_MAX_SERVICES` (4) places, and one announcement must fit one packet, so the
packet (`MDNS_OUTPUT_PACKET_SIZE`, `network/lwip/lwipopts.h`) is sized for every place at its worst case:
a service type of at most 15 characters and 100 bytes of text for an application's, the name, run and fingerprint
for SSH. A service that leaves is said goodbye to with every other record, and the responder announces those that stay
again; the last one to leave ends the responder. Three probes precede the claim. If another responder has
claimed the name, the owner appends the next numeric suffix, logs the name
and probes again. The board publishes its A record and, for each service, its PTR, SRV and TXT records; the SSH listener's is an `_ssh._tcp` instance.
SRV gives the service's port. The TXT strings give `name`, the run epoch
`run` in 16 lowercase hexadecimal digits when present, and the OpenSSH
SHA-256 fingerprint `fp`.

mDNS one-shots use the network owner's monotonic deadline and allocator.
IGMP wakes the owner for pending membership reports. The control ring allows
for one probe or announcement, delayed multicast and unicast replies, and
replies to the responder's declared maximum of retained questions.
Confirmed records receive a TTL-zero goodbye before a clean interface stop.
Link loss cancels pending replies. The owner probes again when it acquires an
address after link recovery or when its address changes.
The host model exercises these wire records through the same Ethernet receive
and transmit entry points as the radio driver.

## The task works in passes

A device driver calls `net_rx` for each frame of one receive transfer and `net_rx_end` after the last. The task then
calls `net_pass`, which:

1. takes the sockets that applications notified (`net_notify`), runs expired TCP deadlines and lwIP's due timers;
2. reads each awake socket's application indices once;
3. chooses frames while the device has room, and starts the transfer;
4. publishes each changed socket's indices and wakes the applications that sleep on them;
5. puts each socket it read to sleep unless its application published meanwhile;
6. returns the next deadline, or the current time when work arrived during the pass.

No code in the task sets a periodic timer. The driver sleeps until an interrupt, a notification or the returned
deadline. A task with nothing due does not wake: in the simulation below, two idle seconds after the DHCP lease and a
DNS lookup took no pass.

## A device has four operations and two upcalls

`struct net_dev_ops` is design section 3.6's interface:

- `tx_room` gives the frames the device accepts now. For the Wi-Fi chip it is the smallest of three bounds: the cap
  `Q` less the chip's buffers in use, the free buffers less the firmware's reserve of 2, and the 64 frames of one
  transfer.
- `tx_reserve` gives space for one frame in the buffer the device transfers from, and gives the same space again until
  `tx_commit`. The task builds each frame there directly, copying a TCP or UDP payload from its socket ring while it
  sums the checksum, so a payload is copied once on the way out.
- `tx_commit` ends the frame and passes the sending socket's priority (0 to 7), for the 802.11 access category.
- `tx_flush` starts the transfer of the committed frames.
- `net_rx` and `net_rx_end` carry received frames the other way. A frame passed to `net_rx` is valid only during the
  call.

Received frames are Ethernet II. The driver reorders them first (below), since only it sees the 802.11 sequence
numbers.

## Output order: priority, then deficit round robin with idle flows first

Each socket with something to send is a flow. Flows of a higher priority (`SO_PRIORITY`) always go first. Within a
priority, deficit round robin gives each flow 1,514 bytes per round, one full frame. As in RFC 8290 4.2, a flow that
had nothing to send joins a list of new flows, served before the old flows, and moves to the old list when its
allowance runs out or, once, when it empties. A DNS query, a ping reply or a small control message from an idle socket
therefore goes ahead of every busy flow of its priority, and the task never inspects which protocol a frame carries.

Frames that lwIP makes (ARP, ICMP, DHCP, DNS) wait in a byte ring served as one flow at the highest priority, with
the resets that the TCP owes for segments to no connection. Every one of these frames answers a peer that retries, or
retries itself, so dropping one when the ring is full is correct protocol behaviour; the drop is counted
(`control_dropped`, `resets_dropped`). The rings are sized so that a pass never drops one while the device takes
frames:

- Each received frame makes at most one frame in reply, at most 28 bytes longer: an ICMP port unreachable quotes the
  datagram's IPv4 header and 8 bytes, 70 bytes for a 42-byte datagram. With its 2-byte record in the ring a reply is
  at most 30 bytes longer than the frame it answers.
- The device declares `rx_burst`, the most bytes one receive transfer delivers with each frame counted 32 bytes
  longer. The AIC8800's transfer is at most 57,344 bytes, and each frame takes 60 bytes more than its length in it, so
  its `rx_burst` is 57,344.
- The control ring is `rx_burst` plus the frames lwIP's timers, ARP requests and one flushed ARP queue can add in one
  pass: a DHCP message, a DNS query per DNS table entry and per `ARP_QUEUE_LEN` slot, and an ARP request per ARP entry.
  The reset ring holds `rx_burst` / 86 resets (666 for the AIC8800), one for each minimum-size TCP segment (54 bytes,
  plus 32) that one transfer can carry.

Frames are dropped only when frames keep arriving while the device takes none, as in the chip's pauses of 12 to
49 ms. A test fills one transfer with full-size echo requests while the device takes nothing, checks that every reply
is kept, and checks that a second such transfer loses replies and counts them.

A socket flow whose next hop has no ARP entry is parked: the task asks lwIP to send an ARP request and serves the flow
again when ARP input arrives, while its payload stays in the socket's own ring. lwIP's own UDP and raw clients (DNS,
SNTP, ICMP echo) have no socket ring, so `ARP_QUEUEING 1` (`ARP_QUEUE_LEN 8`, allocated from the task's single allocator
via `MEMP_MEM_MALLOC 1`) holds concurrent client packets on a pending ARP entry until the reply arrives and flushes them
in order. When DNS transitions from idle to pending, its retry timer base resets to the current timestamp so the first
retransmission waits a full `DNS_TMR_INTERVAL` (1 s). While any socket is parked or an ICMP echo is outstanding, the ARP
timer wakes every `ARP_TMR_INTERVAL` (1 s) to retransmit lost ARP requests. lwIP's own output asks again for an ARP entry
in use before it expires (`lwip:core/ipv4/etharp.c:765-781`), and a lookup does not, so the task sends that request
itself `ARP_MAXAGE - 15` seconds after it first uses an entry.

On link loss, `net_link_down` tears down DHCP (without transmitting `DHCPRELEASE`), clears the IPv4 address, netmask,
gateway, DNS servers, pending DNS lookups, pending ICMP echoes, ARP entries (including queued packets), fragment
reassembly and control-ring frames, aborts active TCP connections, and wakes TCP and UDP applications with
`SS_ST_ERROR` carrying `STCP_ERR_LINK_LOST`. TCP listeners stay bound across recovery while unaccepted connections are
closed. `reorder_reset` drops held receive-reordering MPDUs and frees their stores. `net_link_up` brings the interface
back up so DHCP or a static address can be re-acquired.

## Receiving: a direct path for TCP and UDP, lwIP for the rest

An IPv4 packet that is unfragmented, addressed to this host, with a valid header checksum, goes straight to the TCP or
to a UDP socket. Everything else, including ARP, ICMP, broadcasts, fragments and the replies to lwIP's DHCP and DNS
clients, is copied into a pbuf and given to lwIP. Two raw PCBs hand reassembled TCP and UDP datagrams back to the
task's transports (`lwip:core/ipv4/ip4.c:731` calls raw input before the protocol switch). The UDP one declines a
datagram for a port the task does not serve, so lwIP's clients still receive theirs.

An IPv4 UDP socket accepts up to 65,507 payload bytes if its transmit ring can
hold the record. IPv4's 16-bit total length includes the 20-byte base header
and UDP's eight-byte header. For a record larger than the link MTU, the network
task computes the UDP checksum over the record and emits fragments with one
identification value and offsets in eight-byte units. Each fragment is copied
from the ring directly into the device's transmit buffer. The sender retains
the record until the final fragment is committed. The IPv4 identification
counter advances for datagrams that can be fragmented, including those made by
lwIP. It wraps after 65,536 allocations. A receiver may still hold an earlier
datagram with the same addresses, protocol and identification when the counter
wraps within its reassembly lifetime.
[RFC 791 §3.1](https://www.rfc-editor.org/rfc/rfc791#section-3.1),
[RFC 768](https://www.rfc-editor.org/rfc/rfc768).

The network allocator provides storage for incoming fragments and their
datagram records. The reassembler groups fragments by IP addresses, protocol
and identification, then checks for gaps between queued ranges. A datagram
finishes when those ranges cover the payload through the final fragment.
The task schedules the next expiration while fragments are held, so it
releases incomplete datagrams even if traffic stops. If the allocator
refuses an incoming packet, the task may reclaim the oldest incomplete
datagram and retry once. It preserves any assembly the packet belongs to.
[RFC 791 §3.2](https://www.rfc-editor.org/rfc/rfc791#section-3.2),
[RFC 815](https://www.rfc-editor.org/rfc/rfc815).

UDP ports belong to lwIP: each task socket binds an lwIP PCB that holds its port and receives nothing. lwIP's DHCP
and DNS clients then cannot take a port a socket uses, nor a socket take theirs.

## Receive reordering per TID

Under a block-ack agreement an 802.11 receiver must deliver each traffic identifier's (TID's) frames in sequence
order, and the chip's firmware does not reorder ([radio data](radio-data.md)). `reorder.c` follows the vendor's driver
(`vendor:rwnx_rx.c:1398-1466`, `1642-1665`, window and timeout at `aicwf_txrxif.h:191-193`):

- a frame at the window start is delivered with the held frames that follow it;
- a frame inside the 64-number window is copied into the TID's store until the gap before it fills, or until 50 ms
  after the gap was first held, when the window skips to the first held frame;
- a frame beyond the window moves the window so that the frame is its last number;
- a frame behind the window start, a resend whose gap was already skipped, is delivered at once, since TCP accepts a
  late segment;
- a duplicate of a held frame is dropped;
- a QoS frame that the firmware does not mark for reordering means its TID has no agreement any more, so no later
  frame will fill the gaps; the driver calls `reorder_flush`, which delivers the TID's held frames in sequence, and the
  window starts again at the next marked frame (`vendor:rwnx_rx.c:1210-1268`, `2241-2245`).

The store counts the gaps given up after the hold (`expired_holds`) and the longest a filled gap waited
(`fill_wait_max_us`). Those two figures show whether the 50 ms hold, which is the vendor's value and not a
measurement, delays received frames on the board.

A frame in order costs one comparison, and the store of 64 frames is allocated at a TID's first gap. Frames without a
TID pass straight through.

## The socket rings and their protocol

A socket is a page of indices and two rings shared with the application (design section 3.2; `sockring.h` states the
rules in full):

- **Indices.** Each side owns one index of each ring and publishes it in the page. Indices count bytes from the
  socket's start in 64 bits. The application writes one cache line of the page and the kernel the other. The kernel
  keeps its own indices privately and never reads them back from the page.
- **Validation.** The kernel reads the application's indices once per pass. An index that moves backwards, or past
  what the other side's index allows, puts the socket in error with code 100; the task then reads that socket no more
  and aborts its connection.
- **Barriers and flags.** To sleep, a side sets its flag, executes a full barrier, and checks the ring again. To
  publish, a side writes its index, executes a full barrier, and reads the other side's flag. Either the sleeper sees
  the new index or the publisher sees the flag, so no wake is lost. A side wakes the other only when it finds the flag
  set.

A TCP socket's rings are the TCP's own rings (`stcp_rings`), so the application writes straight into the ring the TCP
sends from, and reads from the ring the TCP receives into. The kernel's TX index is the stream bytes acknowledged and
its RX index the bytes received in order. A UDP socket's rings hold records: an 8-byte header (length, port and IPv4
address, little-endian) and the payload. A listener's RX index counts the connections waiting for `net_tcp_accept`,
with no ring behind it.

## lwIP's timers run as one-shot deadlines

lwIP is configured with `NO_SYS`, `LWIP_TCP 0`, `MEM_CUSTOM_ALLOCATOR` on the task's allocator with `MEMP_MEM_MALLOC`,
and `LWIP_TIMERS_CUSTOM`. Its cyclic timers each count ticks of a fixed period (`lwip:core/timeouts.c:77-113`), and
running one k times in a row has the effect of k periods passing. So:

- DHCP's fine timer is due when a request times out, and its coarse timer at the lease's renewal, rebinding or
  expiry; both deadlines are read from `struct dhcp`. The fine timer's tick is 125 ms and each DHCP transmission
  restarts its phase, so the retransmission waits 125 ms, 250 ms, ... 4 s, 8 s ... 60 s after the n-th transmission
  (`SUNSTONE_DHCP_RETRY_MSECS`, with its reason in `network/lwip/sunstone_lwip_port.h`). The task logs each DHCP
  message it sends and each reply it receives as a milestone with the counter.
- DNS retries outstanding queries on one-second deadlines. A cached answer expires at its
  arrival time plus the resource record's TTL. Lookup checks the monotonic expiry time
  directly. A zero TTL or a TTL with the high bit set permits only the current answer.
  [RFC 1035 §3.2.1](https://www.rfc-editor.org/rfc/rfc1035#section-3.2.1),
  [RFC 2181 §8](https://www.rfc-editor.org/rfc/rfc2181#section-8).
- ARP ages entries the next time the task uses lwIP.
- IPv4 reassembly schedules the earliest expiration of any incomplete datagram.

The resolver uses the server list from the accepted DHCP acknowledgment. The
DHCP parser concatenates the DNS option's fragments in message order and
allocates resolver storage for the resulting addresses. A renewal replaces
the prior list. [RFC 2132 §3.8](https://www.rfc-editor.org/rfc/rfc2132#section-3.8),
[RFC 3396 §4](https://www.rfc-editor.org/rfc/rfc3396#section-4).

A link with no outstanding requests or fragments wakes the task for the DHCP lease.
lwIP keeps global state, so one process holds one task.

## Tests

`checks/net-task.c` tests the parts:

- every reordering rule above, across the 12-bit sequence wrap;
- index validation and wrapping records in the rings;
- two threads running the ring protocol on 8 MiB through a 4 KiB and a 1 KiB ring, each sleeping on a semaphore that
  the other posts only when it finds the flag set; a lost wake leaves both asleep and fails after 10 s. It runs under
  ThreadSanitizer;
- the task with a scripted device: DHCP's resend at its one-shot deadline and no pass before it, a UDP datagram that
  waits for ARP and follows the reply, checksums in both directions, a fragmented datagram reassembled by lwIP, the
  output order, an application that publishes an impossible index, and a TCP SYN.

`checks/net-task-sim.c` runs the task in simulated time against a model of the Wi-Fi chip. A board application on
another core drives a TCP bulk flow and a UDP echo every 10 ms through the ring protocol. A peer on the wired side of
the access point runs the same TCP with minimal ARP, DHCP, DNS and UDP echo servers. The board leases its address,
resolves the peer's name and resolves the gateway before the traffic starts. Every byte is checked at the receiver.

The chip model takes each property from a measurement ([design](designs/network-stack.md) sections 1, 7 and 9;
[radio data](radio-data.md)):

- 127 buffers, shared by the host's frames and received frames not yet read; 2 stay free for the firmware. The host
  reads the free count at each pass and keeps at most `Q` of its frames in the chip.
- Releases of 16 to 32 frames 0.54 ms apart; 1% of releases are followed by a pause of 12 to 49 ms, as in the TCP's
  simulation. Those figures were measured with the chip never empty; when it is, the model starts the next release
  0.54 ms after a frame enters.
- A confirmation, requested on the last frame of each transfer, arrives as a received record 1.1 to 1.4 ms after the
  transfer, or at the frame's release if later. The peer receives the frame 1.0 to 1.6 ms after the confirmation.
- 3 µs to set up a transfer and 15 µs per 1,536 bytes on the bus, 1.5 µs per register read; 16 µs per pass and
  4.2 µs per frame of CPU time (section 7); 5 µs from an interrupt to the task and 5.9 µs to wake an application.
- Towards the board, the access point holds 256 frames, drops on overflow and sends in releases like the chip's. This
  pattern is an assumption: no measurement records how the access point sends. A frame resent on the air arrives in
  the next release, behind later frames of its TID.

At each release, when the chip holds fewer of the host's frames than the release could free, the simulation records
why: a transfer was carrying frames; the host was at `Q`; the chip had freed buffers that the host had not yet read
of; or TCP had nothing to send. It also records how long the chip held none of the host's frames, and why.

### At Q = 16 the cap binds; at Q = 64 the chip does

Uploads, 10 s each after a 1 s warm-up, three seeds:

| `Q` | Confirmations | Throughput, Mbit/s | Release capacity unused | Chip empty of host frames | UDP echo p50 / p99 |
| --- | --- | --- | --- | --- | --- |
| 16 | yes | 130, 130, 132 | 33%, all at `Q` | about 62% of the time, waiting for the host to read the free count | 4.2 / 5.3 ms |
| 16 | no | 93, 94, 99 | 33%, all at `Q` | about 71% | 3.6 / 7.2 ms |
| 64 | yes | 317, 318, 326 | 3%, frames still on the bus | about 1% | 4.4 / 48 to 54 ms |
| 64 | no | 244, 253, 255 | 7%: 3% on the bus, 4% freed but not yet read | about 20% | 4.6 / 44 to 47 ms |
| none (125) | yes | 325, 332, 332 | 1% | about 0.4% | 5.7 / 53 to 69 ms |

The empty-chip shares come from one seed each.

- **At `Q` = 16** every release frees the host's 16 frames and empties the chip, which then waits for the host to
  learn of the free buffers, write 16 more, and reach the next release. The cap binds. Without confirmations the host
  learns only from the peer's ACKs and loses another 28%.
- **At `Q` = 64** the releases free 97% of what they could, so the chip's own release rate binds. The task is busy
  65% of the time, of which 45 points are bus transfers, with 18 frames written and 10 read per pass. The CPU share
  is therefore about 20%, and the hold of design section 3.3 is not needed: the chip binds before core 0 does.
- **Confirmations** carry the host's knowledge of free buffers. At `Q` = 64, throughput is 22% lower without them.
  The model does not include their cost on the air, which is larger: the board now sends data without them (below).
- **The UDP echo** waits for one frame per busy flow ahead of it. Its p99 under a bulk upload is the chip's 12 to 49 ms
  pauses, which no host order can shorten.

The board's uploads went from 86 Mbit/s at a cap of 16 to 218 to 243 Mbit/s at 64, so the board agrees that the cap
bound at 16. The simulation's rates are higher than the board's: at `Q` = 64 its chip sends 27,000 to 28,000 frames
per second, against the 21,900 that the driver-level measurement reached at the same cap. The release model frees up
to 32 frames whatever the chip holds, while the measured rate falls as the cap shrinks, so the model lacks how the
firmware's aggregation depends on the frames it holds. The simulation is not fitted to the board, so its rates
compare host choices, and the shares above show which resource binds.

### Reordering removes the SACKs that resent frames cause

Downloads with frames resent on the air, three seeds:

| Frames resent | Driver reordering | Throughput, Mbit/s | ACKs with SACK blocks per resent frame | Peer's fast recoveries (undone) |
| --- | --- | --- | --- | --- |
| none | yes | 308, 329, 341 | none resent; 109 to 120 SACK ACKs from 77 to 164 drops at the access point | 13 to 14 (0) |
| 1% | yes | 304, 317, 323 | 0.04 | 12 (0) |
| 1% | no | 308, 316, 326 | 0.90 | 36 to 53 (24 to 40) |
| 5% | yes | 300, 305, 325 | 0.01 | 12 (0) |
| 5% | no | 293, 300, 314 | 0.59 | 82 to 85 (68 to 72) |

With reordering, a resent frame causes no more SACKs than the access point's drops already do. Without it, almost
every resent frame makes the board acknowledge with SACK blocks, and the peer starts recoveries that D-SACKs later
undo. Throughput barely differs because the undo restores the window, and a resent frame waits one release, 0.54 ms,
in the store.

One figure does not match the board. The board reads about 8 frames per receive transfer at the median; the
simulation reads 18 to 20, because its access point sends in the chip's releases of 16 to 32. The model receives
27,000 to 31,000 frames per second, near the board's 30,000.

## On the board

The OS image (`cmake/sunstone-os-core.cmake`) runs the network task as the board's only network. It needs the radio
owner's event loop, so it exists only in builds that define `SUNSTONE_A733_RADIO_IRQ`, which every OS image does; a
radio built without that loop refuses to start a network.

- `drivers/net/aic8800_netdev.c` is the device. The radio owner calls its poll at the station's network stage, on
  the network core beside the radio's interrupt (core 5 in the OS image, `A733_SMP_NETWORK_CORE`;
  [service placement](designs/service-placement.md#the-rule)). A poll steps the transport, and keeps stepping while it parses a received
  transfer. It hands each data frame through reordering to `net_rx`, calls `net_rx_end` once the transfer's records
  are exhausted, and runs `net_pass` when a pass is due: a wake from `net_notify`, a received transfer, the pass's
  returned deadline, or room in the data worker after a pass that ran out of it.
- Frames are built in place in the data worker's request (`aic8800_data_reserve`, `aic8800_data_commit`), with the
  descriptor `pack` writes. `tx_room` is the frames the worker can pack now, 0 while a transfer has borrowed the
  request; the transport's own credit reading still decides how many go in each transfer. A frame's priority gives
  its access category as the vendor's `rwnx_tid2hwq` does.
- Data frames ask for no transmit confirmation and carry host id 0, as the vendor's do. With a confirmation asked on
  each transfer, the access point re-sent 10% of its MPDUs to the board and its MCS fell from 9 to 4 to 8
  ([radio data](radio-data.md)). The chip's free-buffer count, read before every transfer, tells the transport when
  frames have left. `aic8800_data.h` `confirm` still asks for them, as a measurement option.
- Reordering follows the vendor: only frames the firmware marks for it, never a group frame, and an unmarked unicast
  QoS frame flushes its TID first. An A-MSDU is one MPDU with one sequence number, so reordering decides once whether
  it passes, waits or is dropped, and keeps a waiting A-MSDU's subframes together in one slot until it releases them.
- The owner sleeps until the radio's interrupt, a task notification or the earliest of the station's bring-up bound, the transport's
  and the task's deadlines (`apps/os/board-radio.c` `event_work`).
- The data stage's client (`apps/os/radio-bench.c`) keeps its steps. It moves bytes on the socket rings from its own
  core and sleeps on the task's `wake_app` notification. The owner opens, connects and closes its sockets and starts
  the name lookup, asked through a request word and a notification (`owner_serve`). The exchange's bytes, its
  phases and its timings are read by `tools/lan_peer.py` and `tools/radio_result.py`.

The image serves the local exchange and the HTTP exchange. A link loss starts the link-loss recovery, which reassociates
([radio service stages](designs/radio-service-stages.md)). A
fixed address has no name server, since the task takes its name server from DHCP.

The image records core 0's time per task and per interrupt for each phase (`include/core_load.h`), and the radio's
interrupt (INTID 194) wherever it is routed. The network's time is the radio owner's, since the network task runs in
it; with the owner on the network core, core 0's record holds the other services alone. The record also lists the
owner's interrupt wakes by the time from the interrupt to the owner running, per phase, and `tools/radio_result.py`
reads them with the interrupt's rate and handler time as `timeline.interrupt_cost`. A build with
`SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE` routes INTID 194 to core 0 and keeps the owner on core 5, to measure what that
costs.

Six LAN runs on board 3-1 on 2026-12-18 compared the two placements, alternating, three each, from one tree. With the
interrupt on core 5 (entries 1797663983244168294-dfedf32e, 1797664159889850176-e65d2191,
1797664313061740763-b00abc21), the owner ran 3 to 4 us after the interrupt at the median, at most 6 us. With it on core 0
(entries 1797664089833916233-7756f3fa, 1797664236459172800-0929b87b, 1797664389644629185-f4c7e64d), the median was 4 to 5
us and the maximum 10 to 13 us: the cross-core wake adds about 1 us typically and 7 us at worst. The handler took 1.3 to
1.6 us per interrupt on core 0 and 1.5 to 2.0 us on core 5. The download raised about 9,000 interrupts a second, which
cost core 0 1.4% of its time. The rates overlapped: the reference upload ran at 223 to 281 Mbit/s with the interrupt on
core 5 and 134, 223 and 230 with it on core 0; the current upload at 175 to 199 against 171 to 192; the download at 271
to 287 against 289 to 292. Core 0 ran nothing else heavy in these runs, so they measure the wake and the handler alone,
not core 0's other services under this load, and not its longest masked spans.

The OS image replaced FreeRTOS+TCP with the network task after alternating runs of both on 2026-12-09, each with
6-second phases against the local peer on the same access point. The network task's TCP used CUBIC in these runs:

- Uploads: 98 to 272 Mbit/s with the network task, 34 to 197 Mbit/s with FreeRTOS+TCP, measured from the end of the
  first second.
- Download: 34.0 to 36.7 Mbit/s with the network task, 36.3 to 38.5 Mbit/s with FreeRTOS+TCP, a difference inside
  the runs' spread.
- Core 0 during the download: 1,075 to 1,222 ms with the network task, 1,288 to 1,963 ms for the radio owner and the
  IP task together with FreeRTOS+TCP.
- FreeRTOS+TCP failed to publish its record in three of four runs.

BBR, the TCP's default since then, uploads slower on the board. In four LAN runs on 2026-12-09 (entries
1796884579924709197-82e3e1c6, 1796886174998264973-9d1e3c4c, 1796886320432810919-0aa5e3b3 and
1796886381818686069-d3ae29c9) the current-flow upload ran at 21 to 58 Mbit/s after its first second, with no loss,
against 98 to 205 Mbit/s with CUBIC. The pacing gate blocked 640 to 700 output calls per second in that upload,
including calls triggered by incoming ACKs. Core 0 spent 20 to 53 ms per uploaded megabyte, against 13 to 14 ms with CUBIC. The download, 30.4 to
46.6 Mbit/s after its first second, overlapped the CUBIC runs.

Two changes followed: BBR's ACK-aggregation allowance was restored, and data frames stopped asking for transmit
confirmations ([radio data](radio-data.md)). One LAN run with both (entry 1796888342565645055-e2517f77) uploaded at
192 Mbit/s in the current flow after its first second, with 2,170 pacing waits a second, and downloaded at
214 Mbit/s. Core 0 spent 9.3 ms per uploaded megabyte. The run does not separate the two changes' shares. The
internet HTTP download that followed (entry 1796888420742712023-77810dca) received 90,000,000 bytes at 257 Mbit/s,
with no MPDU re-sent by the access point.

## Running the checks

```
python3 tools/fetch-sources.py lwip
python3 checks/net-task.py --sources ~/.cache/sunstoneos/sources --output DIR
```

The check builds lwIP from the pinned source, runs the unit tests under AddressSanitizer with UndefinedBehaviorSanitizer
and under ThreadSanitizer, runs two short simulations under the first two, and then runs the scenarios above at
`-O2`. It asserts that every byte arrives intact, that the idle task takes no pass, that the cap is the main cause of
short releases at `Q` = 16 and no cause at 64, and that reordering cuts the SACKs per resent frame at least tenfold.
It takes about 15 s.

## Remaining

- Robot-facing latency under load: the 99th-percentile round trip of the peer's pings during an upload was 46 to
  546 ms on both stacks.
- The OS side for applications: the application's mapping of the socket pages, the POSIX and ring calls of stage 4,
  and `SO_PRIORITY` from the creating thread.
- ICMP errors to the TCP (path MTU discovery, RFC 5927 checks).
- An application that notifies the task without publishing costs a pass each time; nothing limits that rate yet.
