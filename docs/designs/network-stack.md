# A network stack built around batches, shared rings and one bus owner

The OS image runs this stack over interrupt-driven SDIO with the AIC8800.
The radio owner runs the network loop in the [elastic A55 pool](service-placement.md).
The radio interrupt stays on core 0. Applications use SunstoneOS TCP and UDP calls backed by shared
rings. The host checks cover the protocol code and interoperation with a
Linux guest. Board results cover DHCP, TCP transfers, SSH and a forced
disconnect followed by a new HTTP connection. Mixed-load latency and recovery
qualification remain open. [Network task](../network-task.md)
[TCP checks](../network-tcp.md)

The stack supports robots that stream camera images and lidar scans while
exchanging small control messages. Bulk transfers must leave time for
application deadlines, including when inference runs on other cores.

Paths beginning with `vendor:` refer to the radio vendor's Linux driver under
`~/.cache/sunstoneos/sources/radio/kernel/drivers/net/wireless/aic8800/aic8800_fdrv/`.
Paths with `lwip:` refer to the pinned lwIP source in `sources.lock.json`.
Paths with `linux:` refer to Linux commit e844957 in the development cache.

## 1. The hardware sets the costs that matter

The Wi-Fi chip is an AIC8800 D80. It is a *full-MAC* chip: its own firmware runs the 802.11 protocol (association,
encryption, retransmission over the air), so the host exchanges ordinary Ethernet frames with it, each wrapped in a
short header. The chip is connected by *SDIO*, the SD card bus used for peripheral devices. On SDIO the host issues two
kinds of command:

- **CMD52** reads or writes one byte-wide register in the chip. The host uses it to read the chip's status and its
  count of free buffers.
- **CMD53** moves a block of data between memory and the chip. The host's controller does this by *DMA* (direct memory
  access): the controller copies the data itself while the CPU does other work, and raises an interrupt when it ends.

The A733's DMA is not *cache-coherent*: the controller reads and writes memory without looking at the CPU caches. So
before the controller reads a buffer, the CPU must *clean* it, writing any modified cache lines back to memory. Before
the CPU reads a buffer the controller wrote, it must *invalidate* those lines so it does not read stale copies. No
device on this chip is marked coherent in the board's device tree (`sun60iw2p1.dtsi`).

| Quantity | Value | Source |
| --- | --- | --- |
| Bus | 200 MHz, 4 data lines, one direction at a time: about 100 MB/s, 15 µs for one frame record of 1,536 bytes | [radio data](../radio-data.md) |
| Largest transmit transfer | 64 frame records, 98,304 bytes, about 1 ms of bus time | `vendor:aicwf_txrxif.h:27` |
| Largest receive transfer | 112 blocks of 512 bytes, 57,344 bytes | `include/aic8800_sdio_transport.h:8` |
| Chip buffers | 127, shared between frames waiting to be sent and received frames not yet read; the chip raises no interrupt when one frees | [radio service stages](radio-service-stages.md) |
| Checksum offload | None: the host computes every TCP and UDP checksum | `vendor:rwnx_rx.c:1088` is the only use, in monitor mode |
| Waking a task from an interrupt | 3.97 µs on the same core, 5.91 µs from another core | [service placement](service-placement.md) |
| Air rate of the measured bench link | 433 Mbit/s (802.11ac, 80 MHz channel, one spatial stream, MCS 9) | [radio service stages](radio-service-stages.md) |

Three consequences follow.

1. **Per-frame work must be a few microseconds, with no task switch per frame.** At the air rate, TCP carries roughly
   20,000 to 25,000 full-size frames a second. A sleep and wake of 12 µs per frame would alone take 30% of a core.
2. **The bus is serial.** Two transfers can never run at once, so one execution context should own the bus. Splitting
   bus work across threads only adds a lock that they contend for.
