# BR/EDR L2CAP basic-mode channels

The Logical Link Control and Adaptation Protocol (L2CAP) worker in
[drivers/bluetooth/bt_l2cap.c](../drivers/bluetooth/bt_l2cap.c) (interface in
[include/bt_l2cap.h](../include/bt_l2cap.h)) multiplexes multiple logical
channels over a single Bluetooth Classic Asynchronous Connection-Less (ACL)
link. It opens and configures Basic-mode channels in both directions,
fragments outgoing service data units (SDUs) to the controller's ACL buffer
limit, reassembles incoming ACL fragments, and holds completed packets until
upper protocol layers (such as Service Discovery Protocol, SDP, Radio Frequency
Communication, RFCOMM, Human Interface Device, HID, Audio/Video Distribution
Transport Protocol, AVDTP, and Audio/Video Control Transport Protocol, AVCTP)
release them.

One serialized task exclusively owns L2CAP and the underlying ACL, Host
Controller Interface (HCI), and Universal Asynchronous Receiver-Transmitter
(UART) workers. All lower firmware, clock, pin, and UART generation prerequisites
remain those of the lower workers.

## Channel admission includes an explicit security policy

Callers open an outbound channel with `bt_l2cap_open` (or
`bt_l2cap_open_with_mtu` to choose a per-channel receive Maximum Transmission
Unit, MTU), specifying an ACL link generation and a Protocol/Service
Multiplexer (PSM) number that identifies the upper protocol (for example PSM 1
for SDP or PSM 3 for RFCOMM). Incoming peer Connection Requests invoke the same
`authorize(context, link, psm, incoming)` callback supplied at `bt_l2cap_init`.
The callback returns `1` to permit the PSM on the link's current security
state, `0` for an unsupported PSM, or a negative value to refuse for
insufficient security.

Successful Connection Responses pair a local Channel Identifier (CID) with the
peer's remote CID. Both directions then complete Configuration before the
channel enters `BT_L2CAP_OPEN`. The local receive MTU advertises the largest
payload this host will accept, and the peer's advertised receive MTU bounds
outgoing sends. A positive peer Configuration Response must finish entering the
UART before that direction counts as configured.

`bt_l2cap` implements Basic Mode MTU negotiation, the default infinite flush
timeout, and explicit Basic Mode inside the Retransmission and Flow Control
option. Unknown mandatory options receive a negative Configuration Response
echoing their bytes when they fit, unknown hint options are ignored, and
unsupported combinations or oversized option lists receive a generic refusal.
Continued Configuration Requests accumulate into a fixed 64-byte option buffer.
At most two adjusted-MTU retries are permitted after unacceptable parameters
before requesting channel disconnection.

Closing a channel (`bt_l2cap_close`) stops new sends while letting any
already-started outgoing L2CAP packet finish its remaining ACL fragments on a
live link so framing stays intact for sibling channels. Its backing stays owned
until every fragment retires.

## Protocol timers and caller deadlines preserve separate ownership

Two standard L2CAP signalling timers run per channel (Bluetooth Core 5.4 Vol 3
Part A §§6.2.1 and 6.2.2).

- **Response Timeout (`RTX`, 1 to 60 s).** Starts once a signalling request
  finishes entering the UART.
- **Extended Response Timeout (`ERTX`, 60 to 300 s).** Replaces `RTX` on the
  first matching Pending Connection Response, keeping the original `ERTX`
  deadline across repeated Pending responses.

Because the infinite-flush profile directs the controller to keep transmitting
until delivery or link loss, `bt_l2cap` performs zero L2CAP-level
retransmissions (matching Core §6.2).

Local open and close calls carry an independent caller deadline alongside `RTX`
and `ERTX`. Incoming channel setup uses an `ERTX`-duration bound. Caller
expiry, `RTX` expiry, and `ERTX` expiry record distinct `enum
bt_l2cap_channel_result` reasons and move the channel to
`BT_L2CAP_QUARANTINED`, blocking further application traffic while keeping
unresolved signalling identities and packet backing pinned.

