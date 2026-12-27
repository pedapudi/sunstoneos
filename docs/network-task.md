# The network task

The OS image runs Internet Protocol version 4 (IPv4) networking inside the
AIC8800D80 Wi-Fi radio owner by default, or inside the Universal Serial Bus
(USB) host task when an application defines `const unsigned ss_usb_ethernet = 1;`
to select a USB Communications Device Class Ethernet Control Model (CDC ECM)
adapter ([USB network owner](../apps/os/usb-net.c)). Host checks exercise the
network task with scripted Ethernet frames, USB Ethernet recovery, and a
simulated radio. Board runs demonstrate Dynamic Host Configuration Protocol
(DHCP), Local Area Network (LAN) Transmission Control Protocol (TCP) transfers,
HTTP downloads, Secure Shell (SSH), and recovery of a fresh HTTP connection
after an induced Wi-Fi disconnect
([network stack design](designs/network-stack.md#8-stages),
[radio evidence](evidence/radio.jsonl), [SSH evidence](evidence/ssh.jsonl)).

The network task is a single execution context that owns one network device and
every socket on it. Its sources live under `network/`.

| File | Contents |
| --- | --- |
| `net.h`, `net.c`, `net_internal.h` | Network task core covering device interface, receive demultiplexing, frame assembly, output scheduling, User Datagram Protocol (UDP) sockets, and kernel-side socket rings |
| `net_lwip.c`, `lwip/lwipopts.h`, `lwip/arch/cc.h` | lwIP layer below transports covering IPv4, Address Resolution Protocol (ARP), Internet Control Message Protocol (ICMP), fragment reassembly, DHCP, Domain Name System (DNS), and Multicast DNS (mDNS) |
| `sntp.h`, `sntp.c` | Simple Network Time Protocol (SNTP) client for UTC wall-clock discipline ([wall clock](designs/wall-clock.md)) |
| `sockring.h`, `sockring.c` | Shared-ring protocol for both application and kernel sides |
| `reorder.h`, `reorder.c` | 802.11 receive reordering per Traffic Identifier (TID) for the Wi-Fi driver |
| `tcp/` | [The SunstoneOS TCP](network-tcp.md) |

None of these files include OS headers, so host checks compile the exact C
sources linked into board images. Paths beginning with `lwip:` refer to `src/`
in lwIP commit `af676ca` (version 2.2.2 development), pinned in
`sources.lock.json` as `lwip` and fetched by `python3 tools/fetch-sources.py lwip`.

## Discovery of the board and its services uses the IPv4 multicast link

The network owner runs the pinned lwIP mDNS responder from `src/apps/mdns`
under its BSD-3-Clause license, applying port patches while retaining the
original source and license headers. The responder starts on the first
registered service or hostname hold (the SSH listener, an application service
registered through [include/sunstone_mdns.h](../include/sunstone_mdns.h), or a
hostname-only hold) and joins the IPv4 multicast group through Internet Group
Management Protocol (IGMP) once an address is assigned. Every service shares
one hostname and one conflict probe, and each service instance carries that
hostname.

The responder holds `MDNS_MAX_SERVICES` (4) slots. Because one announcement
must fit inside a single packet, `MDNS_OUTPUT_PACKET_SIZE`
(`network/lwip/lwipopts.h`) is sized for all four slots at worst case (a
service type up to 15 characters after the underscore and 100 bytes of TXT
records per application service, plus name, run epoch, and fingerprint for
SSH). Removing a service sends goodbye packets for all records and re-announces
remaining services, and removing the last service stops the responder. Three
probes precede claiming a hostname. If another host owns the name, the owner
appends the next numeric suffix, logs the change, and probes again. The board
publishes its A record plus PTR, SRV, and TXT records per service. The SSH
listener advertises `_ssh._tcp` with SRV pointing to its port and TXT strings
carrying `name`, the 16-hex-digit run epoch `run` when present, and the
OpenSSH SHA-256 host-key fingerprint `fp`.

mDNS timers use the network owner's monotonic deadline and allocator, and IGMP
wakes the owner for pending membership reports. The control ring reserves room
for one probe or announcement, delayed multicast and unicast replies, and
replies to the responder's maximum retained questions. Confirmed records
receive a TTL-zero goodbye packet before a clean interface stop. Link loss
cancels pending replies, and regaining or changing an address triggers a fresh
probe. If lwIP cannot allocate the responder, a service, or a timer during
recovery, the owner retains registered services and retries once per second
using an allocation-free retry deadline cancelled on address loss. The host
model exercises these wire packets through the same Ethernet entry points as
the radio driver.

## The task works in passes

A device driver calls `net_rx` for each Ethernet frame in a receive transfer
and `net_rx_end` after the last frame. The task then executes `net_pass` in six
steps.

1. Consume sockets notified by applications (`net_notify`) and run expired TCP
   and lwIP deadlines.
2. Read each awake socket's application ring indices once.
3. Schedule and build outbound frames while the device reports room, then flush
   the transfer.
4. Publish updated kernel indices and status, waking applications that armed
   wait flags.
5. Put each read socket back to sleep unless its application published new work
   during the pass.
6. Return the earliest remaining deadline, or the current timestamp when new
   work arrived during the pass.

The protocol layer schedules one-shot deadlines rather than polling a periodic
tick. On Wi-Fi, the radio owner also manages SDIO credit and power deadlines
and sends a keepalive when the access point advertises a maximum idle period.
The host simulation records zero protocol passes across two idle seconds after
DHCP and DNS complete.

## A device has four operations and two upcalls

`struct net_dev_ops` (`network/net.h`) implements the device interface from
design section 3.6.

- `tx_room` returns how many frames fit in the device's current transmit
  request. On Wi-Fi, the AIC8800 transport checks chip firmware credits
  separately before issuing an SDIO write, capping ordinary transfers at 64
  frames while keeping 2 buffers free for firmware (a cap of 64 occupied
  buffers including unread receives, bypassable only in benchmark reference
  mode).
- `tx_reserve` returns a pointer inside the device transfer buffer for one
  frame (returning the same buffer until `tx_commit`). The task builds headers
  in place and copies the TCP or UDP payload from the socket ring while
  computing the checksum in a single pass.
- `tx_commit` completes the reserved frame and supplies the socket priority
  (0 to 7) for the 802.11 access category.
- `tx_flush` starts transmitting all committed frames.
- `net_rx` and `net_rx_end` deliver received Ethernet II frames upward. Frame
  bytes passed to `net_rx` stay valid only during that call. Because only the
  Wi-Fi driver sees 802.11 sequence numbers, reordering happens before
  `net_rx`.

## Output order: priority, then deficit round robin with idle flows first

Every socket with outbound data is a flow. The task serves strictly higher
socket priorities first. The public socket API currently opens application
sockets at priority 0, while internally generated lwIP control frames and TCP
resets run at the highest priority. Within a priority level, deficit round
robin grants each flow 1,514 bytes (one full Ethernet frame) per round.
Following RFC 8290 section 4.2, a previously idle flow enters a new-flow list
served ahead of active flows and moves to the old-flow list once its allowance
runs out or, once, when it empties. Small control messages, DNS queries, and
ping replies from quiet sockets therefore jump ahead of bulk streams at the
same priority without inspecting payload protocols.

Control frames built by lwIP (ARP, ICMP, DHCP, DNS, and mDNS) wait in a byte
ring served as one top-priority flow alongside TCP resets owed for unmatched
segments. Because every such frame either answers a retrying peer or retries on
its own, dropping on overflow is valid protocol behavior and increments
`control_dropped` or `resets_dropped`. Both rings are sized so a single receive
pass never drops replies while the device accepts output.

- Each received frame produces at most one reply at most 28 bytes longer (an
  ICMP port-unreachable message quotes the IPv4 header and 8 bytes, turning a
  42-byte datagram into 70 bytes). Adding a 2-byte ring record header yields at
  most 30 bytes of expansion.
- Each device declares `rx_burst`, the maximum bytes one receive transfer can
  deliver when counting each frame 32 bytes longer than its payload. An AIC8800
  receive transfer carries at most 57,344 bytes with 60 bytes of per-frame
  driver overhead, so its `rx_burst` is 57,344.
- The control ring holds `rx_burst` plus worst-case timer output from one pass
  (one DHCP message, one DNS query per DNS slot and `ARP_QUEUE_LEN` entry, and
  one ARP request per ARP entry). The reset ring holds `rx_burst / 86` entries
  (666 on AIC8800), covering one reset for every minimum-size 54-byte TCP
  segment (+32 bytes) in a full burst.

If replies keep arriving while the device cannot transmit, the control ring can
fill and drop frames. A unit test fills one burst with full-size echo requests
while blocking output, verifying zero drops on the first burst and counted
drops on the second.

A socket flow whose next hop lacks an ARP entry parks while lwIP sends an ARP
request, keeping its payload inside the socket ring until the ARP reply wakes
the flow. Because lwIP's internal clients (DNS, SNTP, ICMP echo) have no socket
ring, `ARP_QUEUEING 1` (`ARP_QUEUE_LEN 8`, allocated via `MEMP_MEM_MALLOC 1`)
queues pending client packets until ARP resolves. When DNS moves from idle to
pending, its timer resets so the first retry waits a full `DNS_TMR_INTERVAL`
(1 second). While any socket is parked or an ICMP echo is active, the ARP timer
wakes every `ARP_TMR_INTERVAL` (1 second) to retransmit lost ARP requests.
Because direct ARP lookups do not trigger lwIP's proactive refresh
(`lwip:core/ipv4/etharp.c:765-781`), the network task sends an ARP refresh
`ARP_MAXAGE - 15` seconds after first using an entry.

On link loss, `net_link_down` stops DHCP without transmitting `DHCPRELEASE`,
clears the IPv4 address, netmask, gateway, DNS servers, pending DNS queries,
pending ICMP echoes, ARP entries and queued packets, fragment reassembly state,
and queued control frames, aborts active TCP connections, and wakes TCP and UDP
applications with `SS_ST_ERROR` carrying `STCP_ERR_LINK_LOST`. Bound TCP
listeners survive recovery while unaccepted connections close. `reorder_reset`
discards held Wi-Fi reordering frames and frees their buffers. `net_link_up`
re-enables the interface so DHCP can reacquire a lease or a static address can
resume. Applications must close and reopen affected UDP sockets and open new
TCP connections, while TCP listeners stay bound across clean reassociation. The
radio owner resumes data only after the new association advances its generation
and the transport accepts frames.

If DHCP withdraws or changes the IPv4 address while Wi-Fi remains associated,
the owner closes TCP connections using the old address (including unaccepted
connections) and reports `STCP_ERR_LINK_LOST`, while TCP listeners and UDP
sockets stay bound to their ports. Renewing the same IPv4 address preserves
established connections.

## Receiving: a direct path for TCP and UDP, lwIP for the rest

Unfragmented IPv4 packets addressed to this host with a valid header checksum
route directly to SunstoneOS TCP or UDP. ARP, ICMP, broadcasts, IPv4 fragments,
and replies for lwIP's DHCP and DNS clients copy into a `pbuf` for lwIP. Two
raw Protocol Control Blocks (PCBs) return reassembled TCP and UDP packets to
the native transports (`lwip:core/ipv4/ip4.c:731` invokes raw input before the
protocol switch). The UDP raw PCB declines packets for ports not owned by
application sockets so lwIP's own clients still receive their replies.

An IPv4 UDP socket accepts payloads up to `SS_UDP_MAX_PAYLOAD_BYTES` (65,507
bytes, which is 65,535 minus the 20-byte IPv4 header and 8-byte UDP header)
whenever its transmit ring can hold the record plus its 8-byte header. For
datagrams larger than the link Maximum Transmission Unit (MTU), the network
task computes the UDP checksum across the full record and emits IPv4 fragments
sharing one identification value at 8-byte fragment offsets, copying each
fragment straight from the ring into the transmit buffer and keeping the record
until the final fragment commits. The 16-bit IPv4 identification counter
advances for every fragmentable datagram (including lwIP's) and wraps after
65,536 allocations, so very high fragmentation rates can collide with an
unexpired datagram on a receiver
([RFC 791 section 3.1](https://www.rfc-editor.org/rfc/rfc791#section-3.1),
[RFC 768](https://www.rfc-editor.org/rfc/rfc768)).

Incoming IPv4 fragments allocate storage from the network allocator. The
reassembler groups fragments by source address, destination address, protocol,
and identification, checks for gaps, and completes a datagram once ranges cover
the payload through the final fragment. It schedules the earliest expiration
deadline so incomplete datagrams time out even during silence. If allocation
fails on an incoming packet, the task may reclaim the oldest incomplete
datagram (other than the packet's own assembly) and retry once
([RFC 791 section 3.2](https://www.rfc-editor.org/rfc/rfc791#section-3.2),
[RFC 815](https://www.rfc-editor.org/rfc/rfc815)).

Every native UDP socket binds a placeholder lwIP UDP PCB so lwIP's DHCP and DNS
clients cannot collide with application ports and vice versa.

## Receive reordering per TID

Under an 802.11 block-acknowledgement agreement, the receiver must deliver each
TID's frames in sequence order, which the AIC8800 firmware leaves to the host
([radio data](radio-data.md)). `network/reorder.c` matches the vendor driver
(`vendor:rwnx_rx.c:1398-1466`, `1642-1665`, window 64 and timeout 50 ms at
`aicwf_txrxif.h:191-193`).

- A frame matching the window start delivers immediately along with any
  contiguous held frames after it.
- A frame inside the 64-sequence window copies into the TID store until the
  preceding gap fills or 50 ms elapses since the gap opened, at which point the
  window advances to the first held frame.
- A frame beyond the window slides the window forward so that frame becomes the
  upper edge.
- A frame behind the window start (a late retransmission whose gap already
  timed out) delivers immediately so TCP can inspect it.
- A duplicate of a frame currently in the store is dropped.
- A Quality of Service (QoS) frame not marked for reordering signals that the
  TID has no active block-ack agreement. The driver calls `reorder_flush` to
  deliver held frames in order and restarts the window on the next marked frame
  (`vendor:rwnx_rx.c:1210-1268`, `2241-2245`).

The store counts timed-out gaps (`expired_holds`) and the longest gap fill wait
(`fill_wait_max_us`) to measure whether the vendor's 50 ms hold delays traffic
on hardware. In-order frames cost one comparison, memory for the 64-slot store
allocates on a TID's first gap, and frames without a TID bypass reordering.

## The socket rings and their protocol

Each socket exposes a shared control page (`struct ss_shared`) plus a TX ring
and an RX ring ([network/sockring.h](../network/sockring.h), design section
3.2).

- **Indices.** Each side owns one 64-bit monotonic byte index per ring. The
  application writes the first 64-byte cache line (`tx_prod`, `rx_cons`,
  `app_wait`, `app_request`) and the kernel writes the second (`tx_cons`,
  `rx_prod`, `kernel_sleeping`, `status`, `rto_us`), avoiding false sharing.
  The kernel stores private copies of its own indices and never reads them back
  from shared memory.
- **Validation.** The kernel reads application indices once per pass. An index
  that regresses or exceeds ring capacity sets `SS_ST_ERROR` with error code
  100, stops reading that socket, and aborts its connection.
- **Barriers and wake flags.** To sleep, a side sets its wait flag, executes a
  full memory barrier, and rechecks the ring. To publish, a side writes its
  index, executes a full barrier, and checks the peer's wait flag, waking the
  peer only when set.

For TCP, the shared rings are `stcp_rings` directly, where the kernel's TX
index tracks acknowledged stream bytes and its RX index tracks in-order
received bytes. For UDP, rings hold 8-byte little-endian headers (length, port,
IPv4 address) followed by unpadded payload bytes. A TCP listener uses its RX
index to count queued connections awaiting `net_tcp_accept` with no backing
ring buffer.

## Applications use asynchronous IPv4 sockets

[include/sunstone_tcp.h](../include/sunstone_tcp.h) provides listening
(`ss_tcp_listen`, `ss_tcp_accept`), outbound connections (`ss_tcp_connect`),
endpoint queries (`ss_tcp_peer`), stream I/O (`ss_tcp_receive`, `ss_tcp_send`,
`ss_tcp_shutdown_write`, `ss_tcp_close`), and DNS lookup (`ss_net_lookup`).
[include/sunstone_udp.h](../include/sunstone_udp.h) provides ephemeral or
bound ports (`ss_udp_open`, `ss_udp_open_on`, `ss_udp_local_port`), unicast and
multicast sends (`ss_udp_send`), unicast receive (`ss_udp_receive`), and close
(`ss_udp_close`).

One dedicated application task (never the main task) owns each listener and its
accepted connections, or each client socket. The first network call starts the
selected link (Wi-Fi by default, or USB CDC ECM Ethernet when the application
defines `const unsigned ss_usb_ethernet = 1;` with `SUNSTONE_RADIO=ON`). Calls
other than close and `ss_net_lookup` never block. Returning `0` means the call
armed FreeRTOS task notification index 0, so the owning task waits in
`ulTaskNotifyTake` and retries all its sockets when woken.

A newly opened handle can return before the network owner finishes setting up
the socket. Listeners wait for network readiness indefinitely, whereas
`ss_tcp_connect` fails immediately if no usable IPv4 address exists. TCP sends
accept partial writes, while UDP sends either enqueue the entire datagram or
return `0` and arm notification index 0 for sufficient ring space or failure.
`ss_tcp_receive` drains all queued bytes before returning orderly end of stream
(`SS_TCP_EOF`, `-2`) or failure (`-1`), with errors taking precedence over a
peer FIN. `ss_tcp_close`, `ss_udp_close`, and `ss_net_lookup` wait on an
internal OS notification index without consuming application notification
index 0.

```c
#include "sunstone_tcp.h"
#include "FreeRTOS.h"
#include "task.h"

void echo_client(uint32_t ipv4_host_order, uint16_t port)
{
    struct ss_tcp *conn = ss_tcp_connect(ipv4_host_order, port, 16384);
    if (!conn)
        return;
    const char msg[] = "ping\n";
    size_t sent = 0;
    uint8_t buf[64];
    for (;;) {
        if (sent < sizeof(msg) - 1) {
            long n = ss_tcp_send(conn, msg + sent, sizeof(msg) - 1 - sent);
            if (n < 0)
                break;
            sent += (size_t)n;
        }
        long r = ss_tcp_receive(conn, buf, sizeof(buf));
        if (r > 0)
            break;
        if (r == SS_TCP_EOF || r < 0)
            break;
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
    }
    ss_tcp_close(conn);
}
```

## lwIP's timers run as one-shot deadlines

lwIP builds with `NO_SYS`, `LWIP_TCP 0`, `MEM_CUSTOM_ALLOCATOR` backed by the
task allocator (`MEMP_MEM_MALLOC`), and `LWIP_TIMERS_CUSTOM`. Because lwIP's
periodic timers count fixed tick intervals (`lwip:core/timeouts.c:77-113`),
advancing a timer `k` times simulates `k` elapsed periods on demand.

- **DHCP.** Fine timers fire on request timeouts and coarse timers fire on
  lease renewal, rebinding, or expiry, read directly from `struct dhcp`. The
  fine tick is 125 ms and each transmission resets its phase, producing retry
  intervals of 125 ms, 250 ms, up to 4 s, 8 s, and 60 s
  (`SUNSTONE_DHCP_RETRY_MSECS` in `network/lwip/sunstone_lwip_port.h`). Every
  transmitted and received DHCP packet logs a counter milestone. If memory
  allocation fails during DHCP startup, the network task retries discovery on
  the same schedule until link loss or a static address cancels it.
  When a server confirms a saved lease or takes over during rebinding,
  its identifier (option 54) in the accepted ACK directs the next renewal.
- **DNS.** Outstanding queries retry on 1-second deadlines. Cached records
  expire at arrival time plus Time To Live (TTL) checked against the monotonic
  clock. A zero TTL or a TTL with bit 31 set satisfies only the current lookup
  ([RFC 1035 section 3.2.1](https://www.rfc-editor.org/rfc/rfc1035#section-3.2.1),
  [RFC 2181 section 8](https://www.rfc-editor.org/rfc/rfc2181#section-8)).
- **ARP.** Entries age the next time the task invokes lwIP.
- **IPv4 reassembly.** Schedules the earliest expiration across all incomplete
  datagrams.

The resolver takes its DNS server list from the accepted DHCP acknowledgement,
concatenating fragmented DHCP DNS options in message order and replacing any
previous server list on renewal
([RFC 2132 section 3.8](https://www.rfc-editor.org/rfc/rfc2132#section-3.8),
[RFC 3396 section 4](https://www.rfc-editor.org/rfc/rfc3396#section-4)). An idle
link with no open queries or fragments wakes only for the DHCP lease timer.
Because lwIP stores global state, one process runs one lwIP instance.

## Tests

`checks/net-task.c` runs focused unit tests.

- Every 802.11 reordering rule across 12-bit sequence wrap.
- Ring index validation and wrapped datagram records.
- Two threads passing 8 MiB through 4 KiB and 1 KiB rings under
  ThreadSanitizer, sleeping on semaphores posted only when the wait flag is set
  (any lost wake deadlocks and fails after 10 seconds).
- Scripted-device tests checking DHCP one-shot retry timing with zero premature
  passes, UDP queueing behind ARP resolution, checksums in both directions,
  fragmented IPv4 reassembly through lwIP, priority and deficit round robin
  scheduling, impossible application index rejection, and TCP SYN handling.

`checks/net-task-sim.c` runs the network task in simulated time against a model
of the AIC8800 chip. A simulated application drives a bulk TCP stream and a
10 ms UDP echo through the shared rings while a wired peer runs SunstoneOS TCP
plus minimal ARP, DHCP, DNS, and UDP echo services. The simulated board acquires
a DHCP lease, resolves peer and gateway addresses, and verifies every received
byte.

The chip model uses measured bench parameters
([network stack design](designs/network-stack.md) sections 1, 7, and 9, and
[radio data](radio-data.md)).

- 127 shared chip buffers with 2 reserved for firmware, capped at `Q` host
  frames by reading the free count each pass.
- Releases of 16 to 32 frames every 0.54 ms, with 1% of releases followed by a
  12 to 49 ms pause (starting 0.54 ms after a frame arrives when empty).
- Optional transmit confirmations requested on the last frame of each transfer,
  returning 1.1 to 1.4 ms later (or at release if later), with peer delivery
  1.0 to 1.6 ms after confirmation.
- Timing costs of 3 µs transfer setup, 15 µs per 1,536 bytes on SDIO, 1.5 µs
  per register read, 16 µs per pass, 4.2 µs per frame CPU time, 5 µs interrupt
  wake, and 5.9 µs application wake.
- Downlink access-point queue holding 256 frames, tail-dropping on overflow and
  releasing in similar bursts (an assumed model because access-point release
  timing is unmeasured), with air retransmissions arriving one release later.

At every release where fewer than a full release's host frames occupy the chip,
the simulation attributes the shortfall to bus transit, cap `Q`, unread chip
buffer frees, or empty TCP output, and tracks how long the chip holds zero host
frames.

### At Q = 16 the cap binds; at Q = 64 the chip does

Simulated 10-second uploads after 1 second of warmup across three random seeds.

| `Q` | Confirmations | Throughput (Mbit/s) | Release capacity unused | Chip empty of host frames | UDP echo p50 / p99 |
| --- | --- | --- | --- | --- | --- |
| 16 | yes | 130, 130, 132 | 33%, all at `Q` | about 62% of time waiting to read free count | 4.2 / 5.3 ms |
| 16 | no | 93, 94, 99 | 33%, all at `Q` | about 71% | 3.6 / 7.2 ms |
| 64 | yes | 317, 318, 326 | 3%, frames still on bus | about 1% | 4.4 / 48 to 54 ms |
| 64 | no | 244, 253, 255 | 7% (3% bus, 4% freed but unread) | about 20% | 4.6 / 44 to 47 ms |
| none (125) | yes | 325, 332, 332 | 1% | about 0.4% | 5.7 / 53 to 69 ms |

Empty-chip percentages come from one seed per row.

- **At `Q` = 16**, every release drains all 16 frames and leaves the chip idle
  while the host reads credits and writes the next batch. Without confirmations,
  waiting for TCP ACKs reduces throughput by another 28%.
- **At `Q` = 64**, releases run at 97% utilization so the chip binds before the
  CPU. The task is active 65% of the time (45% bus transfers and about 20% CPU,
  averaging 18 frames written and 10 read per pass), showing that an artificial
  batch hold is unnecessary.
- **Confirmations** accelerate credit visibility in the model (22% drop without
  them at `Q` = 64), though the model omits their larger air-retry penalty that
  led production builds to disable them.
- **UDP echo p99** under bulk upload equals the chip's 12 to 49 ms pauses,
  which host scheduling cannot remove.

Board uploads climbed from 86 Mbit/s at `Q` = 16 to 218–243 Mbit/s at `Q` = 64,
confirming that `Q` = 16 caps throughput. Simulated rates exceed board rates
(27,000–28,000 frames/s vs 21,900 measured at `Q` = 64) because the model frees
up to 32 frames independent of occupancy instead of modeling firmware
aggregation shrinkage at lower queue depths. The simulation therefore compares
host policies and bottlenecks rather than predicting exact board speed.

### Reordering removes the SACKs that resent frames cause

Simulated downloads with wireless retransmissions across three seeds.

| Frames resent | Driver reordering | Throughput (Mbit/s) | ACKs with SACK blocks per resent frame | Peer fast recoveries (undone) |
| --- | --- | --- | --- | --- |
| none | yes | 308, 329, 341 | none resent (109 to 120 SACK ACKs from 77 to 164 AP drops) | 13 to 14 (0) |
| 1% | yes | 304, 317, 323 | 0.04 | 12 (0) |
| 1% | no | 308, 316, 326 | 0.90 | 36 to 53 (24 to 40) |
| 5% | yes | 300, 305, 325 | 0.01 | 12 (0) |
| 5% | no | 293, 300, 314 | 0.59 | 82 to 85 (68 to 72) |

With reordering enabled, resent frames add virtually no SACK traffic beyond
access-point queue drops. Without it, nearly every resent frame emits a SACK
and triggers unnecessary peer fast recoveries later undone by Duplicate SACKs
(D-SACKs). Throughput barely changes because undo restores `cwnd` and a resent
frame waits only one 0.54 ms release in the reorder buffer.

The simulation reads 18 to 20 frames per receive transfer compared with the
board's median of 8 because the modeled access point releases 16 to 32 frames
per burst, while aggregate receive throughput (27,000 to 31,000 frames/s)
matches the board's 30,000 frames/s.

## On the board

The OS image (`cmake/sunstone-os-core.cmake`) runs the network task inside the
AIC8800 radio owner by default, or inside the USB host task when an application
defines `const unsigned ss_usb_ethernet = 1;` (`apps/os/usb-net.c`). Both paths
require `SUNSTONE_RADIO=ON`. The Wi-Fi path requires the interrupt-driven radio
loop (`SUNSTONE_A733_RADIO_IRQ`, enabled in every OS image). USB CDC ECM
Ethernet currently has host-model coverage for DHCP, detach, and SSH recovery,
with physical board testing still open.

- `drivers/net/aic8800_netdev.c` implements the Wi-Fi network device. The radio
  owner polls it in the [elastic A55 pool](designs/service-placement.md) while
  INTID 194 stays on CPU0. Polling drains a received SDIO transfer, passes each
  data frame through per-TID reordering to `net_rx`, calls `net_rx_end`, and
  runs `net_pass` whenever triggered by `net_notify`, incoming frames, a due
  deadline, or reopened transmit space.
- Outbound frames build directly inside the data worker's request buffer
  (`aic8800_data_reserve`, `aic8800_data_commit`). `tx_room` reports current
  packing room (0 while a transfer owns the request) while the transport reads
  chip credits before writing. Socket priority maps to 802.11 access categories
  matching `vendor:rwnx_tid2hwq`.
- Production data frames omit transmit confirmations and set host ID 0 like the
  vendor driver because requesting confirmations caused the access point to
  retransmit 10% of MPDUs and drop MCS from 9 to 4–8
  ([radio data](radio-data.md)). Reading free buffers before each transfer
  tracks freed slots instead, while `aic8800_data.h` keeps `confirm` as a
  measurement option.
- Reordering applies only to firmware-marked unicast frames (never multicast or
  broadcast), flushing a TID on any unmarked unicast QoS frame. An A-MSDU
  shares one 802.11 sequence number, so reordering decides once for the whole
  A-MSDU and keeps its subframes together until release.
- The radio owner sleeps until INTID 194, a task notification, or the earliest
  of station bring-up, transport, and network-task deadlines
  (`event_work` in `apps/os/board-radio.c`).
- The benchmark client (`apps/os/radio-bench.c`) moves stream bytes across
  shared rings from its own core, wakes on `wake_app`, and asks the owner to
  open, connect, resolve names, and close sockets via `owner_serve`.
  `tools/lan_peer.py` and `tools/radio_result.py` collect and decode its
  exchange records.

The Wi-Fi image runs both local LAN and HTTP exchanges and triggers
reassociation on link loss
([radio service stages](designs/radio-service-stages.md)). Static IPv4 mode
sets no DNS server because DNS servers come from DHCP.

The image records CPU0 time per task and per interrupt per phase
(`include/core_load.h`) plus INTID 194 wherever routed, and `tools/radio_result.py`
reports interrupt rate, handler time, and wake delay as
`timeline.interrupt_cost`. With the elastic pool disabled,
`SUNSTONE_A733_RADIO_IRQ_ON_SERVICE_CORE` routes INTID 194 to CPU0 while
pinning the owner to core 5 to measure cross-core wake overhead.

Measured board results (without concurrent inference or robotics workloads)
appear in [service placement evidence](evidence/service-placement.jsonl) and
[radio evidence](evidence/radio.jsonl).

- **Dedicated core 5 download.** 39.8% owner CPU usage at 241.4 Mbit/s.
- **HTTP download (port 3-1).** 90 MB body at about 257 Mbit/s.
- **LAN upload with BBR aggregation and confirmations disabled.** 201 Mbit/s.
- **Induced disconnect recovery.** Reacquired DHCP, re-resolved DNS, opened a
  new HTTP connection in 2.51 seconds, and downloaded 90 MB at 273.4 Mbit/s.
- **Card-boot DHCP startup (port 3-3).** Acquired a lease 151 ms after
  association after one unanswered request and a 125 ms retry. This single
  observation does not generalize across all access points or spontaneous link
  losses.
- **IPv4 fragmentation.** Host checks cover bidirectional UDP and
  fragmentation. In the recorded board fragmentation run, the sender queued
  2,048 bytes and verified zero reply bytes, so physical fragmented echo
  remains open.

## Running the checks

```
python3 tools/fetch-sources.py lwip
python3 checks/net-task.py --sources ~/.cache/sunstoneos/sources --output DIR
```

`checks/net-task.py` builds pinned lwIP, runs unit tests under AddressSanitizer
and UndefinedBehaviorSanitizer as well as ThreadSanitizer, runs two short
simulations under sanitizers, and executes the full `-O2` scenarios above. It
verifies byte integrity, zero idle passes, cap-bound behavior at `Q` = 16 vs
chip-bound behavior at `Q` = 64, and at least a tenfold SACK reduction from
reordering. Runtime is about 15 seconds.

## Remaining

- Measure control datagram and SSH command latency during sustained bulk
  transfers and concurrent inference, recording tail latency, loss, throughput,
  and application wake times (historical ping tails under upload ranged from 46
  to 546 ms), then repeat after a same-network reconnect.
- Verify physical USB CDC ECM Ethernet DHCP, detach, reconnect, and SSH
  recovery on hardware.
- Deliver ICMP errors to TCP for path MTU discovery and implement RFC 5927
  validation checks.
