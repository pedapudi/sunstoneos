# A network stack built around batches, shared rings and one bus owner

Status: **stage 3 is implemented and runs on the board.** Stage 0, a measurement of the Wi-Fi chip, is done
(section 9). Stage 1, an interrupt-driven SDIO host, is in progress. Stage 3 has two parts: the TCP, tested against
itself in a simulation of the chip and against Linux ([the SunstoneOS TCP](../network-tcp.md)), and the network task of
sections 3.1 to 3.6 with lwIP, UDP and shared-ring sockets ([the network task](../network-task.md)). The OS image's
Wi-Fi network has run on the network task since 2026-12-09, and FreeRTOS+TCP is removed. The owner has one decision open,
listed in the last section.

SunstoneOS is a general-purpose real-time operating system built on FreeRTOS SMP. It runs on the Allwinner A733 of the
Orange Pi Zero 3W, which has six Cortex-A55 cores (numbered 0 to 5) and two Cortex-A76 cores (6 and 7). Its
applications include robots that stream camera images and lidar scans over Wi-Fi while exchanging small control
messages, so the network must give high throughput and low latency at the same time, without disturbing the timing of
real-time tasks on the application cores.

This document describes a network stack for that purpose. It assumes the reader knows programming, threads,
interrupts, and the basics of TCP/IP. Terms beyond that are explained where they first appear. Paths are relative to
the repository root unless they begin with `vendor:`, which stands for the chip vendor's Linux driver at
`~/.cache/sunstoneos/sources/radio/kernel/drivers/net/wireless/aic8800/aic8800_fdrv/`, or `lwip:`, which stands for the
`src/` directory of the lwIP source at
`~/.cache/sunstoneos/sources/lwip-af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75/` (pinned in `sources.lock.json`), or `linux:`, which
stands for the Linux source at `~/.cache/sunstoneos/sources/linux-net/linux/` (commit e844957). Linux is under the GPL,
so this design takes behaviour from it and copies no code.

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
| Air rate of the current link | 433 Mbit/s (802.11ac, 80 MHz channel, one spatial stream, MCS 9) | [radio service stages](radio-service-stages.md) |

Three consequences follow.

1. **Per-frame work must be a few microseconds, with no task switch per frame.** At the air rate, TCP carries roughly
   20,000 to 25,000 full-size frames a second. A sleep and wake of 12 µs per frame would alone take 30% of a core.
2. **The bus is serial.** Two transfers can never run at once, so one execution context should own the bus. Splitting
   bus work across threads only adds a lock that they contend for.
3. **The host can only reorder frames before they enter the chip.** Once a frame is in one of the chip's 127 buffers,
   it waits behind every frame queued ahead of it. Latency under load therefore depends on how many frames the host
   lets into the chip, and on which frame it hands over next.

The firmware itself limits what the host can achieve. In the board records it frees buffers in bursts, with gaps of 12
to 49 ms between some bursts, and the fastest recorded uploads ran at 72 to 74 Mbit/s
([radio service stages](radio-service-stages.md)). Section 9 lists the chip properties that stage 0 measures.

## 2. The FreeRTOS+TCP stack spent its time on structure

Before stage 3 the stack was FreeRTOS+TCP with a SunstoneOS driver. A board profile of an upload at 78 to 88 Mbit/s on 2026-12-09, whose
records are not yet in the repository, measured:

- the radio driver's task (the *radio owner*) busy 55 to 93% of core 0, which is 80 to 140 µs of CPU time per frame;
- 8,413 sleep-and-wake cycles of that task in 832 ms, about 1.4 per frame and 12 µs each;
- 2,079 passes of that task that found nothing to do.

The cost comes from four structural choices.

| Choice | Where | Cost |
| --- | --- | --- |
| Six copies of each transmitted frame | Application to socket buffer and socket buffer to network buffer (in FreeRTOS+TCP); network buffer into a queue entry (`drivers/net/aic8800_network.c:247`); into and out of a FreeRTOS queue, which copies its 1,528-byte entries by value (`aic8800_network.c:251,453`); into the bus transfer (`drivers/net/aic8800_data.c:94`) | Memory traffic, and cache maintenance on every copy |
| Four copies of each received frame | Bus buffer to frame (`aic8800_data.c:298`), frame to network buffer (`aic8800_network.c:429`), network buffer to socket buffer, socket buffer to application | The same |
| One central protocol task | FreeRTOS+TCP runs all protocol work in one *IP task*. Every received frame and every socket call becomes a message on one queue of about 1,165 entries (`network/include/FreeRTOSIPConfig.h:26-27`) | Every frame and call costs a queue operation and a task switch, and a ping waits behind every message queued ahead of it |
| A polled bus driver | `sunxi_sdio_poll` (`drivers/storage/sunxi_sdio.c:682`) advances each transfer one step per call, with time and ownership checks on register accesses | The radio owner wakes repeatedly to advance transfers that the controller would report by interrupt |