3. **The host can only reorder frames before they enter the chip.** Once a frame is in one of the chip's 127 buffers,
   it waits behind every frame queued ahead of it. Latency under load therefore depends on how many frames the host
   lets into the chip, and on which frame it hands over next.

The firmware frees buffers in bursts, with measured gaps of 12 to 49 ms
between some releases. Section 9 gives the conditions and the chip-level rates.

<a id="2-the-freertostcp-stack-spent-its-time-on-structure"></a>

## 2. Shared buffers and one owner bound the host work

The OS image links the native network task and lwIP's IPv4 layer.
The owner reads receive records from the SDIO buffer, writes payloads
directly into socket rings, and builds transmit records in the transfer
buffer. Applications exchange bytes and notifications with that owner
through the socket rings. This avoids a separate IP task and per-frame
messages across a FreeRTOS queue. [Network task](../network-task.md)

## 3. The design

### 3.1 One network task, shared rings above it, interrupts below it

```
 application core                 movable radio owner                             Wi-Fi chip
 +---------------------+  socket   +------------------------------------------+   CMD53    +-----------+
 | send(): copy into   |  rings    | network task: sockets, TCP, UDP,          | =========> | up to Q   |
 |   the TX ring       | ========> | choice of the next frame, frames built in | <========= | host      |
 | recv(): copy out of | <======== | and parsed from the DMA buffers           |            | frames    |
 |   the RX ring       |           | lwIP: IPv4, ARP, ICMP, DHCP, DNS          |            +-----------+
 +---------------------+           +------------------------------------------+                  |
                                     ^ notify                                                     |
                                   SDIO interrupt handler: acknowledge, notify  <-----------------+
                                   supplicant task (lower priority): Wi-Fi key exchange
```

- **Network owner.** The radio owner serializes SDIO, IPv4 and socket state.
  It runs a network pass when input arrives, an application publishes work, a
  deadline expires or the transport can pack more data after running out of
  room. It waits for work using interrupts, notifications and absolute
  deadlines.
- **Interrupt handler.** The handler masks INTID 194 and notifies the owner.
  The owner checks and acknowledges controller status before rearming the
  interrupt. Data transfers use the controller's DMA completion and error
  reporting. [SDIO interrupt handling](network-owner-events.md)
- **Supplicant.** Wi-Fi authentication runs in a separate task. The radio owner
  dispatches its control exchanges through the radio transport.
- **Placement.** The default pool uses cores 1–5 except declared real-time cores and, while reserved for the NPU, core 1.
  The comparison with the pool disabled pinned the owner and INTID 194 to core 5.
  The board recorded 39.8% owner running time during a 241.4 Mbit/s download with no radio-owner time or
  INTID 194 deliveries on core 0. [Service placement evidence](../evidence/service-placement.jsonl)

### 3.2 A socket is a pair of byte rings shared with the application

A *ring* is a circular buffer with a producer index and a consumer index. The producer writes at its index and
advances it; the consumer reads at its index and advances it; the bytes between the two are the ring's contents. Each
socket has one ring for sending (*TX ring*) and one for receiving (*RX ring*), in memory that both the application and
the kernel can access. `send` copies bytes into the TX ring and `recv` copies bytes out of the RX ring. Neither enters
the kernel unless it must wake the other side. This follows the project rule that hot paths pass through shared rings.

- **Size.** The application supplies the buffer size when it opens the
  socket. The owner uses it for both rings. A listener specifies the size for
  each accepted connection.
- **Window scaling.** TCP's receive window field is 16 bits, so without the *window scale* option (RFC 7323) a
  connection can have at most 64 KiB in flight, which at a 20 ms round trip is 26 Mbit/s. The stack offers the option
  on every connection, with the shift that covers the RX ring.
