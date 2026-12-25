# Bluetooth H4 transport and controller identification

SunstoneOS implements bounded Bluetooth H4 packet framing and Host Controller
Interface (HCI) initialization over the [A733 UART controller](uart.md) in
[drivers/bluetooth/bt_h4.c](../drivers/bluetooth/bt_h4.c) and
[drivers/bluetooth/bt_hci.c](../drivers/bluetooth/bt_hci.c). H4 is the standard
Bluetooth Universal Asynchronous Receiver-Transmitter (UART) framing layer that
places a one-byte packet indicator before each HCI packet so both sides can
find packet boundaries on a raw byte stream. This lower layer handles packet
framing, credit accounting, controller Reset and identification, and raw
command submission. Higher workers build Asynchronous Connection-Less (ACL)
links, Low Energy (LE) links, Synchronous Connection-Oriented (SCO) and
Enhanced SCO (eSCO) audio, pairing, and profiles on top of it. Board runs through the integrated OS qualify HCI
identification, LE, Classic profiles, and emulated headset audio
([radio status](status/radio.md)).

Beyond initialization, `bt_hci_request` accepts bounded post-identification
commands for Classic links (including Accept and Reject Connection Request,
which require Command Status followed by a separate Connection Complete owned
by the [ACL admission worker](bluetooth-incoming.md)), Classic inquiry and
Remote Name Request, LE scanning, legacy advertising, and LE connections.
Separate [configuration sequences](bluetooth-config.md) program event masks,
connection accept timeouts, synchronous audio flow control, and page scan
before ACL admission.

## The worker requires a live radio and UART generation

[include/bt_h4.h](../include/bt_h4.h) defines transport storage and ownership,
and [include/bt_hci.h](../include/bt_hci.h) defines the controller worker. One
serialized task owns the worker and UART1 (`0x02501000`) throughout its
lifetime. The caller supplies completed radio firmware and UART generation
identifiers, a verified baud rate, and a `current` callback that confirms those
resources remain owned and unchanged before every transport step.

Admission requires UART1 configured for eight data bits, no parity, one stop
bit (8N1), a 256-byte first-in, first-out (FIFO) buffer, and automatic Request
to Send and Clear to Send (RTS/CTS) flow control, with `actual_baud` matching
the binding. The AIC8800D80 vendor default is 1,500,000 baud, while SunstoneOS
OS images configure 3,125,000 baud by default through the SDIO firmware mode
record ([bluetooth-bringup.md](designs/bluetooth-bringup.md)). The binding
provider must supply a freshly opened transport with no stale receive bytes or
earlier HCI owner.

`bt_h4` creates no FreeRTOS task and supports two scheduling modes.

- **Task-polled mode (default).** Each `bt_h4_step` calls `a733_uart_exchange`
  for up to `budget` bytes (1 through 64) with the UART1 Generic Interrupt
  Controller (GIC) interrupt masked. Host unit tests use this mode.
- **Deferred interrupt mode.** Calling `bt_h4_irq_enable` immediately after
  initialization (before any frame or command and before unmasking GIC `INTID
  35`) switches `bt_h4_step` to `a733_uart_interrupt_rx_first`. A mask-only
  interrupt service routine (ISR) masks `INTID 35` and wakes the owner task,
  which classifies the UART interrupt cause, drains up to one 256-byte FIFO per
  wake, parses in `budget`-byte slices, and rearms the GIC line only when
  `bt_h4_irq_ready` returns `1`. The integrated OS radio owner in
  [apps/os/bluetooth.c](../apps/os/bluetooth.c) uses this mode
  ([bluetooth-uart-events.md](designs/bluetooth-uart-events.md)).

The [radio bootstrap](radio.md) uploads Bluetooth patch data over Secure
Digital Input Output (SDIO) before the HCI host opens UART1. HCI Reset
initializes the running controller software and does not replace firmware
upload. Radio wake pins, pin and clock leases, and shared Wi-Fi ownership are
managed by the radio owner.

## Packet storage remains owned until explicit release

The [Bluetooth UART transport specification][h4-spec] defines five one-byte H4
indicators. Value `1` marks host-to-controller commands, `2` marks ACL data,
`3` marks synchronous (SCO/eSCO) data, `4` marks controller-to-host events, and
`5` marks isochronous (ISO) data.