FreeRTOS+TCP also has no TCP congestion control: its pinned version 4.4.2 has no congestion window, slow start or
equivalent anywhere in its source.

## 3. The design

### 3.1 One network task, shared rings above it, interrupts below it

```
 application core                 core 5 in radio builds                          Wi-Fi chip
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

- **The network task** is the only context that touches the bus, the chip's queue and the protocol state. It sleeps
  until one of three things wakes it: the SDIO interrupt, an application's ring notification, or its earliest protocol
  deadline. It then does one bounded *pass*: at most one receive transfer and one transmit transfer. Afterwards it
  checks its inputs again, so other tasks on that core still run by priority.
- **The interrupt handler** acknowledges the controller's interrupt and notifies the task. It issues no bus commands.
  A CMD52 takes about 0.7 µs on the wire at 200 MHz, less than an interrupt costs, so the task issues it and waits for
  its completion in place. The controller's own response timeout bounds that wait. A CMD53 ends with the controller's
  data-complete interrupt.
- **The supplicant**, the code that runs the Wi-Fi key exchange, has its own task at lower priority. Its
  authentication arithmetic takes milliseconds to tens of milliseconds, which must not delay data frames. It exchanges
  its frames with the network task through a ring like any socket.
- **Placement.** Radio OS builds pin the network owner to core 5 and route INTID 194 to the same core.
  The board recorded 39.8% owner running time during a 241.4 Mbit/s download with no radio-owner time or
  INTID 194 deliveries on core 0. [Service placement evidence](../evidence/service-placement.jsonl)

### 3.2 A socket is a pair of byte rings shared with the application

A *ring* is a circular buffer with a producer index and a consumer index. The producer writes at its index and
advances it; the consumer reads at its index and advances it; the bytes between the two are the ring's contents. Each
socket has one ring for sending (*TX ring*) and one for receiving (*RX ring*), in memory that both the application and
the kernel can access. `send` copies bytes into the TX ring and `recv` copies bytes out of the RX ring. Neither enters
the kernel unless it must wake the other side. This follows the project rule that hot paths pass through shared rings.

- **Size.** A ring's size is fixed when the socket is created, from the POSIX options `SO_SNDBUF` and `SO_RCVBUF`. The
  default is 1 MiB, the data a 300 Mbit/s flow sends in 27 ms, the longest median round trip recorded under load.
  Memory is the only bound on the size an application may request.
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
- **Ring calls.** For applications that produce large data, such as a video encoder, four calls give direct access to
  the ring: `ss_sock_tx_reserve` and `ss_sock_tx_commit`, `ss_sock_rx_peek` and `ss_sock_rx_consume`. An encoder can
  write its output straight into the TX ring and save a copy. The POSIX calls are these four plus a copy, so there is
  one implementation.
- **Datagrams.** A UDP socket's ring holds records, each prefixed by its length.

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

This stack does the same.

- The first event after the link has been idle is served at once.
- Work that arrives while a transfer is in flight is served by the next transfer, which starts when the controller
  reports the current one done. A busy link therefore batches by itself: the longer a transfer, the more work it
  collects for the next.
- **The hold,** a setting per device like Linux's `gro_flush_timeout`. When a pass carried
  fewer than `batch_min` frames and began less than `hold` after the previous pass, the task sleeps until `hold` after
  the start of that pass before the next transfer. `batch_min` is the fixed cost of a pass divided by the cost of one
  frame, about 4 with the estimates of section 7. A `hold` of 200 µs bounds the task to 5,000 passes a second. The hold
  trades latency for CPU time. Section 7 shows that it decides core 0's load when frames arrive one or two per pass;
  stage 1 measures how many arrive per pass, and the hold is used on a device only when that measurement makes core 0
  the limit. A socket marked for low delay ends the hold when it sends.

### 3.4 Receiving

1. The chip raises its card interrupt. The handler notifies the task, which reads the chip's receive status by CMD52
   and issues one CMD53 into a receive buffer. The driver cleans the DMA span before the read and invalidates it on
   completion. Keeping dirty cache lines out of the DMA interval matters because the host writes the Ethernet
   source and destination into the receive buffer when reconstructing headers for lwIP.
2. The driver parses the frame records in place. The chip sometimes delivers an *A-MSDU*, several Ethernet payloads
   packed into one 802.11 frame. The driver validates each part as it does today and passes it on starting at its IP
   header, so no Ethernet header has to be rebuilt.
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
   lost, the access point resends frames the board already has; the store drops a copy of a frame it holds or has
   delivered, as the standard requires, where the vendor's driver delivers it again (network/reorder.h).

   The store costs one sequence comparison per frame while frames arrive in order, and its memory is allocated only
   at the first gap. It is sized for the worst case, because the rate of resent frames depends on the link. On a bench
   link with no failed transmissions, 2 of 76,149 frames arrived out of order. A robot at the edge of coverage, moving,
   or sharing the channel resends far more, and then every gap waits up to `reorder_hold`.
4. A TCP or UDP packet for an open socket goes directly to the stack's own transport layer through a hash lookup on
   its addresses and ports. Everything else goes to lwIP's `ip4_input`.
5. TCP verifies the checksum and copies the payload into the RX ring at the position its sequence number gives. Data
   that arrives out of order is written at its place, so TCP needs no list of held segments.
6. At the end of the pass the task sends one acknowledgement per connection and wakes each reader that sleeps. Linux
   reaches the same count by a different route. It acknowledges once more than one full-size segment has arrived
   (`linux:net/ipv4/tcp_input.c:6221-6226`), but its *GRO* layer first merges the consecutive segments of one batch
   into a single large segment, so a batch earns one acknowledgement. When data arrives out of order, Linux also
   compresses up to 44 duplicate acknowledgements into one, sent within 1 ms (`tcp_input.c:6254-6290`,
   `linux:net/ipv4/tcp_ipv4.c:3520-3522`).

### 3.5 Sending

1. The task lets at most `Q` frames from the host into the chip. While fewer are there, it chooses the next frame:
   by socket priority first (`SO_PRIORITY`, which defaults from the creating thread's priority), then by *deficit
   round robin* within a priority. In deficit round robin each flow receives a fixed allowance of bytes per round and
   sends while its allowance lasts, so flows share the link fairly whatever their frame sizes. A flow that had nothing
   to send in the previous round is served first. That one rule puts a ping reply, a DNS query, a TCP acknowledgement
   and a 40-byte control message ahead of bulk data, without the stack testing which protocol a frame carries.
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
5. The task learns that buffers have freed from the count it reads on every pass. If the chip's transmit
   confirmations work at full rate (section 9), the last frame of each transfer can request one, and the confirmation
   arrives as a received record. Otherwise a one-shot timer at the measured drain rate rereads the count.

Linux bounds the same queue in two places. *Byte queue limits* bound the bytes in a device's queue. *TCP small
queues* (`linux:net/ipv4/tcp_output.c:2923-2966`) bound each socket's bytes below TCP to what its pacing rate sends in
about a millisecond, at most 4 MiB (`tcp_ipv4.c:3500`). When a device reports a frame done, the socket is put on a
per-core work list and sends more from there (`tcp_output.c:1327-1500`), so a throttled sender's output is clocked by
the device. Here the pull order and `Q` do both jobs: no socket's data leaves its ring until the task chooses it.

Data that cannot be sent yet stays in the socket's TX ring. Because the host holds no queue of finished frames, a
newly chosen frame waits at most for `Q` frames already in the chip.

| Copies per frame | Today | With POSIX calls | With ring calls |
| --- | --- | --- | --- |
| Sending | 6 | 2 (into the ring; into the DMA buffer) | 1 |
| Receiving | 4 | 2 (into the ring; out of the ring) | 1 |

These counts match Linux with the vendor's driver, which copies each frame once into its transfer buffer
(`vendor:aicwf_sdio.c:1141-1171`).

### 3.6 Devices, power and what is removed

- **Device interface.** A network device provides five operations: `tx_room`, `tx_reserve`, `tx_commit`, `tx_flush`,
  and an upcall `rx(frame, bytes)` ended by `rx_end`. A frame passed to `rx` is valid only during the call. A USB
  network adapter and an Ethernet controller fit the same interface.
- **Capacity.** Every device shares the one network task. At 5 to 7 µs per frame that task can carry 140,000 to 200,000
  frames a second on core 0; gigabit Ethernet alone would use 40 to 57% of the core. The TCP keeps its state per
  socket, with nothing global, so a later device can have its own task without a change to the interface.
- **Idle.** The stack's own code sets no periodic timer. lwIP's periodic timers (`lwip:core/timeouts.c:81-113`) are
  replaced, through its `LWIP_TIMERS_CUSTOM` option, by one-shot deadlines for the protocols in use. lwIP allocates
  from the OS heap through `MEM_CUSTOM_ALLOCATOR`, so the stack has no fixed memory pools.
- **Bus sleep.** After 30 ms with no traffic, the driver lets the chip's bus interface sleep, as the vendor does. Waking
  it takes a handshake of up to 50 register reads 200 µs apart, up to 10 ms ([radio data](../radio-data.md)), done as
  one-shot timer steps. An application that states low latency in its Wi-Fi setting (`ss_wifi`) keeps the interface
  awake.
- **Removed:**
  - FreeRTOS+TCP's IP task, its event queue and its buffer pool;
  - the polled bus driver, its per-access checks and the radio owner's passes;
  - the driver's *urgent lane*, a separate queue for small frames;
  - the queue of finished frames and its 2 s deadline;
  - the fixed cap of 16 frames in the chip, which `Q` replaces;
  - the vendor-style back-off sleeps when the chip is full.
- **Kept:** aggregation of up to 64 frames per transfer, the reserve of two chip buffers that the firmware needs, A-MSDU
  validation, the firmware loader and the power sequencing.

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

A new TCP is the main risk of this design. It is tested on the development host before any board run: scripted
exchanges of segments, replays of recorded board traffic with its reordering, gaps and loss, and transfers to a Linux
peer through the QEMU boot of the OS image. FreeRTOS+TCP is not kept, because it has no congestion control and its
central task is the structure this design removes.

## 5. Protocol work runs in the network task

The Linux source settles where its protocol work runs.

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
| Core 0 per frame | 4.2 µs plus a share of the pass | The same for a busy sender, whose output is driven by acknowledgements; about 2.1 µs for a sender that sends as it produces |
| Application core per frame | 0.4 µs to copy; none with ring calls | The same for a busy sender; about 2.2 µs, plus about 0.3 µs to enter the kernel, for a sender that sends as it produces |
| What a calling thread waits for | `send` copies and returns. It never takes a lock | `send` runs TCP output for every segment the window allows. It shares a socket lock with core 0 and can wait for core 0's processing of that socket |
| A second device | One task carries all protocol work | Sending spreads over the application cores |
| Simplicity | One context, no locks, deterministic tests | Socket ownership, a backlog for packets that arrive while the socket is locked, a kernel send path, and timers as a third context |

The work the Linux arrangement would move is small. For a camera stream of 2,055 frames a second it is 0.3% of a
core, and for a sender that keeps the link busy it is none, because acknowledgements drive its output either way. The
costs that load core 0 (cache maintenance, bus transfers and wakes) belong to the bus owner in both arrangements. The
network task already serves flows in socket-priority order, so a low-priority flow delays a higher one by at most one
frame's work, about 4 µs.

The choice can be revisited. Because the TCP keeps its state per socket, the calling thread can later run the same
output function after taking ownership of the socket. Three results would justify that:

- a second device pushing core 0 past the spare time that stage 1 measures;
- a requirement that protocol time be charged to the thread that sends;
- stage 4 showing core 0's load in the send latency of a control flow.

## 6. Latency the host controls, and latency it does not

The *host's share* of a frame's latency is the time from the frame being ready to the end of the CMD53 that carries
it.

- On an awake, idle link it is about 30 µs: a 5.9 µs wake, about 3 µs of protocol work, and two bus commands.
- On a link whose bus interface is asleep it is up to `bus_wake`, at most 10 ms, unless the application keeps the
  interface awake.
- Under load it is at most one transfer on the bus (1 ms for 64 frames), plus `hold` where the hold is used.

After the CMD53 the frame waits behind at most `Q` frames in the chip, plus the chip's gaps between buffer releases,
plus the air and the access point's own queue. The host cannot shorten those. The ping round trip under upload has a
99th percentile near 125 ms in every recorded run, and those parts dominate it. The event timeline in the radio record
separates the host's share from the rest, so each stage measures the host's share directly.

Marking a socket's traffic with `IP_TOS` or `SO_PRIORITY` also sets the frame's 802.11 *access category*, one of four
priority classes (voice, video, best effort, background) that the chip and the access point serve in order of
priority. Today every frame is sent as best effort (`drivers/net/aic8800_data.c:93`). Stage 0 measures whether the
firmware queues the categories separately.

## 7. Expected cost

The model charges each frame a fixed cost and each pass a fixed cost:

    core 0 share = frame rate × (c_f + c_pass / n)

where `c_f` is the CPU time per frame, `c_pass` the CPU time per pass, and `n` the frames per pass.

**Measured inputs:** the wakes of section 1; cache maintenance at 4.8 ns per 32-bit word, 1.9 µs per frame record (a
soft figure, which includes timestamp reads); one A55 copies at 5.5 GB/s ([DRAM bandwidth](dram-bandwidth.md)).
**Estimated inputs:** protocol work 1.5 µs per segment; checksum and copy 0.6 µs; building or parsing a record 0.2 µs;
interrupt entry and handler 1 µs; a CMD52 waited for in place 1.5 µs; setting up a CMD53 3 µs.

From these, `c_f` is 4.2 µs. A receive pass costs `c_pass` = 16 µs: two interrupts, two wakes, two CMD52 and one CMD53
setup. A transmit pass costs 11 µs, or 16 µs when a sender's notification woke the task.

| Traffic | Frames per pass | Core 0 | Application core |
| --- | --- | --- | --- |
| Busy, 25,000 frames/s, arriving evenly | 1.2 without the hold; 5 with it | 44% without the hold; 19% with it | 1% (copy) |
| Busy, 25,000 frames/s, 16 frames per receive transfer | 16 | 13% | 1% |
| Busy at today's 7,000 frames/s | 1.4 | 11% (55 to 93% today) | 0.3% |
| One 1,472-byte datagram every 50 µs | 1.3 without the hold; 4 with it | 40% without the hold; 16% with it | 0.8% to copy, 0.25% for 5,000 notifications/s |
| Camera stream: 30 images/s of 100,000 bytes | about 8 | 1.2% | 0.08%; none with ring calls |

The return direction of a TCP flow (its acknowledgements) adds an estimated 2 to 5%. Wakes per frame on core 0 are 2
divided by the frames per pass.

Throughput is set by the chip's own ceilings, `R_tx` and `R_rx` (section 9). The host's bound is 140,000 frames a
second or more and the bus's about 60,000, so the model predicts no throughput until stage 0 reports.

## 8. Stages

Each stage lands separately and is confirmed by a board measurement.

| Stage | Change | Measurement that confirms it |
| --- | --- | --- |
| 0 (done) | Driver-level chip test, with no IP stack: prebuilt frames sent as fast as the chip accepts them, a received flood counted and discarded, transmit confirmations requested, and a second access category | The parameters of section 9. If the ceilings are near today's rates, stages 1 and 2 reduce core 0 load and latency only, and stage 3 is justified by TCP quality and the application interface |
| 1 | SDIO host driven by interrupts; CMD52 waited for in place; the handler only notifies; read before write; receive status after every transfer | Two interrupts and two wakes per receive pass; every read starts within `hold` plus one transfer of its card interrupt; measured `c_pass` |
| 2 | Still on FreeRTOS+TCP: frames queued by pointer (six transmit copies become four); socket requests batched; the next transfer started at the end of the current one; `Q` in place of the 16-frame cap and the back-off | Wakes per frame fall from about 1.4 to 2 divided by the frames per pass; core 0 time per frame against section 7; the host's share of latency from the timeline |
| 3 | Host test harness for the new TCP and UDP; then the device interface, lwIP below the transport, kernel ring sockets and per-TID reordering; FreeRTOS+TCP removed | Throughput at least 90% of stage 0's ceilings in each direction; core 0 per frame within twice the model at the measured frames per pass; the camera stream's 99th-percentile latency with a forced loss of the last segment; almost no duplicate acknowledgements per frame resent on the air |
| 4 (in part: TCP servers, [sunstone_tcp.h](../../include/sunstone_tcp.h)) | Application sockets over shared rings, with the POSIX and ring calls; the mimus application ported | Copies per frame on the application core from the CPU's performance counters; the worst wake latency on cores 1 to 7 at full network load within 1 µs of an idle network |
| 5 | A second device, a USB network adapter | The adapter's line rate with no change above the device interface; core 0 load against section 3.6 |

## 9. What stage 0 measured

The chip's properties are named parameters of the design. A driver-level test with no IP stack measured most of them
on a bench link: 802.11ac at 80 MHz, MCS 9 throughout ([radio data](../radio-data.md)). A link at longer range or
with interference has lower rates and more resent frames, so the values below are the chip's ceilings, not the
operating conditions the design must handle.

| Parameter | Meaning | Measured | What it decides |
| --- | --- | --- | --- |
| `R_tx` | Frames per second the chip sends | 27,900 (335 Mbit/s) with no cap; 21,900 at a cap of 64; 16,900 at 16 | The send ceiling, about four times today's best upload, so the host is the limit |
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

## 10. Decisions for the owner

The owner chose the stack's own TCP and UDP sockets over lwIP's IP layer in place of FreeRTOS+TCP on 2026-12-09.
One decision remains open:

1. Protocol work in the network task on core 0, with the three conditions of section 5 for moving the send path to
   the calling thread.
