# USB keyboard and mouse input

Port 3-1 [delivered press and release events](status/usb.md) from a direct
keyboard and enumerated a keyboard through a hub. Input through the hub,
physical hotplug and electrical timing remain unverified. TinyUSB enumerates
the interfaces and runs interrupt transfers. The USB owner task decodes the
report descriptor and copies of completed reports.

The interface in `include/sunstone_usb_hid.h` accepts caller-owned state and a
synchronous event callback. The callback receives keyboard usages, button
changes, relative X/Y/wheel motion and interface attachment changes. Keyboard
usages are USB HID usage-page-7 numbers; modifiers use usages 224 through 231.
The decoder emits changes once and leaves key repeat to its consumer.
Attachment and detachment events carry capability bits for keyboard and pointer
input. The consumer must copy each event before returning and must report queue
overflow explicitly. Callbacks must not reenter the decoder.

## Report protocol and state ownership

Boot keyboards and three-byte boot mice work through their report descriptors.
TinyUSB must select Report protocol before mounting a boot-capable interface:
call `tuh_hid_set_default_protocol(HID_PROTOCOL_REPORT)` before enumeration.
TinyUSB's default Boot protocol would make a report-ID descriptor disagree with
the received bytes. A failed protocol change must prevent decoder admission.

TinyUSB assigns each HID interface a bus-wide instance number. The host
reserves one decoder record per shared non-control endpoint, up to 255
records because TinyUSB reserves instance 255 for failed lookups. The
default image has 255 records. Other classes share the endpoint pool.
The device descriptor parser and TinyUSB accept interface numbers 0 to 31.

Each mounted interface binds its USB address, TinyUSB instance and nonzero
attachment generation. The transport supplies a distinct generation when an
address or interface is reused. Reports and detach operations with another
generation are refused. A generation check supplements the transport's DMA
completion and session checks; it cannot establish hardware quiescence.

Parsing a report first computes its complete replacement state. Malformed or
short input publishes no events and preserves held keys and buttons. Keyboard
rollover reports also preserve state and return a separate result. Reports with
different IDs retain independent held states. The decoder publishes the union,
so releasing one report ID cannot release a key still held by another.
Detachment releases every held key and button before publishing the detach
event. The decoder retains the parsed layout and owns its receive buffer.

## Report descriptors size decoder storage

The parser supports short HID items, global Push/Pop, nested
collections, report IDs, explicit usage lists and usage ranges. Keyboard arrays
and variable bitmaps are supported, including modifier bits and bitmap reports
that represent many simultaneously held keys. Mouse input supports variable
buttons and signed relative X, Y and wheel fields, including packed 12-bit axes.
The parser skips fields in other application collections while preserving their
input offsets and report IDs.

The decoder allocates report records, input fields, explicit usages and
temporary parser stacks as it reads the descriptor. It derives the receive
buffer from the longest input report, including the report-ID byte when
present. TinyUSB fetches the descriptor length declared by the interface and
requires that length in the completed transfer. Its enumeration buffer and the
xHCI bounce extent bound the descriptor and report transfers respectively.
A report that exceeds the admitted transfer size prevents the decoder from
mounting that interface.

Each field has at most 32 bits per element. The event interface represents
keys through usage 255 and up to 32 mouse buttons. Consumer controls,
horizontal pan, absolute pointers, LEDs and output reports have no event API.
The parser rejects long items, usage delimiters and mouse arrays.
After attachment, report decoding uses the allocated state without allocating.
The host revokes the controller's bounced transfer destinations before
releasing the report buffer on detach.

## Host evidence

The generic host check runs the TinyUSB class, descriptor decoder and xHCI
driver against a controller model. It receives an ordinary keyboard report and
a 67-byte report described by a descriptor over 1 KiB with nine report IDs.
That descriptor contains more than 48 fields, 33 explicit usages in one
input item, nested collections and five consecutive global Push items.
The ledger check exercises allocation and initialization failures and verifies
that the class unmount callback preserves the report buffer until device close.

Public Wireshark recordings supply independent descriptor and traffic evidence:

| Recording | Descriptor | Captured reports | Decoder result |
| --- | --- | --- | --- |
| Microsoft keyboard | Packet 20, 60 bytes | 211 | 18 key changes and attachment/detachment |
| Logitech receiver keyboard | Packet 22, 59 bytes | 106 idle reports | Attachment/detachment; no captured key press |
| Logitech receiver mouse | Packet 29, 148 bytes | 128 | 128 motion events and attachment/detachment |

The replay check extracts descriptors by pairing USB control requests and
completions. It compares every resulting event with a separate decoder of the
recorded fixed report layouts. The receiver mouse uses report ID 2 and packed
12-bit signed axes. Raw captures and extracted fixtures remain outside tracked
source. [The source record](usb-hid-sources.json) identifies their download URLs,
hashes, descriptor packets and redistribution limits.

The transport requires the complete advertised HID report descriptor before
passing it to TinyUSB. A short reply is refused while its control state stays
retained; bytes left by an earlier enumeration cannot complete the descriptor.
The adapter regression covers every short length and exact completion.

The legacy `ss_key_report` API preserves the first unread snapshot.
Each keyboard interface also retains its latest pending snapshot. The USB
owner publishes pending snapshots in sequence order as the reader frees
the mailbox. An update replaces only its own interface's pending snapshot.
Detach invalidates unread snapshots from that attachment. A reader that
already claimed a snapshot can finish copying it.
Use `ss_input_event` for individual transitions. Track held keys and buttons
by attachment ID. After unplug, the queue discards pending presses and
motion from that attachment and delivers queued releases under its old ID.
The last disconnect returns `-1` once those releases are consumed. If the
queue filled, `ss_input_dropped` can reveal lost events, including releases.

The [mailbox check](../checks/usb-keyboard-client.py) exercises two keyboards,
unplug, address reuse and concurrent reads under AddressSanitizer and
UndefinedBehaviorSanitizer.

The [input queue check](../checks/app-usb-service.c) covers unplug with a
second keyboard or mouse attached, interface reuse and overflow. Hardware
checks remain for held-key and held-button release on unplug, reuse of an
address with a new generation, transfer failures and combined receivers.
