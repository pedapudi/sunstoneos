# A network stack built around batches, shared rings and one bus owner

The OS image runs this network stack over interrupt-driven Secure Digital Input
Output (SDIO) with the AIC8800D80 Wi-Fi chip by default. Applications can
instead select a Universal Serial Bus (USB) Communications Device Class
Ethernet Control Model (CDC ECM) adapter by defining
`const unsigned ss_usb_ethernet = 1;` ([TCP API](../../include/sunstone_tcp.h),
[USB network owner](../../apps/os/usb-net.c)). On Wi-Fi, the radio owner runs
the network loop in the [elastic A55 pool](service-placement.md) while the
radio interrupt stays on CPU0. Applications use SunstoneOS Transmission Control
Protocol (TCP) and User Datagram Protocol (UDP) calls backed by shared memory
rings. Host checks cover the protocol code, USB Ethernet recovery, and
interoperation with a Linux guest. Board results cover Dynamic Host
Configuration Protocol (DHCP), TCP transfers, Secure Shell (SSH), and a forced
Wi-Fi disconnect followed by a new HTTP connection. Mixed-load latency,
physical USB Ethernet, and broader recovery qualification remain open
([network task](../network-task.md), [TCP checks](../network-tcp.md)).

The stack serves robotics workloads that stream camera images and lidar scans
while exchanging small control messages. Bulk transfers must preserve timing
headroom for application deadlines, including while accelerator inference runs
on other cores.

Paths beginning with `vendor:` refer to the radio vendor's Linux driver under
`~/.cache/sunstoneos/sources/radio/kernel/drivers/net/wireless/aic8800/aic8800_fdrv/`.
Paths with `lwip:` refer to the pinned lwIP source in `sources.lock.json`.
Paths with `linux:` refer to Linux commit `e844957` in the development cache.

## 1. The hardware sets the costs that matter

The onboard Wi-Fi chip is an AIC8800D80. It is a full-MAC (Media Access
Control) device whose internal firmware runs the 802.11 protocol (association,
encryption, and air retransmissions), so the host exchanges standard Ethernet
frames wrapped in a short header. The chip connects over SDIO, where the host
issues two command types.

- **CMD52** reads or writes a single byte-wide register in the chip to inspect
  receive status and free buffer counts.
- **CMD53** moves a block of data between DRAM and the chip using Direct Memory
  Access (DMA), allowing the host controller to copy bytes while the CPU runs
  other work and raise an interrupt upon completion.

DMA on the A733 is non-coherent, meaning peripheral controllers access DRAM
without snooping CPU caches. Before a peripheral reads a buffer, the CPU must
clean modified cache lines back to DRAM. Before the CPU reads a buffer written
by a peripheral, it must invalidate those lines to discard stale cached copies.
No device on this SoC is marked cache-coherent in `sun60iw2p1.dtsi`.

| Quantity | Value | Source |
| --- | --- | --- |
| Bus | 200 MHz, 4 data lines, half-duplex (about 100 MB/s, 15 µs per 1,536-byte frame record) | [radio data](../radio-data.md) |
| Largest transmit transfer | 64 frame records, 98,304 bytes, about 1 ms of bus time | `vendor:aicwf_txrxif.h:27` |
| Largest receive transfer | 112 blocks of 512 bytes, 57,344 bytes | `include/aic8800_sdio_transport.h:8` |
| Chip buffers | 127 buffers shared between queued transmit frames and unread receive frames, with no interrupt when one frees | [radio service stages](radio-service-stages.md) |
| Checksum offload | None, so the host computes every TCP and UDP checksum | `vendor:rwnx_rx.c:1088` is monitor mode only |
| Waking a task from an interrupt | 3.97 µs on the same core, 5.91 µs across cores | [service placement](service-placement.md) |
| Measured bench link air rate | 433 Mbit/s (802.11ac, 80 MHz channel, 1 spatial stream, MCS 9) | [radio service stages](radio-service-stages.md) |

Three architectural constraints follow from these numbers.

1. **Per-frame CPU work must stay at a few microseconds with no per-frame task
   switch.** At 433 Mbit/s air rate, TCP moves roughly 20,000 to 25,000
   full-size frames per second. A 12 µs sleep and wake per frame would consume
   30% of a CPU core by itself.
2. **The bus is serial.** Only one SDIO transfer can run at a time, so a single
   execution context owns the bus instead of splitting bus operations across
   threads that would contend on a lock.