The receiver accepts event, ACL, SCO, and ISO packets. It records the H4 type
separately and stores the HCI header and payload unchanged. Fixed HCI header
lengths are 2 bytes for events, 3 bytes for SCO, and 4 bytes for ACL and ISO.
ISO payload length occupies the low 14 bits of its two-byte length field. The
[pinned Linux wire definitions][wire] supply the reference structures checked
by the host model.

The caller provides at least `BT_HCI_BOOT_RX_RECORDS` (2) disjoint receive
record slots at `bt_hci_init`, each with capacity between `BT_H4_EVENT_BYTES`
(257 bytes, the largest HCI event) and `BT_H4_MAX_PACKET` (65,539 bytes, a
4-byte ACL header plus 65,535 payload bytes). After identification completes,
the owner can call `bt_hci_use_receive` at an idle boundary to install a larger
pool sized by `bt_hci_receive_capacity` while preserving UART ownership and
record serial numbers. The OS radio owner installs 22 receive slots after
identification so one 64-byte parse batch can never exhaust record slots even
with back-to-back minimum-length three-byte events. Declaring a smaller slot
capacity enforces a local packet ceiling, and an oversized incoming packet
faults the transport before writing past the slot. Accepting SCO or ISO bytes
into storage does not negotiate those transports on its own.

Receive and transmit rules differ slightly between polled and deferred modes.

- **Polled mode.** Each `bt_h4_step` performs an RX-only exchange of up to
  `budget` bytes (1 through 64) and advances the parser by up to `budget` bytes.
  A separate TX-only exchange runs only when the RX read came up short (proving
  the receive FIFO was empty) and no staged, partial, or unprocessed complete
  record remains. Application-owned (`BT_H4_OWNED`) records allow transmission
  when another free slot permits observing the FIFO.
- **Deferred interrupt mode.** Each pass drains up to 256 bytes from the RX
  FIFO and parses in `budget`-byte slices. HCI commands still wait for an empty
  RX FIFO (`a733_uart_rx_empty`) and clear staging before transmission. ACL and
  SCO data packets (`bt_h4_acl` and `bt_h4_sco`) write up to 256 bytes directly
  into UART1's independent transmit FIFO after RX parsing, then wait for
  Transmitter Holding Register Empty (THRE) interrupts to send remaining chunks
  so full-duplex streaming never stalls behind incoming data.

A partial packet keeps its record slot and frame deadline across steps. Every
completed record carries a unique monotonic `serial`, and `bt_h4_release`
requires that exact serial so stale releases cannot free a reused slot.

Unsolicited events and ACL, SCO, or ISO packets transition from `BT_H4_COMPLETE`
to `BT_H4_OWNED` for upper owners to inspect via `bt_hci_next` and release via
`bt_hci_release`. When every receive slot is occupied, staged bytes stay intact
and UART FIFO reads pause. Automatic RTS/CTS provides hardware backpressure,
while prompt consumption prevents command timeouts or audio drops.

UART line errors, invalid H4 packet indicators, lengths exceeding slot
capacity, partial-frame or transmit timeouts, lost binding authority, or
uncertain UART transfers transition the transport to `BT_H4_FAULT` with a
specific `enum bt_h4_fault` reason. The parser never scans payload bytes to
resynchronize after framing errors. All slots, partial cursors, and pending
transmit state remain inspectable after a fault, further UART access stops, and
`bt_h4_release` returns `-1`. External teardown and restart must close UART1
before starting a new transport lifetime.

## Command credits and completion have separate meanings

The [HCI functional specification][hci-spec] separates Command Complete
(`0x0e`) from Command Status (`0x0f`). Command Status confirms that the
controller accepted an asynchronous command (such as Create Connection) without
finishing the operation. Both events carry `Num_HCI_Command_Packets`, updating
the host's command credit count. Opcode `0x0000` delivers a standalone credit
update without completing any command.

Initialization sends one command at a time, beginning with one credit. Queuing
a command consumes one credit and copies its parameters (up to 255 bytes) into
`bt_h4.tx`. A matching successful Command Status marks `command_accepted` and
keeps waiting. Only a matching successful Command Complete with the exact
expected return length advances the initialization stage.

