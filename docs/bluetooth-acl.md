# Bluetooth ACL credits and BR/EDR links

The Asynchronous Connection-Less (ACL) link worker in
[drivers/bluetooth/bt_acl.c](../drivers/bluetooth/bt_acl.c) (public interface in
[include/bt_acl.h](../include/bt_acl.h)) manages Bluetooth Classic (Basic Rate
and Enhanced Data Rate, BR/EDR) baseband connections, [incoming peer
admission](bluetooth-incoming.md), disconnection, controller transmit credits,
and raw ACL fragment transmission over the [Host Controller Interface (HCI)
worker](bluetooth-hci.md). ACL carries asynchronous packets between the host
and the Bluetooth controller. Callers pass already-fragmented HCI ACL payloads,
while the [Logical Link Control and Adaptation Protocol (L2CAP)
worker](bluetooth-l2cap.md) handles packet framing, segmentation, and
reassembly on top of ACL.

One serialized task owns the ACL, HCI, and Universal Asynchronous
Receiver-Transmitter (UART) workers. In the integrated OS, the radio owner task
drives ACL using deferred UART1 interrupts
([bluetooth-uart-events.md](designs/bluetooth-uart-events.md)). Host unit
models also exercise ACL in task-polled mode with UART interrupts masked.

## A controller generation owns its links and buffers

`bt_acl_init` requires an identified HCI worker (`BT_HCI_IDENTIFIED`) with no
earlier external command or ACL owner. Ordinary initialization requires empty
H4 receive storage, while [completed incoming controller
configuration](bluetooth-config.md) allows retained receive records and partial
frames to pass intact into the ACL owner. The controller's reported features
and command bitmap must include BR/EDR, `Create Connection`, and `Disconnect`.
`Read Buffer Size` sets the maximum ACL fragment length (`mtu`) and total
host-to-controller packet credits (`capacity`) under packet-based flow control.

Other protocol owners on the same controller integrate through explicit
registration callbacks so buffer and event ownership stay unified.

- **Security owner (`bt_acl_security_register`).** Receives pairing and
  encryption HCI events before general classification.
- **Synchronous audio owner (`bt_acl_synchronous_register`).** Shares
  unmaskable events (`Number Of Completed Packets` and `Disconnection Complete`)
  using the controller's separate Synchronous Connection-Oriented (SCO) and
  Enhanced SCO (eSCO) buffer pool.
- **Bluetooth Low Energy (LE) host (`bt_acl_le_register`).** Inspects each
  incoming record first when the controller supplies dedicated LE ACL buffers.

The underlying H4 binding validates firmware bootstrap completion, UART baud
rate, and unchanged firmware and UART generations on every step. After a fault,
external teardown must close UART1 and restart the controller before reusing
backing storage.

The caller provides `struct bt_acl_link` storage and its `link_count`. Combined
ACL and synchronous link reservations fit within the 3,840 usable HCI handles
(`BT_CLASSIC_HANDLES = 0x0f00`, Bluetooth Core 5.4 Vol 4 Part E §5.4.2). A
failed attempt keeps its slot so callers can inspect its address and status.
If an attempt closed before the controller assigned a handle (for example after
a refused `Create Connection` or page timeout), the same peer may reclaim that
slot under a fresh generation on the next `bt_acl_connect` or `bt_acl_listen`.

Once a link receives a controller handle, its slot, address, and handle stay
quarantined until the link closes and the caller explicitly calls
`bt_acl_retire(acl, link_generation)` after retiring upper owners
(`bt_sco_retire`, `bt_security_detach`, and `bt_l2cap_retire_link`) and
releasing all packet results for that link. Quarantine prevents late credit
events from attaching to a reused handle. If a duplicate handle arrives before
retirement, ACL faults immediately.

`BT_ACL_TX_SLOTS` (16) packet descriptors hold immutable borrowed payloads until
the caller releases each terminal descriptor serial via `bt_acl_release`. All
payloads, link arrays, H4 buffers, and output pointers must reside in disjoint
memory. Callers may inspect public fields and must treat them as read-only.

## Command acceptance and link completion are separate

`bt_acl_connect` sends `Create Connection` (`0x0405`) with the peer address,
page-scan mode, clock offset, and a packet-type mask computed from `Read Local
Supported Features`. Basic Rate enables `DM1` and `DH1`, adding `DM3`/`DH3` and
`DM5`/`DH5` when supported, and enables 2M/3M Enhanced Data Rate 3-slot and
5-slot packet types whenever the controller advertises them (Core 5.4 Vol 4
Part E §7.1.5, [HCI specification][hci-packet-types], [LMP
features][lmp-features]).

[hci-packet-types]: https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html
[lmp-features]: https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/br-edr-controller/link-manager-protocol-specification.html

HCI reserves one command credit before transmission. A matching `Command
Status` frees the command slot while the link remains `BT_ACL_CONNECTING`.
Only a successful `Connection Complete` (`0x03`) with the expected peer
address, ACL link type, and unused handle transitions the link to
`BT_ACL_CONNECTED`. The event's `encryption` field is recorded as an
observation and does not establish authentication or service authorization.

`bt_acl_disconnect` sends `Disconnect` (`0x0406`) with reason `0x13` (remote
user terminated connection). `bt_acl_cancel` cancels an open outbound attempt
with `Create Connection Cancel` (`0x0408`). A successful `Command Status` holds
the link in `BT_ACL_DISCONNECTING` or `BT_ACL_CANCELLING` until the matching
terminal event arrives. `bt_acl_close_admission` and `bt_acl_stop` drive
orderly shutdown across all links, and `bt_acl_quiescent` reports `1` once
every link and transmit descriptor is terminal.