Each signalling packet carries an `ERTX`-duration transport bound, and partial
receive reassembly uses an `RTX`-duration bound. A protocol timer expiry never
frees a controller-owned fragment or returns its ACL credit. Transport deadline
expiry faults `bt_l2cap` and retains all ownership.

While a local ACL `Disconnect` is pending, the worker discards incoming frames
on that link, frees their H4 slots, and drops partial reassembly. Once
`Disconnection Complete` arrives, quarantined channels transition to
`BT_L2CAP_CLOSED`.

## A peer that breaks the protocol loses its own link

Malformed signalling, impossible ACL fragment order or lengths, or unfinished
reassembly past `RTX` represent faults of one remote peer. `bt_l2cap` marks
that link broken (`bt_l2cap_link_broken`), quarantines its channels, and
discards further traffic on that link while leaving other links unaffected so
the owner can disconnect the offending peer. Invalid HCI flags, unknown
handles, or internal accounting errors still fault the L2CAP worker itself.

## Confirmed closure permits host storage reuse with fresh wire identities

`bt_l2cap_open` returns an opaque 64-bit `channel` generation that appears on
every received Protocol Data Unit (PDU) and prevents stale handles from
touching reused channel slots. Local and remote wire CIDs remain inspectable on `struct
bt_l2cap_channel`.

Confirmed connection refusal, matched Disconnection exchange, or confirmed ACL
closure transitions a channel to `BT_L2CAP_CLOSED`. Calling
`bt_l2cap_release_channel` frees the host slot only after every receive and
transmit buffer for that channel is released and no partial reassembly remains
on the link. Reclaimed slots draw fresh monotonic wire CIDs from `0x0040`
through `0xffff` (`BT_L2CAP_DYNAMIC_CIDS = 65,472`, Core 5.4 Vol 3 Part A §2.1)
without reusing wire CIDs in the same lifetime.

Once every channel and PDU on a closed ACL link has been released, calling
`bt_l2cap_retire_link(l2cap, link)` resets that link's L2CAP signalling state
and invokes `bt_acl_retire` so the ACL slot can accept the peer's next
connection.

## Identifier rotation separates valid reuse from ambiguous replies

Local signalling requests cycle through identifiers `1` through `255` in order.
Reusing an identifier requires a full rotation, no active request or packet
carrying that identifier, and a distinct wire CID. Cancelling a request before
it reaches ACL leaves an unobserved hole and disables wraparound for that link
lifetime.

Each request records the ACL acquisition boundary when its last byte entered
the UART, and a reply is accepted only if its first ACL fragment was acquired
afterward with matching link generation, reply code, and endpoints. Because
Core §4.3 allows invalid CIDs on non-success Connection Responses, first-use
identifiers accept Pending or refusal without checking CIDs, whereas reused
identifiers treat such replies and CID-less Command Rejects as ambiguous and
mark the link broken.

Each `struct bt_l2cap_link` caches the peer's latest `BT_L2CAP_RECENT_REQUESTS`
(8) requests and their responses so an exact peer retry receives the saved
response without duplicating channel creation or configuration. Cache entries
live independently of reusable channel slots and keep associated channel slots
pinned until lower transmit ownership ends.

## Bounds are part of the public contract

| Resource | Implemented bound |
| --- | --- |
| Concurrent channel records | Application-declared, reusable after confirmed closure and backing release |
| Wire CIDs | 65,472 (`0x0040` through `0xffff`), allocated monotonically |
| Data receive MTU | Configurable 48 to 1,024 bytes (`BT_L2CAP_MTU`), default 672 |
| Signalling receive MTU | 64 bytes (`BT_L2CAP_SIGNAL_MTU`) |
| Outgoing signalling commands | At most 48 bytes, fitting every peer's mandatory minimum |
| Configuration option accumulation | 64 bytes per channel |
| Transmit and receive PDU pools | Built-in 8 buffers (`BT_L2CAP_PDUS`) each way, with optional caller-supplied TX pool via `bt_l2cap_init_with_tx` |
| Outstanding ACL fragments | 16 descriptors (`BT_ACL_TX_SLOTS`) |
| Cached peer requests | Latest 8 per declared ACL link |
| Local signalling identifiers | 1 through 255 with full-rotation checks |
| RTX and ERTX | 1 to 60 s and 60 to 300 s |
| Local L2CAP retransmissions | Zero under the infinite-flush profile |