3. **Frame prioritization happens before frames enter the chip.** Once a frame
   occupies one of the chip's 127 buffers, it waits behind earlier queued
   frames. Tail latency under load therefore depends on how many host frames
   are admitted into the chip at once and which flow transmits next.

The firmware frees buffers in bursts, with measured pauses of 12 to 49 ms
between some releases. Section 9 details the bench measurements and rates.

<a id="2-the-freertostcp-stack-spent-its-time-on-structure"></a>

## 2. Shared buffers and one owner bound the host work

The OS image links the native network task with lwIP's Internet Protocol
version 4 (IPv4) layer. The owner parses received records directly from the
SDIO buffer, copies payloads straight into socket rings, and constructs
outbound Ethernet frames directly in the transmit DMA buffer. Applications
exchange bytes and wake notifications with that owner through the shared rings,
avoiding a separate IP thread and per-frame messages across a FreeRTOS queue
([network task](../network-task.md)).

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

- **Network owner.** The radio owner (or the USB host task when
  `ss_usb_ethernet = 1`) serializes device I/O, IPv4, and socket state. It runs
  a network pass whenever frames arrive, an application publishes ring data, a
  deadline expires, or transmit space reopens. Between passes it sleeps on
  interrupts, task notifications, and absolute deadlines.
- **Interrupt handler.** On Wi-Fi, the interrupt handler masks interrupt ID
  (INTID) 194 and notifies the owner without reading controller registers. The
  owner reads and acknowledges controller status before rearming the interrupt.
  Data transfers rely on SMHC1 DMA completion and error reporting
  ([SDIO interrupt handling](network-owner-events.md)).
- **Supplicant.** Wi-Fi authentication runs in a separate lower-priority task
  whose control frames pass through the radio owner's transport.
- **Placement.** The default elastic pool uses A55 cores 1 to 5 except declared
  real-time cores and, while reserved for the Neural Processing Unit (NPU),
  core 1. A comparison with the pool disabled pinned both the owner and
  INTID 194 to core 5 and recorded 39.8% owner CPU usage during a 241.4 Mbit/s
  download with zero radio-owner time or INTID 194 deliveries on CPU0
  ([service placement evidence](../evidence/service-placement.jsonl)).

### 3.2 A socket is a pair of byte rings shared with the application

A ring is a circular buffer tracked by a producer index and a consumer index.
The producer writes at its index and advances it, and the consumer reads at its
index and advances it. Every socket owns one transmit ring (TX ring) and one
receive ring (RX ring) in memory accessible to both the application and the
network owner. Copying calls move bytes into the TX ring or out of the RX ring
without entering the kernel unless the other side is asleep.

- **Buffer size.** The application supplies `buffer_bytes` when opening a
  socket or listener, and the owner allocates rings of that size in each
  direction.
- **Window scaling.** Standard TCP carries a 16-bit receive window field, which
  caps inflight data at 64 KiB (26 Mbit/s at 20 ms round-trip time). The stack
  negotiates the RFC 7323 window scale option on every connection using the
  shift needed to cover the RX ring.
- **Ring protocol.** The kernel validates every index read from shared memory
  because application code can contain bugs.
  1. Each side owns one index per ring and publishes it on its own 64-byte
     cache line in the shared page. The kernel keeps private copies of its own
     indices and never reads them back from shared memory.
  2. The kernel reads the application's indices once per pass. An index that
     moves backwards or exceeds ring bounds puts the socket into an error
     state.
  3. Before sleeping, a side sets its wait flag, executes a full memory
     barrier, and rechecks the ring. When publishing, a side writes its index,
     executes a full memory barrier, and checks the peer's wait flag. Ordering
     each write before the following read guarantees no wake is lost, and a
     notification is sent only when the peer's flag is set.
  4. Stream and datagram copies split into at most two segments where the ring
     wraps.
- **Ring and application calls.** Internal stack code accesses zero-copy ring
  primitives (`ss_sock_tx_reserve`, `ss_sock_tx_commit`, `ss_sock_rx_peek`,
  `ss_sock_rx_consume`). Applications use the copying APIs in
  [include/sunstone_tcp.h](../../include/sunstone_tcp.h) and
  [include/sunstone_udp.h](../../include/sunstone_udp.h).
- **Datagrams.** A UDP ring stores records prefixed by an 8-byte little-endian
  header (length, port, IPv4 address). When a send finds insufficient room, the
  application publishes the required record size with its wait flags and
  rechecks space. The network task wakes a transmit waiter once the entire
  record fits or the socket fails, while a receive wait can stay armed
  concurrently.

