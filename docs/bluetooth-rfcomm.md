# RFCOMM serial channels over native Bluetooth

Radio Frequency Communication (RFCOMM) emulates an RS-232 serial stream over
Bluetooth Classic by multiplexing Data Link Connections (DLCs) on top of a
Logical Link Control and Adaptation Protocol (L2CAP) channel (Protocol/Service
Multiplexer, PSM 3). The worker in
[drivers/bluetooth/bt_rfcomm.c](../drivers/bluetooth/bt_rfcomm.c) (interface in
[include/bt_rfcomm.h](../include/bt_rfcomm.h)) implements one credit-based
serial DLC per L2CAP session in either connection direction. Serial Port
Profile (SPP) and the Hands-Free Profile (HFP) Audio Gateway AT control channel
both run over this worker.

## Admission binds the service and transport

Before initializing L2CAP, the caller initializes `struct bt_rfcomm_registry`
with `bt_rfcomm_registry_init` (supplying mandatory `authorize_psm` and
`authorize_service` callbacks plus a session pointer array) and installs
`bt_rfcomm_admit` as the L2CAP authorization callback. The registry reserves at
most one PSM 3 multiplexer per Asynchronous Connection-Less (ACL) link,
excluding simultaneous duplicate multiplexers while delegating every other PSM
unchanged to `authorize_psm` (so Service Discovery Protocol, SDP, or an
[SDP server](bluetooth-sdp-server.md) can share the same ACL link).

One serialized task owns the registry, RFCOMM sessions, and lower workers. The
registry and its callback context must outlive L2CAP, and all sessions, buffers,
and lower objects must occupy disjoint memory. A fault retains the session's
registry slot until confirmed channel closure and explicit `bt_rfcomm_release`.

- **Outbound sessions (`bt_rfcomm_begin`, `bt_rfcomm_begin_with_receive`,
  `bt_rfcomm_begin_with_buffers`).** Take a `BT_SDP_COMPLETE` discovery result
  on the target ACL link and copy its advertised service universally unique
  identifier (UUID) and server channel (1 through 30, with PSM 3 or omitted
  default PSM), allowing the SDP client to be released immediately.
  `bt_rfcomm_begin_with_receive` and `bt_rfcomm_begin_with_buffers` accept a
  per-channel Basic L2CAP receive Maximum Transmission Unit (MTU) and optional
  caller-supplied receive and transmit buffer arrays for higher throughput (used by SPP in [apps/os/bluetooth-classic.c](../apps/os/bluetooth-classic.c)).
- **Incoming listeners (`bt_rfcomm_listen`).** Reserve a server channel (1
  through 30) on a connected, non-flushed ACL link matching a separately
  published SDP record. A listener can be reserved while `authorize_service`
  still returns `0` (before link encryption finishes) and waits without
  admitting traffic until `authorize_service` returns `1`. On incoming PSM 3,
  the registry records the exact next L2CAP channel generation so the listener
  adopts only that link, PSM, and generation.

`authorize_service(context, link, service_uuid, server_channel)` enforces
profile security policy before opening, sending, and stepping. Any revocation
faults the session before further lower steps while leaving already-submitted
L2CAP copies pinned until lower retirement.

## Setup and frame acceptance follow the negotiated mode

Outbound setup sends Set Asynchronous Balanced Mode (`SABM`) on multiplexer
channel 0, runs credit-mode Parameter Negotiation (`PN`), sends `SABM` on the
data DLC, and exchanges Modem Status Commands (`MSC`) in both directions.
Incoming setup answers with Unnumbered Acknowledgement (`UA`) for the
multiplexer `SABM`, replies to credit-mode `PN`, accepts the registered data
DLC's `SABM`, and completes `MSC` in both directions before entering
`BT_RFCOMM_OPEN`.

Every protocol step enforces acquisition ordering using the L2CAP timestamp and
record boundary captured when the previous request finished entering the
Universal Asynchronous Receiver-Transmitter (UART), so an earlier incoming
frame cannot satisfy a newly queued command.

Each RFCOMM frame travels in one L2CAP packet. The worker verifies address,
command/response direction bits, control opcode, one-byte or two-byte length,
and the 8-bit Frame Check Sequence (FCS) computed directly from the GSM 07.10
polynomial (covering address and control on Unnumbered Information with Header
check, UIH, data frames, and also covering length on control frames).

Both ends bound the negotiated maximum frame size `N1` (23 through
`BT_RFCOMM_MTU = 1,019` bytes) by the caller's payload limit and both L2CAP
direction MTUs. A UIH frame uses 4 header and FCS bytes up to 127 payload bytes
and 5 bytes above 127 (`SS_CLASSIC_RFCOMM_UIH_OVERHEAD`). With a 1,021-byte
controller ACL buffer, SPP can negotiate a 1,017-byte L2CAP MTU and
`N1 = 1,012` bytes so one RFCOMM frame fills one 3-DH5 packet cleanly. Only
credit-based flow control is admitted (legacy flow control reports
`BT_RFCOMM_UNSUPPORTED`). Extra DLCs receive Disconnected Mode (`DM`) while
keeping the active DLC open. `TEST` frames are echoed, Remote Port Negotiation
(`RPN`) reports fixed virtual settings (9,600 baud, 8N1, no flow control, with
no effect on physical UART1), Remote Line Status (`RLS`) is acknowledged and
retained, and unknown multiplexer commands receive Non-Supported Command
(`NSC`).

