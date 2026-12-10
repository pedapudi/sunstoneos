# Native IPv4 service over the radio transport

The network service runs FreeRTOS+TCP with the native AIC8800 Ethernet
transport. It implements fixed IPv4 or DHCPv4 addressing, DNS client lookups, ARP,
ICMP replies, UDP, outgoing TCP connections, one bounded IPv4 TCP listener and an
SNTP client whose time feeds the RTC service. Applications submit copied
requests through `sunstone_net.h`; the privileged service owns socket records
and radio polling. This document assumes familiarity with FreeRTOS tasks and IP sockets.

The implementation passed native AArch64 compilation and the composed network checks. The composed model uses
actual FreeRTOS tasks, FreeRTOS+TCP, socket allocation, the Ethernet adapter,
and the SDIO controller model. Physical radio networking remains unqualified.

## Source and configuration

The external stack is FreeRTOS+TCP 4.4.2 at revision
`b86ad086e9870099bb0ac18a75dcb7f6dd508cc7`, under the MIT license.
The archive SHA-256 is
`60a2eea0de133948bb9a12f09abcba8e47800c3bbf61fe42fc7db6af453f142a`.
The source comes from the [FreeRTOS repository](https://github.com/FreeRTOS/FreeRTOS-Plus-TCP/tree/b86ad086e9870099bb0ac18a75dcb7f6dd508cc7).
The source authenticator compares the complete source directory, license, and
release history with that archive before building.

The private configuration enables software IP, UDP, and TCP checksums.
It sets a 1500-byte MTU, a 1460-byte TCP MSS, and send and receive streams of 2,296 MSS
units each. The stack advertises half of the receive stream as its receive window and keeps
half of the send stream in flight as its send window: 1,148 segments or 1,676,080 bytes each
way, with window scaling. That is the bandwidth-delay product
of the path's slowest link and its 99th-percentile round trip. The slowest link is the SD
bus to the radio, four lines at 25 MHz, 100 Mbit/s; the radio's own top rate on 2.4 GHz is
286.8 Mbit/s. The round trip is 134 ms, the 99th percentile of 9.03 billion RTTs measured
from an ISP's core to the internet (Sundberg et al., ACM IMC 2024). A slower last mile or a
longer path gets the same window and runs at window over round trip.
Each received frame holds a network buffer until the IP task has copied it, so there are
1,160 buffers (1.8 MB): one window, eight ARP holds and the DHCP socket's four queued
datagrams. There is a segment descriptor for each segment of a receive window that can
arrive out of order and for each segment a send stream holds: 3,444.
IPv6 and service discovery remain required follow-on work.
The application API supports UDP open, TCP open, connect, send, receive, close,
address status, DNS resolution, listen, accept, and cancellation.

The optional `cmake/radio-network.cmake` builds `radio-network-model` with
`SUNSTONE_TCP_DIR`, `SUNSTONE_RSN_DIR`, and `SUNSTONE_NETWORK_C_HEADERS`.
Private configuration headers precede the general kernel headers for this
target. The external TCP and RSN sources stay unmodified and outside Git. The
build applies the patches in `patches/freertos-tcp-*.patch` to copies of the
affected stack files.

The stack as released turns an outgoing UDP datagram whose next hop has no ARP
entry into the ARP request, so the datagram is lost
(`vProcessGeneratedUDPPacket_IPv4` in `FreeRTOS_UDP_IPv4.c`). Two patches
change this to what Linux does with a neighbour's unresolved queue. The stack
keeps the datagram, sends a separate ARP request, and sends the datagram when
the reply stores the next hop's address
(`patches/freertos-tcp-udp-arp-hold.patch` and
`patches/freertos-tcp-arp-hold.patch`). It holds at most one datagram per
next hop, and a later datagram to the same unresolved next hop is dropped as
before. An unresolved next hop occupies an ARP cache row, so at most eight
datagrams wait, out of 1,160 network buffers. The stack frees a held datagram when
its next hop's row is wiped. That happens after five unanswered ARP requests,
one per 10 s ARP timer period, or when the cache is cleared. The stack's ARP
reply and timer events send or free a held datagram; nothing polls.

The stack as released postpones the ACK for every full segment while the
receive stream has room for two more, and sends it 20 ms after the last one
(`prvSendData` in `FreeRTOS_TCP_Transmission.c`). A sender that fills the
window then waits for that ACK, so each window costs a round trip plus 20 ms.
`patches/freertos-tcp-send.patch` postpones an ACK for one
segment only: a segment that arrives while an ACK is postponed is acknowledged
at once, as RFC 1122 section 4.2.3.2 requires. The `window` case of
`checks/radio-network.py` queues eight full segments to the IP task at once and
sees four ACKs, the first for two segments; the released stack sends one ACK for
all eight.
A TCP SEND takes the bytes that fit in the socket's send stream and replies with their count. When the stream is
full, the stack's `FreeRTOS_send` returns `-ENOSPC` rather than waiting, because the service's sends may not block
(`FreeRTOS_Sockets.c`). The service keeps such a SEND pending, as it does on `EWOULDBLOCK`. The peer's
acknowledgement frees the stream, the socket's wake callback runs the service again, and the SEND completes, or it
ends at its own bound. The `upload` case of `checks/radio-network.py` sends 33 segments to a peer that acknowledges
nothing until the last one arrives, so the whole upload must fit in the send window; it fails with the earlier
two-segment window, and it stalls when the adapter does not re-arm the waiting socket once its queue has room.
A production image must link the same adapter, allocator, stack sources,
configuration, and socket disposal hook with its qualified platform binding.

## Network service tasks run on the service core and the network core; their clients do not

A build that starts the network reserves an A55 core for it, the network core, core 5
([service placement, rule 5](designs/service-placement.md#the-rule)):

- With FreeRTOS+TCP, the IP task runs on the network core. The radio owner, which runs the transport, stays on core 0,
  the service core, with its interrupt.
- With the network task, which runs inside the radio owner, the owner and its interrupt run on the network core
  (`A733_SMP_RADIO_CORE`). Core 0 then carries only the other services, under 1% of it during a 250 Mbit/s download.

The owner runs at priority 4 and the IP task at 3. A client of the service is application code and runs on the
application cores, 1 to 4 for an A55 task (`A733_SMP_APPLICATION_MASK`, the A55 cores outside the service mask and the
network core, [include/a733_smp_placement.h](../include/a733_smp_placement.h)).
Its requests cross cores into the service, and a full send stream holds the request at the socket until an
acknowledgement frees room.

A client on core 0 at the owner's priority starves the IP task. Each send of up to 1,472 bytes is a request that wakes
the owner, so the client and the owner trade the core while the IP task, below them, does not run until the send
stream (3.35 MB) is full. In run 1796853323608576526-acd25217 each upload began with 120 ms in which nothing was
transmitted, and echoes to the board waited as long. A client below the IP task on core 0 avoids the starvation but
competes with the service for one core; run 1796853579476798956-0a3908e9 uploaded at 12 and 32 Mbit/s that way.

## Ownership and memory remain bounded

The service has four registered client tasks and four sockets. Each client
may have one outstanding request or unread reply. Requests and replies copy
at most 1472 payload bytes; applications receive opaque handles rather than
stack pointers. Task identity restricts access to each client's sockets.
Public request and result spans must exclude the service, radio objects, and
borrowed immutable firmware blobs; admission checks those ranges.

The stack's window-sized storage is not part of the image. Each socket's receive
and send streams, the segment table, the network buffers with their descriptors and
the IP task's event queue come from `sunstone_net_memory`
(`network/include/FreeRTOSIPConfig.h`). In the OS image that is the unified ledger
(`apps/os/large.c`): the buffers, descriptors and queue are taken when the radio owner
starts the stack, a stream when its socket first needs it, and a closed socket's
streams go back. An image that never starts the network takes none of it. The
network models have no ledger and take the same storage from a 16 MiB heap
(`cmake/radio-network.cmake`); images outside the OS take it from their 256 KiB heap,
which cannot hold the buffers, so their stack does not start.

The image reserves a 256 KiB heap for the pinned FreeRTOS `heap_4` allocator.
The heap supplies socket objects, event groups, stack tasks, and stack queues.
Definite allocation refusal leaves the allocator usable.
The IP task and its interface remain allocated for the image lifetime.
The service does not reset or replace a live stack instance.

The Ethernet pool contains one 1536-byte slot for each network buffer. The adapter copies each
outgoing frame into an eight-entry queue before releasing the stack's frame
when requested. Output never waits: the IP task also receives frames, serves
socket requests and runs timers, so a wait there delays all of them behind the
bus. TCP data instead waits in its socket's send stream. Before it cuts a
segment, the stack asks whether the queue has room (`sunstone_net_tx_room`,
`patches/freertos-tcp-send.patch`), and when it has none the segment is not cut
and the socket's timer is not re-armed every tick. Once the radio owner has taken
half the queue for the bus, it sets a flag and sends the IP task a timer event;
the IP task re-arms every socket holding data, and the timer check that follows
sends what has room. The half still queued keeps the bus busy meanwhile. Any
other frame that finds the queue full is refused and counted
(`aic8800_network_tx_refused`). The `upload-request` case of
`checks/radio-network.py` opens a socket while the queue is full of upload
segments and needs the reply within 5 ticks; an IP task waiting in output for a
slot took 247. A failed or paused adapter drops its queued frames at once.
Frames that carry no bulk data and that a peer waits on, ARP, ICMP and TCP
acknowledgements without payload, go into a second eight-entry lane that the
owner takes from first, so a ping or an ACK waits for the frame on the bus and
not for a queue of data frames (`AIC8800_NETWORK_URGENT_SLOTS`). A SYN, FIN or
RST stays in order behind the data before it. In the same case a ping sent
while the data queue is full is answered after two data frames, against nine
with one queue.
An acknowledgement without payload whose only flag is ACK, and which
acknowledges more of its connection than the one already waiting, takes that
one's place in a single acknowledgement slot instead of a lane entry.
Acknowledgements are cumulative, so the later one carries everything the replaced
one did. With the IP task on its own core, a received burst made it write
acknowledgements faster than the owner took them; the urgent lane refused 193
frames in the download of run 1796856392531798646-cd122e86, and the bytes the
sender saw acknowledged stood still for up to 50 ms at a time. A duplicate
acknowledgement, which tells the sender of a loss, is never replaced; it goes to
the urgent lane. The `window` case counts the replaced acknowledgements.
Eight entries hold one burst of the stack's
transmissions (`SEND_REPEATED_COUNT`), which keeps the bus busy between owner
wakes; the reasoning is at `AIC8800_NETWORK_TX_SLOTS`.
The worker owns one additional current frame until its SDIO result is known.
Ordinary transmission completion proves bus transfer; it does not prove an
access point acknowledgement or remote application receipt.

Incoming validated Ethernet frames are copied into the fixed pool. Successful
IP-event admission transfers descriptor ownership to the IP task. Pool
exhaustion or a full IP queue drops the copied frame and releases any acquired
descriptor. The adapter consumes the original radio record after this decision.
The [receive dispatcher](radio-dispatch.md) owns the transport receive path.
It routes command confirmations and security packets to their existing workers,
copies scan and station events into a bounded queue, and retires complete
unsupported records. Ambiguous framing or malformed active confirmations retain
ownership and stop reception. The network service exposes copied event reads
and diagnostic snapshots without allowing a second raw-record consumer.

## Deadlines preserve socket and packet ownership

Each request carries a finite timeout in FreeRTOS ticks. The deadline begins
when the service copies the request, including queue time. Stack send and
receive waits are zero. The worker checks the deadline before advancing an
operation and before reporting successful completion. A late result retains
known byte counts, received payload, and the socket handle in its reply.
A positive send result means that the stack accepted those bytes. On an ARP
cache miss the stack holds the datagram until the ARP reply (see the source
section). Applications needing reliable delivery must use an acknowledged
protocol or retry according to their protocol.

Public FreeRTOS bind and close functions contain unbounded internal waits.
The adapter instead submits their source-defined IP events with zero queue
wait. Bind completion requires the actual socket event group and bound-list
membership. Close completion requires the stack's socket-free hook after
buffer and event-group disposal. The hook retires the allocation address
before returning it to the heap, so address reuse cannot complete another
socket's close.

A timed-out open, connect, or close retains its socket record. Explicit close
can finish disposal, including after a previous close has completed in the
IP task. A timed-out receive does not consume a future frame. A late receive
that already removed bytes reports those bytes in the timeout reply.
Waiting for a reply does not cancel the underlying request.

Packets admitted to SDIO remain owned through an uncertain transfer or fault.
A queued frame that has never been admitted may be dropped when its separate
queue timeout expires. Terminal faults stop further radio polling and retain
all unresolved storage for external quiescence and recovery.

## Security authority belongs to one association

Activation requires a completed authorized association, idle data transmission,
a ready card and controller, and no outstanding SDIO or security transfer.
The bootstrap task transfers exclusive transport ownership to the worker.
Configuration, entropy contexts, and the radio object graph remain pinned.
Held receive records transfer with that ownership.

The adapter checks the association generation before admitting queued frames.
Generation change, unresolved roaming, or link loss with outstanding work revokes
the interface and all application handles. EAPOL remains owned by the supplicant
and cannot enter the ordinary Ethernet output queue.

An unsolicited disconnection indication is a clean loss when nothing is
outstanding: no packet transfer or unconsumed transmit result, no Wi-Fi command
or confirmation deadline, no security operation and no supplicant action. A
finished ordinary transmission is collected first. A clean loss sets
`lost` and takes the interface offline through the same IP-task fence as an
explicit reconnect, without setting `failed`. The socket service then closes new
submissions. Existing sockets remain open; their pending requests wait for the
port and end at their own timeouts, and CLOSE still completes. Any other loss
keeps the terminal fault.

A group-key renewal closes the controlled port for a few firmware actions. The
supplicant leaves its authorized state, while the association generation, link
and address lease stay unchanged. The network then reports not ready, which
pauses ordinary data admission and every pending socket request. Pending
LISTEN, ACCEPT and RESOLVE requests wait through this pause in the same way as
other operations. They end with `SUNSTONE_NET_ADDRESS_LOST` only after address
revocation or lease expiry, and with `SUNSTONE_NET_LINK_LOST` after a generation
change, link loss or network fault. Each request's own timeout still applies.

Production configuration requires cryptographic random-number and TCP sequence
providers plus an admission record identifying their qualification. A
random-number provider returns 0 for a temporary shortage or lock contention.
The FreeRTOS+TCP random-number hook then fails only that call. In the pinned
stack, with IPv6 and link-local fallback disabled, the effect depends on the
call site:

- A DHCP discover retransmission is skipped. The retransmission period still
  doubles, so a later check tries again until the period passes the discover
  limit and DHCP gives up, as it would without an offer.
- A DHCP request keeps the previous transaction identifier and is still sent.
- At DHCP start, no DHCP socket or timer is created, so address acquisition
  ends when the adapter's address timeout reports failure.
- A DNS lookup registers no callback and sends no query, so the resolve request
  ends at its own timeout.
- Automatic local port selection fails, so that bind or connect returns
  `-pdFREERTOS_ERRNO_EADDRNOTAVAIL`.

Each outcome is bounded. Any other random-number failure, and every TCP
sequence failure, closes output synchronously. The TCP sequence hook has no
error return; its placeholder result cannot authorize an outgoing SYN after
that closure.
The composition's deterministic providers are test inputs only.

The [retained session](radio-session.md#explicit-healthy-reconnect-preserves-the-existing-service)
supports explicit healthy reconnect with fixed addressing or DHCP after all socket
receipts and an IP-task offline fence. It keeps this stack instance and disposes
old handles before changing association generation. After a clean loss, the
session's recovery reassociates and resumes the same stack instance without
disposing sockets; `aic8800_network_resume` clears `lost`. Stack retirement and
full radio power modes remain unimplemented.

## Composition and external proof limits

The fixture begins with a reconstructed authorized WPA2 association. It uses
real radio receive validation and packet-number checks, but its firmware peer
supplies decrypted CCMP records. It does not execute physical firmware,
authenticate an access point, establish real entropy, or perform CCMP decryption.
The existing RSN handshake evidence remains separate.

The synthetic peer validates outgoing IPv4 and transport checksums, answers ARP,
echoes UDP, and completes a TCP handshake and data exchange. The model also
exercises allocation refusal, socket limits, finite receive waits, IP-queue
saturation, retained close ownership, and association-generation revocation.
A separate short invocation checks that a temporary random-number refusal
leaves the network open and that a sequence failure blocks SYN output.
The `rekey` invocation withdraws supplicant authorization, as a group-key
renewal does, while an ACCEPT is pending and again while a RESOLVE is pending.
Both requests remain pending during the pause. After authorization returns, the
ACCEPT completes and the accepted socket exchanges data; the unanswered RESOLVE
ends at its own timeout. With the earlier address check, the ACCEPT ended
during the pause. Both runs are preserved under
`~/.cache/sunstoneos/evidence/audit-radio-20261020/`, in `checks-final/net-rekey/`
and `checks-negative/net-rekey/`.
Another delays a positive stack send result beyond its request deadline and
checks that the timeout reply preserves accepted bytes and the socket handle.
The lifecycle and entropy results reuse their original executable; the delayed
send check adds only a model link wrapper around the actual stack send call.
A final isolated admission check rejects result buffers overlapping retained
firmware blobs. It reuses the earlier protocol and lifecycle evidence.

Run `checks/radio-network.py --help` for source, compiler, emulator, and evidence
arguments. Evidence includes command output, the executable digest, and source
digests. The emulator has no host network interface. No physical queue request
is appropriate until SDIO clock, pin, power, recovery, firmware, RF profile,
entropy, and authorized network credentials have qualified platform bindings.

## Address acquisition and DNS ownership

A zero `network.dhcp` field preserves fixed IPv4. Fixed profiles may supply a
DNS server in `network.dns`. DHCP profiles require a finite `address_timeout`
and `lease_cap`, both in FreeRTOS ticks and no greater than half the tick range.
The stack's DHCP engine sends discovery and request messages and renews its
leases. The adapter never treats fallback defaults as a DHCP success.

Address authority is separate from association authority. The initial DHCP
acknowledgement must include a nonzero lease time. Each acknowledged lease
expires at the earlier of the server's original lease and the admitted cap.
The adapter uses the server value before the stack applies its minimum lease
or default lease substitutions. It clears the retained lease option after
the stack copies the renewal timer and before the initial request, so each
accepted acknowledgement must carry a fresh lease option. An unstable address
publication denies admission without permanently revoking an otherwise valid
lease. An acknowledgement after the lease deadline cannot restore authority.
A changed address also revokes the address lifetime; existing
sockets remain retained and require explicit close. Address loss returns
`SUNSTONE_NET_ADDRESS_LOST`, while association or provider failure returns
`SUNSTONE_NET_LINK_LOST`. DHCP control packets may pass during acquisition;
ordinary queued packets cannot enter SDIO without current address authority.

An explicitly admitted healthy reconnect retires the old DHCP lifetime in the
same IP task. Its processed offline epoch follows actual down processing, DHCP
socket closure and timer stop. The adapter parks the DHCP state machine before
acknowledging that epoch. After new radio authorization, an epoch-bound resume
request lets the IP task clear old address, DNS, gateway and lease publication
and start a fresh acquisition interval. It uses the existing NetworkDown/reset
path; it does not create DHCP sockets from the radio task. Only the new ACK
reopens client admission. Offline suppresses lease publication, and no failed
address or provider lifetime is reset.

Offline, the adapter queues and sends nothing new and drops what it had
queued. It still polls the dispatcher while the transport has a bus request
in flight, a received record held, or a frame of the adapter's on the bus,
so the request finishes and the frame's completion arrives; it drops the
received data frames. The fence waits for that frame. Before, the offline
adapter polled nothing, and in run 1796843029872964901-a983ea13 a 512-byte
read the controller had finished went unpolled until its 100 ms deadline
failed the radio. The `offline` case of `checks/radio-network.py` takes the
adapter offline with a read in flight.

This follows pinned FreeRTOS+TCP
[`prvProcessNetworkDownEvent`](https://github.com/FreeRTOS/FreeRTOS-Plus-TCP/blob/b86ad086e9870099bb0ac18a75dcb7f6dd508cc7/source/FreeRTOS_IP_Utils.c#L819-L955)
and [`vDHCPStop` and initialization](https://github.com/FreeRTOS/FreeRTOS-Plus-TCP/blob/b86ad086e9870099bb0ac18a75dcb7f6dd508cc7/source/FreeRTOS_DHCP.c#L319-L325).
The DHCP initialization at lines 959–975 chooses a new transaction ID and clears
the old offered address and server. A queued event in the parked state only
disables its timer (lines 798–801). The existing transaction-ID checks protect
against an old ACK; the DHCP wire format carries no native association epoch.

A host run of the reconnect path on one AArch64 image, with actual FreeRTOS
IP-task and socket-service execution, covered the healthy case and the
acquisition-timeout case; it has no retained check and models firmware, both
association generations, wire responses, SDIO hardware and entropy. Physical
DHCP reconnection remains unqualified. The run is in
[the evidence file](evidence/radio-network.jsonl).

`SUNSTONE_NET_ADDRESS` waits for address authority and copies sixteen bytes:
IPv4 address, netmask, gateway, and DNS server, each in network byte order.
`SUNSTONE_NET_RESOLVE` accepts a copied ASCII hostname in `payload`, with its
length in `bytes` and no terminating NUL. The length must be between one and
253 bytes. The successful reply copies the IPv4 address into `address`.
A missing DNS server refuses resolution. DNS cache, multicast discovery and
IPv6 resolution are disabled in this profile.

The existing IP-task event hook owns DNS starts, cancellation, parser callbacks
and timeout callbacks. Only the pinned DNS source's bind and close call sites
are redirected to the stack's actual IP-task socket internals. The external
source remains unmodified. Lookup send and receive waits are zero; neither the
radio owner nor the IP task enters the public socket bind or close wait.
The temporary DNS socket closes synchronously, allowing the pinned stack's
asynchronous response parser to receive replies without a lingering socket
intercepting them.

A query can be lost in transit, so the service retries a lookup the way the
pinned client's blocking path does (`prvGetHostByNameOp_WithRetry` in
`FreeRTOS_DNS.c`). It sends up to `ipconfigDNS_REQUEST_ATTEMPTS` queries (the
stack's default is 5). Each waits 5 s, the stack's default
`ipconfigDNS_RECEIVE_BLOCK_TIME_TICKS`, for its answer, and all of them fall
within the request's deadline. The callback path the service uses sends one
query only. The stack's DNS timer ends an unanswered attempt, and the IP task
then issues the next one. An attempt shortened to the deadline is the last.
The 5 s wait is also the Linux resolver's default timeout. The first lookup
after a lease meets an empty ARP cache; its query waits in the stack for the
ARP reply and then leaves, without a retry. The address-stage record counts
attempts issued and retried (`dns_lookups`, `dns_retries` in
`include/aic8800_address_trace.h`).

Each client has one retained DNS slot. Completion is published only after the
IP task finishes the previous callback dispatch. `sunstone_net_cancel` admits
only the current client's outstanding ticket. Timeout, cancellation and address
or provider loss leave DNS storage busy until the IP task acknowledges actual
callback cancellation. A client may receive its terminal reply before that
acknowledgement; another DNS request then returns busy. No stale callback may
become a later request's result. Neither a software deadline nor cancellation
establishes physical transport drain or permits reuse of an unresolved SDIO
transfer.

DHCP acquisition, renewal and expiry, acquisition failure, fixed IPv4 DNS with
cancellation, and renewal without a fresh lease option passed in a host run with
actual stack parsing and callbacks over the SDIO model. No retained check
repeats it, and the timing margin of the DNS deadline is not established. The
run does not qualify physical RF, network credentials, entropy or radio
operation. The cases and figures are in
[the evidence file](evidence/radio-network.jsonl).

## One IPv4 listener retains pending and accepted children

LISTEN and ACCEPT append operations 9 and 10 without changing copied request or
reply layouts. LISTEN takes a bound TCP handle and fixed backlog one. Its address,
port and payload fields must be zero. Only one listener may exist in the service.
ACCEPT takes that listener handle with the same zero fields. One successful
accept returns a distinct opaque child handle and copied peer IPv4/port. The
same registered task owns both handles. A second successful accept is refused.

Before LISTEN, the owner reserves a second entry in the four-socket ledger.
OPEN skips that entry even when its socket pointer is empty. The reservation
covers the stack's pending child before ACCEPT transfers it to the application.
It remains reserved after accepted-child disposal until the listener's own
disposal. The stack can admit another pending child after the first child closes.
A ledger reservation alone does not limit stack allocations: the pinned IPv4
listen handler checks `usChildCount >= usBacklog` before allocating, and copies
the child into the parent count in the sole IP task. Backlog one supplies the
actual child bound. Socket reuse is disabled.

LISTEN and ACCEPT run through a per-client handoff to the existing IP-task hook.
The pinned public accept function queues an accept event with `portMAX_DELAY`
after taking a child, even when its receive wait is zero. The event sender forces
that wait to zero in IP-task context. The accept event remains best effort when
the queue is full; the API ignores enqueue failure. This service accepts one
child and does not depend on that event to admit another connection.

Timeout, cancellation and link/address loss wait for the IP-task handoff fence.
They cannot discard a running accept. Before publishing completion, the IP task
registers the accepted allocation with the existing socket-free hook. The owner
then publishes the copied peer tuple and fresh handle. A late accepted child
remains independently closeable in its TIMEOUT, CANCELED or address-loss reply.
No reply exposes the stack pointer.

ACCEPT completion precedes a later listener CLOSE request on the IP queue.
Listener close recursively disposes unaccepted children; its free-hook receipt
therefore fences their disposal. Accepted children have left that automatic
close set and require their own CLOSE. CLOSE remains available after address
loss. Deadlines and software cancellation never establish disposal by themselves.

These contracts follow the pinned FreeRTOS+TCP source at revision
`b86ad086e9870099bb0ac18a75dcb7f6dd508cc7`: `FreeRTOS_Sockets.c`, lines 3888–4079
and 4724–4780, implements accept/listen; lines 2280–2328 handles child disposal.
`FreeRTOS_TCP_State_Handling_IPv4.c`, lines 125–160, checks backlog before child
allocation. `FreeRTOS_TCP_State_Handling.c`, lines 1000–1040, records child
ownership. `FreeRTOS_IP.c`, lines 1474–1481, bounds IP-task event submission.

### The generated IPv4 return path checksums the outgoing extent

The pinned stack computes an IPv4 TCP reply checksum before updating its network
descriptor length. A minimal SYN occupies 54 Ethernet bytes; its option-bearing
SYN-ACK occupies 66. The original checksum call supplies the shorter incoming
length and returns an invalid-length result, leaving the reply checksum invalid.
The generated-source adaptation in
`patches/freertos-tcp-ipv4-return-checksum.patch` supplies the outgoing IP length
plus the Ethernet header to that call. Both native board and network-model builds
apply the patch to a separate generated file. The authenticated external source
and its MIT notices remain preserved.

This configuration uses fixed 1,536-byte buffers from
`uxNetworkInterfaceAllocateRAMToBuffers` and disables zero-copy TX. The expanded
reply fits the actual allocation after buffer padding. The adaptation does not
admit variable buffers or a different zero-copy configuration. An independent
peer checksum and a complete real-stack handshake exercise the changed path.

### Bounded listener evidence

The selected native board image links the actual service, IP stack, radio owner
and providers. Seven AArch64 composition cases execute real FreeRTOS tasks,
FreeRTOS+TCP and service ownership with modeled RF/security checkpoints and SDIO.
They cover the copied exchange and backlog refusal, a full accept-event queue,
cancellation and deadline fences, late and address-lost accepted children, and
listener disposal with an unaccepted child. Initial burst input may be dropped
by modeled RX; an additional SYN with the accepted child live exercises the
actual backlog refusal branch. The model does not substitute accept or the
listen handler's decisions.

Four sanitizer cases execute the actual application/profile code with modeled
socket replies. Five host cases consume the actual compiled USB result producer
and check success, failure, pending output and profile opt-in binding. Those
fixtures do not execute the full native image. Earlier outgoing-client and
radio/entropy evidence remains in its original frozen scope.

Inputs, exact linked objects, results and source-review notes are preserved under
`~/.cache/sunstoneos/evidence/net-inbound-20261020/`. Physical radio networking,
entropy quality, RF operation and platform recovery remain unqualified. Socket
disposal and copied result delivery do not establish TCP or RF wire drain.

## An SNTP client supplies UTC to the RTC service

[drivers/net/sunstone_sntp.c](../drivers/net/sunstone_sntp.c) implements a
Simple Network Time Protocol (SNTP) client, as specified in RFC 4330, over the
copied socket requests. It runs in a registered client task and holds no stack
pointer. `sunstone_sntp_start` copies a configuration: the server's IPv4 address
or a host name, a per-request tick timeout, the number of requests to send, an
absolute deadline, a maximum round trip and a cryptographic random-byte
callback. `sunstone_sntp_poll` advances one step and returns 0 while pending,
1 with a valid time, or -1 after failure.

One exchange performs these requests:

1. RESOLVE the host name, when no address is configured. The network service
   retries an unanswered query within one request (see the DNS ownership
   section). A request that still times out, or one refused as BUSY while
   the IP task still holds the earlier lookup, is repeated until the deadline.
2. OPEN_UDP with an automatically chosen local port.
3. SEND one 48-byte version 4 client request to port 123. Its transmit
   timestamp is an 8-byte random nonce, which the server returns as the
   originate timestamp. A reply therefore matches only the request that
   carried its nonce, and an off-path sender cannot predict it.
4. RECEIVE datagrams. A datagram from another address or port, or for another
   nonce, is ignored and the client receives again. If no valid reply arrives
   before the request times out, the client sends a new request with a fresh
   nonce, up to the configured number of requests.
5. CLOSE the socket, after success or failure. A CLOSE that fails leaves the
   socket retained and the exchange failed.

No request starts after the deadline. A pending request ends at its own
timeout, and CLOSE still runs.

`sunstone_sntp_reply` validates a reply. It refuses a kiss-o'-death or any
other stratum 0 reply, stratum above 15, the unsynchronized leap indicator,
versions other than 3 and 4, modes other than server, zero timestamps,
timestamps before 1970, and a server transmit time earlier than its receive
time. Server timestamps use the era rule of RFC 4330, section 3, so times from
1968 to 2104 convert correctly. The round trip is the local time from
submitting the request to receiving the reply, less the server's processing
time; a negative round trip or one above the configured maximum is refused.
The client takes UTC at the reply's arrival to be the server transmit time
plus half the round trip, and records it with the caller's monotonic clock
reading at that arrival. Submission takes the request time, so queueing in
the socket service adds to the round trip and to the uncertainty.

`sunstone_sntp_rtc_request` feeds that time to the RTC service without changing
the RTC driver. It advances the time by the caller's monotonic clock to the
current instant and fills an `RTC_REQUEST_SET` for the current UTC second: day
1 is 1970-01-01 and the hour, minute and second are packed as the RTC service
expects. A registered RTC client submits it with `rtc_service_submit`. The
request refuses a clock reading earlier than the reply and days after the
RTC's limit of 65535. Clock drift since the reply, the dropped fraction of a
second and the RTC service latency add to the error.

No image yet runs both the radio network and the RTC service, so no image calls
the client. `radio-network-model` compiles it for AArch64.

no host check builds a host fixture with
address and undefined-behavior sanitizers against scripted socket replies,
and compiles the client freestanding for the board CPU. It checks reply
validation in both eras and every refusal above. It also checks RTC requests at midnight, at
the last admitted day and past it, the ignored datagrams, a resend with a
fresh nonce, a late reply that is still valid, and that each failure closes an
open socket. A host run of the client with the actual socket service,
FreeRTOS+TCP and DNS over the SDIO model also passed (see
[the evidence file](evidence/radio-network.jsonl)); it has no retained check.
The emulator has no real network, so physical time accuracy remains
unqualified.