Outbound attempts, cancellations, and disconnects share the serialized HCI
command slot while existing connected links keep transmitting ACL frames. A
local disconnect waits until any partially emitted ACL frame finishes entering
the UART so H4 framing stays intact. If a remote disconnect arrives mid-frame,
the remaining frame bytes finish entering the UART and the descriptor retires
as `BT_ACL_FLUSHED`.

## Credits release controller capacity without claiming remote delivery

Each accepted `bt_acl_submit` fragment (boundary flag `PB = 1` continuation or
`PB = 2` start, unicast only) reserves one controller ACL credit and borrows
the caller's buffer. The descriptor reaches `BT_ACL_SENT` once its five-byte H4
and ACL header plus payload enter the UART transmit FIFO.

When `Number Of Completed Packets` (`0x13`) arrives, `bt_acl` validates the
entire event before changing state. Every listed handle must belong to a live
ACL or registered synchronous link, appear at most once per event, and report
no more completions than that link has in `BT_ACL_SENT`. Valid counts retire
the oldest `BT_ACL_SENT` descriptors as `BT_ACL_CREDIT_RETIRED` and return
credits. Credit retirement indicates controller buffer release, while remote
application delivery requires an upper-layer acknowledgement.

On a matched `Disconnection Complete` (`0x05`), controller capacity held by
`BT_ACL_SENT` packets for that handle returns to `credits` (Core 5.4 Vol 4 Part
E §4.1), marking those descriptors `BT_ACL_FLUSHED` and any unsent queued
fragments `BT_ACL_NOT_SENT`. Late credit counts for closed or unknown handles
fault the worker.

Because `Flush Occurred` (`0x11`) carries no packet count, it returns zero
credits. In-flight packets are marked `uncertain`, queued fragments become
`BT_ACL_NOT_SENT`, and further `bt_acl_submit` calls on that link are refused.
Later `Number Of Completed Packets` events may still retire credits, while
closing the link ends the flushed state.

## Faults preserve every unresolved owner

Callers provide absolute microsecond deadlines for link operations and packet
submissions (including credit retirement). Each `bt_acl_step` selects the
earliest active deadline, runs one bounded HCI step (byte budget 1 through 64),
classifies at most one retained record, and admits at most one command or
frame.

Malformed credit counts, unexpected successful connections, serial exhaustion,
framing loss, backward clocks, lost bindings, or expired deadlines transition
`bt_acl` to `BT_ACL_FAULT` and record `fault_stage` and `fault_record`. All
link records, packet descriptors, borrowed pointers, and receive slots stay
pinned until external recovery closes the port.

`bt_acl` validates and releases unconsumed informational events (Role Change,
Mode Change, Max Slots Change, Packet Type Changed, Page Scan Repetition Mode
Change, Read Remote Version and Extended Features Complete, Sniff Subrating,
Link Supervision Timeout Changed, Remote Host Supported Features, and vendor
events), unmatched command events, unclaimed remote features, failed
completions without an attempt, and unanswered connection requests. In
measurement builds (`SUNSTONE_A733_BLUETOOTH_MEASURE`), `bt_acl_diag_poll` also
collects non-fatal read-only link quality, Received Signal Strength Indicator
(RSSI), and packet-type diagnostics into `bt_acl.diag`. Malformed known events
and unexpected successful synchronous connections fault the worker.

Classified ACL data, SCO, Isochronous (ISO), and unknown events remain in H4
receive slots and are exposed through `bt_acl_receive` and freed with
`bt_acl_receive_release`. Full slots apply hardware Request to Send and Clear
to Send (RTS/CTS) backpressure.

## Source and validation boundaries

Wire layouts follow Bluetooth Core 5.4 Vol 4 Part E sections 4.1, 7.1.5, 7.1.6,
7.7.3, 7.7.5, 7.7.17, and 7.7.19 ([HCI
specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html),
[UART transport
specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/uart-transport-layer.html),
and [Core 5.2 Vol 4 Part E page 1882](https://community.renesas.com/cfs-file/__key/communityserver-discussions-components-files/297/Core_5F00_v5.2.pdf)).

Linux revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` of
[linux-orangepi](https://github.com/orangepi-xunlong/linux-orangepi) provides
reference structures (`include/net/bluetooth/hci.h`) and event-handling
comparisons (`net/bluetooth/hci_event.c`) for host checks, while runtime code
is original Apache-2.0 C.

The host model in [checks/bt-acl.c](../checks/bt-acl.c) and
[checks/bt-acl.py](../checks/bt-acl.py) tests the production UART, H4, HCI, and
ACL code under AddressSanitizer and UndefinedBehaviorSanitizer across
multi-handle credit scheduling, disconnection flush, partial-frame completion,
atomic malformed counts, flush uncertainty, deadlines, handle quarantine, and
AArch64 compilation, archiving outputs under
`~/.cache/sunstoneos/evidence/bluetooth-acl-20261016/model/`. On the board,
`bt_acl.c` runs inside the integrated OS for Classic HID, SPP, A2DP, AVRCP, and
emulated HFP fixtures ([radio status](status/radio.md)), while physical Classic
peripherals and headsets remain open for hardware interoperability qualification.