- **The ring protocol.** The application may be buggy or hostile, so the kernel must never trust what it reads from
  shared memory.
  1. Each side owns one index and publishes it in the shared page. The kernel keeps its own index in private memory
     and never reads it back.
  2. The kernel reads the application's index once per pass. If the distance from its own index is larger than the
     ring, the socket is in error.
  3. To sleep, a side sets its *sleeping* flag, executes a full memory barrier, and checks the ring once more. To
     publish, a side writes its index, executes a full barrier, and reads the other side's flag. The barriers order
     the write before the read on both sides, so a wake can never be lost. A side makes a kernel call to wake the other
     only when it finds the flag set.
  4. `send` and `recv` copy in at most two parts, at the point where the ring wraps.
- **Ring calls.** The internal socket ring provides `ss_sock_tx_reserve`,
  `ss_sock_tx_commit`, `ss_sock_rx_peek` and `ss_sock_rx_consume`.
  The public application kit exposes copying calls through
  [TCP](../../include/sunstone_tcp.h) and [UDP](../../include/sunstone_udp.h).
- **Datagrams.** A UDP socket's ring holds records with an eight-byte header.
  When a send runs out of room, the application publishes the required record
  size with its wait flags and rechecks space. The network task wakes a
  transmit waiter when the whole record fits or the socket fails. A receive
  wait can stay armed at the same time.

An application may overwrite bytes in the TX ring that TCP has sent but not yet seen acknowledged. Retransmission then
sends the new bytes, which is harmless: TCP computes the checksum while it copies the bytes into the frame, so every
frame is valid.

### 3.3 The task works in batches

Each bus transfer has a fixed cost (interrupts, a wake, register reads, setting up the DMA), which is shared among the
frames it carries. Linux batches in two ways.

- **Receiving.** Linux's *NAPI* interface turns off a device's interrupt after the first one, polls up to a budget of
  64 frames, and turns the interrupt back on when the device is empty, so a busy device costs one interrupt per batch.
  A delay before the interrupt is turned back on (`gro_flush_timeout`, `linux:net/core/dev.c:7052`) is a setting per
  device.
- **Sending.** Linux's *autocorking* (`linux:net/ipv4/tcp.c:734-770`) holds a small write while the socket's earlier
  data is still in the device's queue, and sends the accumulated data when the device reports that data done. Its
  source describes the result as batching with "no need for a timer, and with no latency trade off".

The AIC8800 path batches work that arrives while a transfer is in flight.
It handles completed receive transfers before running the network pass and
flushes packed output when it has room. Section 7 models an optional extra
hold for short batches. The shipping path has no configurable batch hold.

### 3.4 Receiving

1. The chip raises its card interrupt. The handler notifies the task, which reads the chip's receive status by CMD52
   and issues one CMD53 into a receive buffer. The driver cleans the DMA span before the read and invalidates it on
   completion. Keeping dirty cache lines out of the DMA interval matters because the host writes the Ethernet
   source and destination into the receive buffer when reconstructing headers for lwIP.
2. The driver parses the frame records in place. The chip sometimes delivers an *A-MSDU*, several Ethernet payloads
   packed into one 802.11 frame. The driver validates each subframe and passes it to the network task as an
   Ethernet frame. Receive reordering keeps the subframes together until it
   releases their 802.11 frame.