Local channel or identifier exhaustion returns `BT_L2CAP_EXHAUSTED` (`-2`).
Temporary PDU pool pressure applies backpressure. `bt_l2cap_init_bootstrap`
supports configured incoming handoff where H4 already holds staged bytes from
before L2CAP construction.

Signalling packets have their entire command-length structure validated before
processing the first command, handling at most one command per step. Identifier
`0` is ignored. Echo requests (empty reply when payload exceeds 44 bytes) and
Information requests (reporting fixed-channel discovery for BR/EDR signalling
only) receive bounded replies.

## ACL fragmentation keeps controller credits separate

`bt_l2cap_send` copies one complete Basic-mode SDU into a TX PDU buffer,
prepends the four-byte length and destination CID header, and submits
contiguous ACL fragments bounded by the controller's ACL MTU. A 16-entry
fragment ledger maps each ACL packet serial back to its parent L2CAP PDU. Only
`bt_acl` returns controller credits, and an L2CAP send reaches
`BT_L2CAP_COMPLETED` only when all of its fragments retire their credits.

Incoming ACL fragments require matching link generation, point-to-point flags,
and valid start (`PB = 2`) or continuation (`PB = 1`) flags, supporting a
four-byte L2CAP header split across fragments down to a one-byte first
fragment. Completed application PDUs stay in receive slots (four-byte header
followed by payload at `bytes + 4`) until `bt_l2cap_release_receive`. Non-ACL
HCI records (security, Synchronous Connection-Oriented, SCO, and Isochronous,
ISO) remain independently accessible via `bt_l2cap_other` and
`bt_l2cap_release_other`.

## Faults preserve backing and physical prerequisites

Each `bt_l2cap_step` runs one bounded lower step, processes at most one ACL
record and one signalling command, and admits at most one ACL fragment.
Malformed ownership, framing loss, transport deadline expiry, or lower faults
transition `bt_l2cap` to `BT_L2CAP_FAULT` and retain all buffers and serials
until external teardown.

Enhanced Retransmission Mode (ERTM), streaming mode, connectionless L2CAP, and
Bluetooth Low Energy (LE) credit-based channels remain outside this BR/EDR
Basic-mode worker (LE fixed channels run in `drivers/bluetooth/bt_le.c`). In the integrated OS, `bt_l2cap.c`
is board-tested beneath Classic HID, SPP, A2DP, AVRCP, and emulated HFP
([radio status](status/radio.md)), while physical Classic device
interoperability remains open.

## Sources and focused evidence

Protocol rules follow Bluetooth Core 5.4 Vol 3 Part A
([L2CAP specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host/logical-link-control-and-adaptation-protocol-specification.html))
sections 2.1, 4, 4.3 through 4.7, and 6.2.1 through 6.2.2. Linux
[orangepi revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f)
(`include/net/bluetooth/l2cap.h` and `net/bluetooth/l2cap_core.c`) supplies
independent wire layouts for host checks while runtime code is original C.

The host model in [checks/bt-l2cap-retry.c](../checks/bt-l2cap-retry.c) and
[checks/bt-l2cap-retry.py](../checks/bt-l2cap-retry.py) tests timer
transitions, caller expiry, credit retention, channel reuse, stale endpoint
rejection, and 255-identifier rotations under AddressSanitizer and
UndefinedBehaviorSanitizer, archiving outputs and AArch64 objects under
`~/.cache/sunstoneos/evidence/bluetooth-l2cap-retry-20261016/model/` (earlier
channel and fragmentation evidence sits in
`~/.cache/sunstoneos/evidence/bluetooth-l2cap-20261016/model2/`).