If an application overwrites bytes in the TX ring that TCP has transmitted
without receiving an acknowledgement, any retransmission sends the updated
bytes with a fresh checksum computed during copy, so every wire frame stays
valid.

### 3.3 The task works in batches

Each bus transfer carries a fixed overhead (interrupt, task wake, register
reads, DMA setup) amortized across all frames in the batch. Linux uses two
mechanisms for the same effect.

- **Receiving.** Linux New API (NAPI) disables device interrupts on the first
  arrival, polls up to 64 frames, and reenables interrupts once empty, with an
  optional per-device `gro_flush_timeout` delay (`linux:net/core/dev.c:7052`).
- **Sending.** Linux autocorking (`linux:net/ipv4/tcp.c:734-770`) coalesces
  small writes while earlier socket data stays in the device queue and flushes
  them upon completion without adding a timer.

The AIC8800 path naturally batches work that arrives while a transfer is in
flight, draining completed receives before running the network pass and
flushing packed outbound frames when space allows. Section 7 models an optional
extra hold for short batches, though the shipping path uses no configurable
batch hold.

### 3.4 Receiving

1. The Wi-Fi chip raises its card interrupt. The handler notifies the owner,
   which reads receive status by CMD52 and issues one CMD53 DMA transfer into
   a receive buffer. The driver cleans the DMA span beforehand and invalidates
   it on completion so dirty cache lines written during prior Ethernet header
   reconstruction never overwrite incoming DMA data.
2. The driver parses frame records in place. When the chip delivers an
   Aggregated MAC Service Data Unit (A-MSDU) packing multiple Ethernet payloads
   into one 802.11 frame, the driver validates each subframe and passes it as
   an Ethernet frame while receive reordering keeps the A-MSDU's subframes
   together.