3. **Reordering.** 802.11 sends frames in *A-MPDUs*, bursts of up to 64 frames acknowledged together by a *block
   acknowledgement*. A frame lost on the air is resent after later frames of its burst have already arrived. Each
   priority class has its own sequence numbers, identified by a *traffic identifier* (TID). The driver keeps a store
   of up to 64 frames per TID. A frame that arrives after a gap in its TID's sequence is copied into that store and
   released when the gap fills, or after `reorder_hold`. The vendor's driver does the same with a window of 64 and a
   timeout of 50 ms (`vendor:aicwf_txrxif.h:193-194`). The 802.11 standard requires the receiver of a block-ack
   agreement to deliver each TID's frames in sequence order, and this chip's firmware does not reorder
   ([radio data](../radio-data.md)), so the host must. Without reordering, every resent frame makes the board send
   duplicate TCP acknowledgements, which the peer reads as packet loss, and a UDP application receives datagrams out
   of order. Copying the frame means no receive buffer stays in use after its pass. When a block acknowledgement is
   lost, the access point can resend frames the board already has. The store
   drops a duplicate of a frame it still holds. It passes a frame behind the
   current window through to TCP.
   [Reordering rules](../network-task.md#receive-reordering-per-tid)

   The store costs one sequence comparison per frame while frames arrive in order, and its memory is allocated only
   at the first gap. It is sized for the worst case, because the rate of resent frames depends on the link. On a bench
   link with no failed transmissions, 2 of 76,149 frames arrived out of order. A robot at the edge of coverage, moving,
   or sharing the channel can see more resends. A gap stays open until the
   missing frame arrives or the hold expires.
4. Unfragmented IPv4 unicast TCP and UDP packets for the local interface
   can take the direct transport path. lwIP processes ARP, ICMP, broadcasts
   and fragments. It passes reassembled TCP and UDP to the transports.
5. TCP verifies the checksum and copies the payload into the RX ring at the position its sequence number gives. Data
   that arrives out of order is written at its place, so TCP needs no list of held segments.
6. At the end of the pass the task sends one acknowledgement per connection and wakes each reader that sleeps. Linux
   reaches the same count by a different route. It acknowledges once more than one full-size segment has arrived
   (`linux:net/ipv4/tcp_input.c:6221-6226`), but its *GRO* layer first merges the consecutive segments of one batch
   into a single large segment, so a batch earns one acknowledgement. When data arrives out of order, Linux also
   compresses up to 44 duplicate acknowledgements into one, sent within 1 ms (`tcp_input.c:6254-6290`,
   `linux:net/ipv4/tcp_ipv4.c:3520-3522`).

### 3.5 Sending

1. The network task schedules the highest-priority flow first. Within a
   priority, deficit round robin gives each flow a byte allowance and serves
   newly active flows before busy flows. Public sockets share one priority.
   Internal lwIP control traffic and TCP resets have the highest priority.
2. Frames that lwIP itself makes (ARP, ICMP, DHCP and DNS) wait in a kernel ring that is served as one flow. If that
   ring is full, the frame is dropped and counted.
3. TCP cuts a segment from the TX ring at the moment it is chosen, limited by the peer's advertised window and by
   the *congestion window* (TCP's estimate of how much data the network can hold without loss). The task builds the
   frame directly in the transmit DMA buffer and copies the payload from the ring while computing the checksum. The
   route and next hop come from lwIP (`ip4_route`, `etharp_find_addr`).
4. The task reads the chip's count of free buffers by CMD52, sends the frames by one CMD53, and then reads the
   receive status. That last read is needed because the controller misses a card interrupt raised during a write
   ([radio data](../radio-data.md)). When both directions have work, the task reads before it writes, because unread
   received frames occupy buffers that sending needs.
5. The transport checks the chip's free-buffer register before writing.
   Ordinary traffic observes the 64-buffer cap and the firmware reserve of
   two. Credit pressure schedules a deadline to check again. Production data
   frames do not request transmit confirmations. The board's confirmation
   experiment observed more air retries and a lower modulation rate.
   [Radio data](../radio-data.md)

The transport can keep packed records in its current request while waiting
for firmware credits. Newly active flows are expedited at the next scheduling
decision. Their socket priority gives no bound on SDIO, firmware or access
point wait. A normal unfragmented TCP or UDP payload crosses two copies with
the application API, once between the application and its ring and once
between the ring and the device buffer. Reordering and lwIP's receive path
can add copies.

### 3.6 Devices, power and what is removed

- **Device interface.** A device implements `tx_room`, `tx_reserve`,
  `tx_commit` and `tx_flush`. It calls `net_rx` for each frame and
  `net_rx_end` after a receive transfer. Each frame is valid during its
  receive call. The AIC8800 is the only device integrated in the OS image.
  lwIP's global state limits the process to one network instance.
- **Idle.** The stack replaces lwIP's cyclic timer with one-shot deadlines
  through `LWIP_TIMERS_CUSTOM`. lwIP uses the OS heap through
  `MEM_CUSTOM_ALLOCATOR` and `MEMP_MEM_MALLOC`.
- **Bus sleep.** After 30 ms of eligible inactivity the transport lets the
  bus interface sleep. A wake has a bounded register handshake. The public
  socket and Wi-Fi settings do not expose a per-application override.
  [AIC8800 transport](../../drivers/net/aic8800_sdio_transport.c)

## 4. The stack keeps lwIP's IP layer and has its own TCP

lwIP is a widely used small TCP/IP stack under the BSD licence. Its IP layer suits this design: IPv4, ARP, ICMP,
fragment reassembly, DHCP and DNS. Its TCP does not, for five reasons found in its source:

- The receive window and the window scale are compile-time constants shared by every connection
  (`lwip:core/tcp.c:1156,1896`), so a socket's window cannot follow its ring size.
- It acknowledges every second segment and starts output after every received segment (`lwip:include/lwip/priv/tcp_priv.h:445`,
  `lwip:core/tcp_in.c:553`), so it cannot batch acknowledgements or let the task choose which flow sends next.
- It counts time in ticks of 250 ms and 500 ms, with no lower limit on the retransmission timeout
  (`lwip:core/tcp_in.c:1374-1387`). Run with a shorter tick, the timeout would fall below the chip's 12 to 49 ms gaps
  between buffer releases and fire spuriously.
- It sends *SACK* blocks, which tell the peer which data arrived, but it ignores the peer's SACK blocks when it
  is the sender. An upload therefore recovers from loss one segment per round trip.
- It holds out-of-order segments as a list of buffer references.

Changing these means patching the most complex part of lwIP and then maintaining those patches. The stack therefore
uses lwIP with its TCP turned off (`LWIP_TCP 0`) and adds its own TCP and UDP sockets, about 4,000 lines. Each
requirement above becomes the natural form of a TCP that indexes its rings by sequence number:

- the window is the free space in the socket's RX ring;
- acknowledgements and output happen once per pass;
- timers are one-shot deadlines, with the retransmission timeout computed by RFC 6298 and floored, as Linux floors it
  at 200 ms (`linux:include/net/tcp.h:162`), above the chip's
  measured release gaps;
- loss recovery uses SACK (RFC 6675) and RACK-TLP (RFC 8985), which also detects loss of the last segment of a burst
  without waiting for a full timeout;
- out-of-order data is written straight to its place in the ring.

The host checks run scripted exchanges, simulations with modeled radio
timing and interoperation between the host-compiled TCP and Linux in QEMU.
Board qualification covers the measured workloads described with the
[network task](../network-task.md#on-the-board).

## 5. Protocol work runs in the network task

Linux splits protocol work between several contexts.

- **Sending.** `send` runs TCP in the calling thread: `tcp_sendmsg_locked` copies the data and calls `tcp_push`, which
  transmits whatever the window allows (`linux:net/ipv4/tcp.c:1122,1417-1430`; `tcp_output.c:3301`).
- **Acknowledgements.** A received segment is processed in a *softirq*, Linux's deferred interrupt work, on the core
  that took the interrupt, or on the reader's core when *receive flow steering* is enabled. Processing an
  acknowledgement calls `tcp_data_snd_check`, which sends the data the acknowledgement allows
  (`linux:net/ipv4/tcp_input.c:6206-6210`). So a sender that keeps the link busy sends most of its segments from
  softirq, at no thread's priority.
- **Device completions.** When a throttled socket's frame is freed, the per-core work list of TCP small queues sends
  more, again in softirq (`tcp_output.c:1327-1500`).
- **Contention.** Softirq takes the socket's lock. If the application holds the socket at that moment, the segment
  goes to a *backlog* that the application's thread processes when it releases the socket
  (`linux:net/ipv4/tcp_ipv4.c:2257-2263`; `tcp_output.c` `tcp_release_cb`).
- **The bus.** The caller never drives the SDIO bus: the vendor's driver queues the frame and wakes its own bus thread
  (`vendor:aicwf_sdio.c:1027,1049`).

| | Protocol work in the network task (chosen) | Send path in the calling thread, as in Linux |
| --- | --- | --- |
| Owner core per frame | 4.2 µs plus a share of the pass | The same for a busy sender driven by acknowledgements. About 2.1 µs for a sender that sends as it produces. |
| Application core per frame | 0.4 µs to copy; none with ring calls | The same for a busy sender; about 2.2 µs, plus about 0.3 µs to enter the kernel, for a sender that sends as it produces |
| What a calling thread waits for | `send` copies and returns. It never takes a lock | `send` runs TCP output for every segment the window allows. It shares a socket lock with core 0 and can wait for core 0's processing of that socket |
| A second device | One task carries all protocol work | Sending spreads over the application cores |
| Simplicity | One context, no locks, deterministic tests | Socket ownership, a backlog for packets that arrive while the socket is locked, a kernel send path, and timers as a third context |

The comparison above uses estimates for the protocol owner's CPU costs.
Consider moving protocol work to another task only if a
mixed-workload trace identifies owner CPU contention as a limit. Measure the
owner's runnable delay, wait for SDIO or credits, and end-to-end application
latency in the same workload.

## 6. Latency the host controls, and latency it does not

Measure from application publication to the end of the frame's SDIO write,
then from the write to arrival at the peer. The first interval includes task
wake, protocol work, bus wake on idle links, and waits behind an active
transfer or for firmware credits. The second includes firmware and access
point queues and air retries. Chip-level tests found 12 to 49 ms gaps in
buffer releases and little benefit from placing a voice frame behind queued
best-effort traffic. Application socket priority currently defaults to
best effort. [Radio data](../radio-data.md)

## 7. Expected cost

The model charges each frame and each pass a fixed cost.

    owner core share = frame rate × (c_f + c_pass / n)

where `c_f` is the CPU time per frame, `c_pass` the CPU time per pass, and `n` the frames per pass.

**Measured inputs:** the wakes of section 1; cache maintenance at 4.8 ns per 32-bit word, 1.9 µs per frame record (a
soft figure, which includes timestamp reads); one A55 copies at 5.5 GB/s ([DRAM bandwidth](dram-bandwidth.md)).
**Estimated inputs:** protocol work 1.5 µs per segment; checksum and copy 0.6 µs; building or parsing a record 0.2 µs;
interrupt entry and handler 1 µs; a CMD52 waited for in place 1.5 µs; setting up a CMD53 3 µs.

From these, `c_f` is 4.2 µs. A receive pass costs `c_pass` = 16 µs: two interrupts, two wakes, two CMD52 and one CMD53
setup. A transmit pass costs 11 µs, or 16 µs when a sender's notification woke the task.

| Traffic | Frames per pass | Owner core | Application core |
| --- | --- | --- | --- |
| Busy, 25,000 frames/s, arriving evenly | 1.2 without the hold; 5 with it | 44% without the hold; 19% with it | 1% (copy) |
| Busy, 25,000 frames/s, 16 frames per receive transfer | 16 | 13% | 1% |
| Busy at 7,000 frames/s | 1.4 | 11% | 0.3% |
| One 1,472-byte datagram every 50 µs | 1.3 without the hold; 4 with it | 40% without the hold; 16% with it | 0.8% to copy, 0.25% for 5,000 notifications/s |
| Camera stream: 30 images/s of 100,000 bytes | about 8 | 1.2% | 0.08%; none with ring calls |

The return direction of a TCP flow adds an estimated 2 to 5% of a core for
acknowledgements. The model divides two owner wakes per pass by the number
of frames in the pass.

The model gives a host capacity of at least 140,000 frames/s and an SDIO
capacity of about 60,000 frames/s. The chip-level tests in section 9 measure
a lower ceiling on the tested link. The model does not qualify end-to-end
throughput or latency.

## 8. Stages

| Stage | Implemented scope | Qualification still open |
| --- | --- | --- |
| 0 | Chip-level throughput, buffer releases and access-category measurements | Representative links with interference |
| 1 | SDIO interrupts, DMA and event-driven waits | Wake and service margin under concurrent load |
| 2 | Aggregation and firmware-credit admission in the native transport | Tail latency under sustained mixed traffic |
| 3 | Native TCP and UDP over lwIP IPv4, shared socket rings and per-TID reordering | Throughput against the chip ceiling, owner CPU time against the model, and control latency during bulk transfer and loss |
| 4 | Public TCP, UDP, DNS and mDNS calls | Application wake latency under network load against the [latency criteria](../status/latency.md) |
| 5 | A device interface used by the SDIO radio | Integration of a second network device |

## 9. What stage 0 measured

The chip's properties are named parameters of the design. A driver-level test with no IP stack measured most of them
on a bench link: 802.11ac at 80 MHz, MCS 9 throughout ([radio data](../radio-data.md)). A link at longer range or
with interference has lower rates and more resent frames, so the values below are the chip's ceilings, not the
operating conditions the design must handle.

| Parameter | Meaning | Measured | What it decides |
| --- | --- | --- | --- |
| `R_tx` | Frames per second the chip sends | 27,900 (335 Mbit/s) with no cap, 21,900 at a cap of 64, and 16,900 at 16 | The send ceiling for each measured cap |
| `R_rx` | Frames per second the chip receives | About 30,000 (360 Mbit/s), 8 frames per read at the median | The receive ceiling |
| `burst`, `gap` | Frames freed per release, and time between releases | 16 to 32 frames, 0.54 ms apart at the median | How quickly the host learns of free buffers |
| `Q` | Most frames from the host in the chip at once | A cap of 16 costs 40% of the send rate and a cap of 64 costs 22%. Latency from the end of a transfer to arrival at the peer, p99: 32 ms at 16, 22 ms at 64, 29 ms with none | The trade between throughput and latency under load; set per link from these measurements |
| `confirm` | Whether transmit confirmations for data frames arrive at air completion | Every one requested arrived, 1.1 to 1.4 ms after its transfer and before the peer received the frame | Buffer release can be learned from an event |
| `ac` | Whether a higher access category passes queued best-effort frames | Barely: at full rate voice frames wait about as long as best-effort frames | Socket priority still sets the access category, for the access point's benefit, but the host's send order and `Q` carry control latency |
| `reorder_hold` | Delay of a resent frame behind later frames of its burst | 0.15 and 0.19 ms on the bench link | Starts at the vendor's 50 ms bound until links with frequent resends are measured |
| `bus_wake` | Time of the wake handshake after the bus interface sleeps | Not yet measured | Latency on an idle link |

For about 5 s after each association the firmware sends single frames, about 420 a second, before it sets up its
block-ack agreement. The host sends no command that controls this, and the vendor's driver sends none either. An
application sees this once per association, and again after each roam to another access point.

<a id="10-decisions-for-the-owner"></a>

## 10. Qualify mixed application traffic

Use the existing LAN peer and radio timeline to measure a small control
exchange and an SSH command during bulk transfer and concurrent inference
on the application cores. Record tail latency, lost or late control messages,
throughput and application wake latency. Test the same workload after link
recovery. These measurements can identify whether the next change belongs
in socket backpressure, owner scheduling, SDIO admission or the application.