`bt_hci_init` runs six commands once per controller lifetime.

| Command | Opcode | Successful return bytes, including status | Retained result |
| --- | --- | --- | --- |
| Reset | `0x0c03` | 1 | Reset completion bit |
| Read Local Version Information | `0x1001` | 9 | HCI and Link Manager Protocol (LMP) versions, revisions, and manufacturer |
| Read Local Supported Commands | `0x1002` | 65 | 64-byte command bitmap |
| Read Local Supported Features | `0x1003` | 9 | 8-byte feature bitmap |
| Read Buffer Size | `0x1005` | 8 | Classic ACL and synchronous packet lengths and counts |
| Read BD_ADDR | `0x1009` | 7 | 6-byte controller Bluetooth address |

The same six queries appear in the Linux [controller initialization source][init].
Any refused or unsupported initialization query faults `bt_hci` and retains the
offending record in `fault_record`. Reaching `BT_HCI_IDENTIFIED` proves all six
commands succeeded and populates `bt_hci.identity`. It establishes no links,
security keys, or audio paths.

Every UART receive batch is stamped with the `command_tag` active when those
bytes were read from the FIFO, and packets keep that tag through staging and
assembly. Bytes already read before a command was sent cannot satisfy that
later command simply because dispatch ran later. Because UART FIFO reads have
no hardware arrival timestamps, bytes arriving between an empty-FIFO check and
command transmission cannot be ordered by tag alone, so admission requires a
fresh controller with no inherited pending commands and unique initialization
opcodes.

Stale or mismatched command events remain `BT_H4_OWNED` for upper consumers and
neither complete the active command nor alter its credits. Valid opcode-zero
events update `credits` and are released immediately. A Command Complete with
zero credits still finishes its command while holding the next command until
credits arrive or the deadline expires. When a Classic security reply answers a
controller request (such as Link Key Request Reply) while an earlier command is
waiting, `bt_hci_security_request` permits sending the reply alongside the
waiting command if credits allow (`bt_hci_answers`), matching Core 5.4 Vol 4
Part E §4.4.

Disconnection Complete (`0x05`) is validated for length and handle range and
retained as `BT_H4_OWNED` for the link owner (`bt_acl` or `bt_le`) to correlate
handles and run teardown. Hardware Error (`0x10`), malformed command events,
and failed initialization commands retain the record and fault `bt_hci`.

## Evidence covers transport composition

The [focused runner](../checks/bt-hci.py) extracts wire structures from the
pinned Linux header into an external evidence directory and drives the real
`a733_uart.c`, `bt_h4.c`, and `bt_hci.c` code under AddressSanitizer and
UndefinedBehaviorSanitizer. It verifies fragmentation, command credits, Status
versus Complete ordering, stale replies, retained data records, pool
backpressure, generation loss, timeouts, uncertain writes, and receive-drain
ordering, and compiles the runtime sources as freestanding AArch64 C. Deferred
interrupt mode is tested separately by [checks/event-uart-h4.py](../checks/event-uart-h4.py).

`bt_h4.c` and `bt_hci.c` are original Apache-2.0 implementations of the
Bluetooth Core wire formats. Linux provides reference wire layouts only for the
host model check, with no Linux function bodies copied into runtime code.
External reference sources keep their original Linux notices.

Focused HCI composition evidence is stored under
`~/.cache/sunstoneos/evidence/bluetooth-hci-20261016/`. Host checks establish
software framing and state-machine correctness, while board runs in
[docs/evidence/radio.jsonl](evidence/radio.jsonl) qualify physical UART1 H4
identification, LE, Classic links, and emulated HFP audio on the AIC8800D80.
Higher layers live in the [ACL worker](bluetooth-acl.md),
[LE application interface](designs/bluetooth-le-api.md),
[Classic application interface](designs/bluetooth-classic-api.md), and
[headset audio transport](bluetooth-audio.md). Isochronous (ISO) channel
support remains unimplemented.

[h4-spec]: https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/uart-transport-layer.html
[hci-spec]: https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-60/out/en/host-controller-interface/host-controller-interface-functional-specification.html
[wire]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/include/net/bluetooth/hci.h
[init]: https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/net/bluetooth/hci_sync.c