3. **Reordering.** 802.11 transmits Aggregated MAC Protocol Data Units
   (A-MPDUs) of up to 64 frames acknowledged together by a block
   acknowledgement. A frame lost on the air is retransmitted after later frames
   in the burst have arrived. Each quality-of-service class uses its own
   sequence space identified by a Traffic Identifier (TID). Because AIC8800
   firmware does not reorder received frames ([radio data](../radio-data.md)),
   the host driver maintains a 64-frame window per TID with a 50 ms hold
   timeout (`reorder_hold`), matching `vendor:aicwf_txrxif.h:193-194`. Frames
   arriving beyond a gap copy into the TID store so the DMA receive buffer is
   reused immediately. Without reordering, air retransmissions trigger
   spurious duplicate TCP ACKs and out-of-order UDP datagrams. The store drops
   duplicates of held frames and passes late frames behind the current window
   directly to TCP
   ([reordering rules](../network-task.md#receive-reordering-per-tid)).

   In-order frames cost one sequence comparison, and memory for a TID store is
   allocated only on the first gap. On a clean bench link only 2 of 76,149
   frames arrived out of order, whereas a moving robot or noisy channel sees
   more retransmissions. A gap stays open until the missing sequence arrives or
   `reorder_hold` expires.
4. Unfragmented unicast IPv4 TCP and UDP packets addressed to the local
   interface take the direct transport path. Address Resolution Protocol (ARP),
   Internet Control Message Protocol (ICMP), broadcasts, and IPv4 fragments go
   to lwIP, which hands reassembled TCP and UDP payloads back to the
   transports.
5. TCP verifies the checksum and writes the payload directly into the RX ring
   at the offset determined by its sequence number. Out-of-order data writes
   directly into its destination slot without allocating a separate segment
   list.
6. At the end of the pass, TCP emits at most one acknowledgement per connection
   and wakes sleeping readers. Linux achieves a similar reduction by merging
   consecutive segments through Generic Receive Offload (GRO) before
   acknowledging (`linux:net/ipv4/tcp_input.c:6221-6226`) and compressing up to
   44 duplicate ACKs within 1 ms (`tcp_input.c:6254-6290`,
   `linux:net/ipv4/tcp_ipv4.c:3520-3522`).

### 3.5 Sending

1. The network task serves flows by strict priority first, with internal lwIP
   control frames and TCP resets at the highest priority. Within a priority
   level, deficit round robin allocates a per-round byte budget and prioritizes
   newly active flows ahead of continuously busy flows. Public application
   sockets currently share one default priority.
2. Control frames produced by lwIP (ARP, ICMP, DHCP, DNS, and mDNS) wait in a
   bounded control ring served as one high-priority flow. Drops on overflow are
   counted.
3. TCP cuts each segment from the TX ring only when selected to transmit,
   bounded by the peer's advertised receive window and the congestion window.
   The task writes the frame directly into the transmit DMA buffer, computing
   the TCP checksum while copying from the ring, using routes and neighbor
   addresses from lwIP (`ip4_route`, `etharp_find_addr`).
4. On Wi-Fi, the owner reads free chip buffers by CMD52, transfers packed
   frames by CMD53, and immediately checks receive status again because the
   controller can miss a card interrupt asserted during a write
   ([radio data](../radio-data.md)). When both directions have work, receives
   drain first because unread frames consume buffers that transmission needs.
5. Ordinary Wi-Fi traffic enforces a 64-buffer cap and leaves 2 chip buffers
   reserved for firmware. Under credit pressure, the owner arms a deadline to
   recheck free buffers. Production data frames omit transmit confirmations
   because board confirmation tests increased air retries and lowered the
   modulation rate ([radio data](../radio-data.md)).

The transport retains packed records in its current request while waiting for
firmware credits. Newly active flows move ahead at the next scheduling choice,
though socket priority cannot bound SDIO, firmware, or access-point queueing
delay. With the copying application API, normal unfragmented payloads undergo
two copies (application to ring, ring to device buffer), while receive
reordering or lwIP reassembly can add extra copies.

### 3.6 Devices, power and what is removed

- **Device interface.** A device driver implements `tx_room`, `tx_reserve`,
  `tx_commit`, and `tx_flush`, and delivers received Ethernet frames via
  `net_rx` and `net_rx_end` (valid for the duration of `net_rx`). The OS image
  integrates two devices behind this interface. The AIC8800D80 Wi-Fi radio is
  the default, and USB CDC ECM Ethernet (`apps/os/usb-net.c`) is selectable per
  application with `const unsigned ss_usb_ethernet = 1;`. Because lwIP uses
  global state (`LWIP_SINGLE_NETIF`), one OS image runs one active network
  owner.
- **Idle behavior.** One-shot deadlines replace lwIP's periodic timer via
  `LWIP_TIMERS_CUSTOM`, and lwIP allocates from the network allocator through
  `MEM_CUSTOM_ALLOCATOR` and `MEMP_MEM_MALLOC`.
- **Bus sleep.** After 30 ms of eligible inactivity on Wi-Fi, the SDIO
  transport allows the bus interface to sleep and wakes it with a bounded
  register handshake. Public socket and Wi-Fi settings expose no
  per-application sleep override
  ([AIC8800 transport](../../drivers/net/aic8800_sdio_transport.c)).

## 4. The stack keeps lwIP's IP layer and has its own TCP

lwIP provides a compact BSD-licensed IPv4 implementation covering ARP, ICMP,
fragment reassembly, DHCP, DNS, and mDNS. SunstoneOS disables lwIP's TCP
(`LWIP_TCP 0`) and supplies its own ~4,000-line TCP and UDP implementation for
five structural reasons found in lwIP's source.

- Receive window size and window scale are compile-time constants shared across
  all connections (`lwip:core/tcp.c:1156,1896`), preventing a socket's window
  from matching its ring size.
- lwIP acknowledges every second segment and triggers output after each
  received segment (`lwip:include/lwip/priv/tcp_priv.h:445`,
  `lwip:core/tcp_in.c:553`), preventing per-batch acknowledgements and
  owner-controlled flow scheduling.
- lwIP drives TCP timers on 250 ms and 500 ms ticks without a retransmission
  timeout floor (`lwip:core/tcp_in.c:1374-1387`). Shortening that tick would
  let timeouts fire inside the Wi-Fi chip's 12 to 49 ms buffer-release pauses.
- lwIP sends Selective Acknowledgement (SACK) blocks as a receiver while
  ignoring peer SACK blocks as a sender, limiting upload loss recovery to one
  segment per round trip.
- lwIP buffers out-of-order segments on a linked list of packet buffers.

Indexing TX and RX rings directly by TCP sequence number solves all five
issues without maintaining deep patches against lwIP.

- The advertised receive window equals the free space in the socket's RX ring.
- Acknowledgements and outbound scheduling run once per network pass.
- Timers use one-shot deadlines with an RFC 6298 retransmission timeout floored
  at 200 ms like Linux (`linux:include/net/tcp.h:162`), well above the chip's
  measured release pauses.
- Loss recovery implements SACK (RFC 6675) and Recent Acknowledgement with Tail
  Loss Probe (RACK-TLP, RFC 8985), detecting loss of the final segment in a
  burst without waiting for a full timeout.
- Out-of-order payloads copy straight to their destination offsets in the RX
  ring.

Host checks run scripted protocol tests, radio-timing simulations, and
interoperation between host-compiled TCP and Linux in QEMU. Board qualification
covers the workloads detailed in
[network-task.md](../network-task.md#on-the-board).

## 5. Protocol work runs in the network task

Linux distributes TCP work across multiple execution contexts.

- **Sending.** `send()` executes TCP inside the calling thread via
  `tcp_sendmsg_locked` and `tcp_push` (`linux:net/ipv4/tcp.c:1122,1417-1430`,
  `tcp_output.c:3301`).
- **Acknowledgements.** Received segments run in deferred interrupt context
  (softirq), where `tcp_data_snd_check` transmits newly permitted data
  (`linux:net/ipv4/tcp_input.c:6206-6210`) outside any application thread's
  priority.
- **Device completions.** TCP small queues flush throttled sockets from softirq
  (`tcp_output.c:1327-1500`).
- **Socket locking.** Softirq contends for the socket lock and parks packets on
  a backlog queue when the application thread holds the lock
  (`linux:net/ipv4/tcp_ipv4.c:2257-2263`, `tcp_output.c` `tcp_release_cb`).
- **Bus thread.** Even in Linux, the caller never drives SDIO directly because
  the vendor driver queues frames to its dedicated bus thread
  (`vendor:aicwf_sdio.c:1027,1049`).

| Property | Protocol work in the network task (chosen) | Send path in the calling thread, as in Linux |
| --- | --- | --- |
| Owner core per frame | 4.2 µs plus a share of the pass | Same for a busy ACK-driven sender, or about 2.1 µs for an application-paced sender |
| Application core per frame | 0.4 µs to copy, or zero with direct ring calls | Same for a busy sender, or about 2.2 µs plus 0.3 µs kernel entry for an application-paced sender |
| Calling thread blocking | `send` copies into the ring and returns with no lock | `send` runs TCP output under a socket lock shared with receive processing |
| Scaling across devices | One owner task handles all protocol work on its device | Sending spreads across application cores |
| Implementation complexity | Single context, lock-free protocol state, deterministic tests | Socket locking, backlog queues, split send paths, and concurrent timers |

These CPU figures are estimates for the owner core. Moving protocol execution
to another task is warranted only if mixed-workload traces prove owner CPU
contention is the bottleneck after measuring runnable delay, SDIO or credit
waits, and end-to-end application latency together.

## 6. Latency the host controls, and latency it does not

End-to-end send latency splits into two intervals. The host-controlled interval
runs from application ring publication to the end of the SDIO write, covering
task wake, protocol work, bus wake on idle links, and waits behind active
transfers or firmware credits. The external interval runs from the SDIO write
to arrival at the peer, covering chip firmware queues, access-point queues, and
wireless retries. Chip-level measurements recorded 12 to 49 ms buffer-release
pauses and showed that higher 802.11 access categories barely bypass queued
best-effort frames inside the chip. Application sockets currently default to
best-effort priority ([radio data](../radio-data.md)).

## 7. Expected cost

The cost model charges a fixed per-frame CPU cost and a per-pass cost divided
by the batch size.

    owner core share = frame rate × (c_f + c_pass / n)

Here `c_f` is CPU time per frame, `c_pass` is CPU time per pass, and `n` is the
average number of frames per pass.

- **Measured inputs.** Interrupt wakes from section 1, cache maintenance at
  4.8 ns per 32-bit word (1.9 µs per frame record, including timestamp reads),
  and single-A55 copy throughput of 5.5 GB/s
  ([DRAM bandwidth](dram-bandwidth.md)).
- **Estimated inputs.** Protocol processing 1.5 µs per segment, checksum-copy
  0.6 µs, record build or parse 0.2 µs, interrupt entry and handler 1 µs,
  in-place CMD52 wait 1.5 µs, and CMD53 DMA setup 3 µs.

Summing those terms gives `c_f` = 4.2 µs. A receive pass costs `c_pass` = 16 µs
(two interrupts, two wakes, two CMD52 reads, one CMD53 setup), and a transmit
pass costs 11 µs (16 µs when woken by a sender notification).

| Traffic | Frames per pass | Owner core | Application core |
| --- | --- | --- | --- |
| Busy, 25,000 frames/s, arriving evenly | 1.2 without hold, 5 with hold | 44% without hold, 19% with hold | 1% (copy) |
| Busy, 25,000 frames/s, 16 frames per receive transfer | 16 | 13% | 1% |
| Busy at 7,000 frames/s | 1.4 | 11% | 0.3% |
| One 1,472-byte datagram every 50 µs | 1.3 without hold, 4 with hold | 40% without hold, 16% with hold | 0.8% copy, 0.25% for 5,000 notifications/s |
| Camera stream (30 images/s of 100,000 bytes) | about 8 | 1.2% | 0.08% copy, or zero with ring calls |

The TCP acknowledgement return path adds an estimated 2% to 5% of one core. The
model implies a host ceiling above 140,000 frames/s and an SDIO bus ceiling
near 60,000 frames/s, whereas the chip measurements in section 9 set a lower
air ceiling. This model estimates host overhead and does not qualify end-to-end
throughput or latency.

## 8. Stages

| Stage | Implemented scope | Qualification still open |
| --- | --- | --- |
| 0 | Chip-level throughput, buffer releases, and access-category measurements | Representative links with wireless interference |
| 1 | SDIO interrupts, DMA, and event-driven waits | Wake and FIFO service margin under concurrent load |
| 2 | Aggregation and firmware-credit admission in the native transport | Tail latency under sustained mixed traffic |
| 3 | Native TCP and UDP over lwIP IPv4, shared socket rings, and per-TID reordering | Throughput against chip ceiling, owner CPU against model, and control latency during bulk transfer and loss |
| 4 | Public TCP, UDP, DNS, and mDNS calls | Application wake latency under network load against [latency criteria](../status/latency.md) |
| 5 | Shared device interface supporting both AIC8800 Wi-Fi (default) and USB CDC ECM Ethernet (`ss_usb_ethernet = 1`, host-tested) | Physical board verification of USB CDC ECM Ethernet DHCP, reconnect, and SSH |

## 9. What stage 0 measured

Driver-level tests without an IP stack measured the AIC8800's bench ceilings on
an 802.11ac 80 MHz channel at MCS 9 ([radio data](../radio-data.md)). Links at
longer range or with interference run slower with more retransmissions, so
these values represent upper bounds rather than worst-case operating
conditions.

| Parameter | Meaning | Measured | Design effect |
| --- | --- | --- | --- |
| `R_tx` | Frames per second the chip transmits | 27,900 (335 Mbit/s) uncapped, 21,900 at cap 64, 16,900 at cap 16 | Sets the transmit ceiling for each cap |
| `R_rx` | Frames per second the chip receives | About 30,000 (360 Mbit/s), median 8 frames per read | Sets the receive ceiling |
| `burst`, `gap` | Frames freed per release and spacing between releases | 16 to 32 frames, median 0.54 ms apart | Governs how fast buffer credits become visible |
| `Q` | Maximum host frames admitted into the chip at once | Cap 16 costs 40% send rate and cap 64 costs 22%. Transfer-to-peer p99 latency is 32 ms at 16, 22 ms at 64, and 29 ms uncapped | Balances throughput against queueing latency under load |
| `confirm` | Air-completion transmit confirmations for data frames | Every requested confirmation arrived 1.1 to 1.4 ms after transfer, before peer delivery | Shows buffer release can be event-driven, though production disables it due to air overhead |
| `ac` | Whether voice access category bypasses queued best-effort frames | Minimal separation at full rate | Socket priority still tags 802.11 access category for the access point, while host scheduling and `Q` govern local latency |
| `reorder_hold` | Delay of a resent frame behind later frames in its burst | 0.15 and 0.19 ms on the bench link | Keeps the vendor 50 ms bound until noisy links are measured |
| `bus_wake` | Duration of wake handshake after bus sleep | Unmeasured | Governs first-frame latency on an idle link |

For roughly 5 seconds after each Wi-Fi association, chip firmware transmits
single frames (about 420 per second) before establishing its block-ack
agreement. Neither SunstoneOS nor the vendor driver issues a command to bypass
this warmup, so applications see it once per association or roam.

<a id="10-decisions-for-the-owner"></a>

## 10. Qualify mixed application traffic

Use the existing LAN peer and radio timeline to measure a small control
exchange and an SSH command during bulk transfers and concurrent inference on
application cores. Record tail latency, dropped or late control messages,
throughput, and application wake latency, then repeat after link recovery.
Those measurements will show whether further tuning belongs in socket
backpressure, owner scheduling, SDIO admission, or application structure.