## Credits reserve buffers independently at each layer

Each receive slot (`struct bt_rfcomm_rx_slot`) holds one incoming data frame
and backs one RFCOMM receive credit. Generic sessions and HFP use the built-in
four-slot `default_receive` array (`BT_RFCOMM_DATA = 4`), while outbound SPP
supplies a larger receive array sized from the application's declared `events`
count (for example 32 slots in `bluetooth-check` case 4). `PN` grants up to 7
initial credits, and once open, standalone credit-grant UIH frames can grant up
to 255 credits each. When more than four slots exist, SPP opens the full window
after `PN` and coalesces replacement grants in quarter-window batches while
keeping at least half the window open at the peer.

A nonempty incoming UIH data frame spends one receive credit. Releasing the
received buffer via `bt_rfcomm_release_receive` frees the slot for a new credit
grant, tagged with the UART acceptance boundary so older frames cannot spend a
later grant. Credit-only UIH frames consume zero peer transmit credits and zero
receive slots. In measurement builds (`SUNSTONE_A733_BLUETOOTH_MEASURE`),
`receive_measurement` and `transmit_measurement` record frame counts, credit
grants, and zero-credit window durations.

Outbound data uses either the built-in four data slots (`BT_RFCOMM_DATA = 4`)
or caller-provided transmit slots (`transmit`, `transmit_count`), plus four
dedicated control slots (`BT_RFCOMM_CONTROL = 4`) for negotiation, replies, and
credit grants. `bt_rfcomm_send` spends one peer RFCOMM credit when L2CAP
accepts the copied frame. Controller ACL credits stay owned by ACL until
`Number Of Completed Packets` retires them, moving the transmit record to `BT_RFCOMM_RETIRED` (confirming local controller
buffer release, while remote application receipt requires an upper-layer
acknowledgement). Callers release terminal results explicitly with
`bt_rfcomm_release_result`.

## Deadlines bound waiting without releasing uncertain ownership

Control commands use a 20 s response timer, and data DLC `SABM` uses a 60 s
timer, both starting once the request enters the UART, with zero automatic
retries. An independent caller deadline bounds total opening time. Expiry
starts L2CAP teardown under a 20 s close bound, and unconfirmed closure retains
the session.

`bt_rfcomm_close` sends Disconnect (`DISC`), waits for `UA`, cancels unsent
queued data, stops issuing new receive credits, and keeps already-submitted
frames alive until L2CAP retires them before disconnecting the L2CAP channel.
Incoming data credited before the closing `UA` remains readable through
`BT_RFCOMM_CLOSED` until `bt_rfcomm_release`.

Each `bt_rfcomm_step` (or `bt_rfcomm_pump` inside the shared Classic owner)
examines at most one received frame and submits at most one new frame. In the
integrated OS, RFCOMM runs on the event-driven radio owner using deferred UART1
interrupts and sustained 201,021 B/s over encrypted SPP on the board
([bluetooth-classic-api.md](designs/bluetooth-classic-api.md#qualification)).

## Source provenance and focused validation

Runtime framing follows
[RFCOMM 1.2](https://www.bluetooth.org/docman/handlers/DownloadDoc.ashx?doc_id=263754)
sections 4 through 6,
[GSM 07.10 version 6.3](https://www.etsi.org/deliver/etsi_ts/101300_101399/101369/06.03.00_60/ts_101369v060300p.pdf)
sections 5.2, 5.4.3, and 5.4.6, and the
[RFCOMM 1.2 adoption errata](https://www.bluetooth.com/specifications/specs/rfcomm-1-2/).
Linux revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` supplies wire
constants and an FCS reference for external host checks, while runtime code is
original Apache-2.0 C.

Host models under AddressSanitizer and UndefinedBehaviorSanitizer verify
outbound setup, framing, credit accounting, data retention, close, session
collision, security revocation, malformed FCS, and deadlines
(`~/.cache/sunstoneos/evidence/bluetooth-rfcomm-20261016/model2/results.json`),
and incoming server behavior in `checks/bt-rfcomm-server.c`
(`~/.cache/sunstoneos/evidence/bluetooth-rfcomm-server-20261016/model/results.json`),
with AArch64 compilation verified for both. Board runs qualify encrypted SPP
and emulated HFP control over `bt_rfcomm.c` ([radio status](status/radio.md)),
while physical headset interoperability remains open.
