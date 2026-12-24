# USB serial receive leases and bridge control

USB serial is implemented and host-tested for CDC ACM, CP210x, CH340/341,
FT232/2232 and PL2303 through the pinned TinyUSB CDC host class. The
returning serial probe on port 3-3 covers full-speed ESP32-S3 enumeration,
control lines, SYNC traffic and re-enumeration after a peripheral reset.
Sustained throughput, electrical flow control and other devices need
physical validation. See [USB status](status/usb.md).

TinyUSB owns descriptor matching, initialization and line coding. The
[CDC adaptation](../drivers/usb/host/serial-source.py) verifies the source hash
before generating its private build copy. It replaces the receive FIFO path
with controller-owned buffers and expands the control buffer to sixteen bytes
for the CP210x flow-control structure. The generated file retains the upstream
MIT notice. The [source record](usb-serial-sources.json) gives URLs, revisions,
hashes, licenses and execution locations.

## Addressing serial functions

Call `ss_usb_serial_next(0, &id)` to find the first identified serial
function. Pass the returned `id.attachment` as the first argument on the
next call. A result of 1 supplies a record, 0 means retry and
`SS_USB_NO_DEVICE` ends the scan. Restart at zero to refresh the list.
Attachment numbers identify one enumeration of one interface. A reset
can change the number even when the USB address stays the same.
The USB owner stores the catalog beside its native port records in one
allocation. It retains the allocation through shutdown. Applications
receive copies of the identities.

For devices with identical descriptors, use `id.hub_ports` and
`id.interface_number` to assign roles. The first nonzero port is on the
hub connected to the board. Each subsequent port belongs to the next hub
downstream. A directly connected device has an all-zero path.

Use the attachment number as the first argument to
`ss_usb_serial_write_to`, `ss_usb_serial_configure_on` and
`ss_usb_serial_control_on`. A stale number returns -1. If the function
leaves after queuing but before submission, the result call reports
failure. `ss_usb_serial_identity` returns -1 when several functions are
identified. After a reset, `ss_usb_serial_follow` accepts a new attachment
only with the same hub path, interface number, VID, PID and nonempty
serial number. A device without a serial number needs fresh selection.

Each port accepts one write and one configuration or control request at
a time. Use increasing nonzero sequence numbers across ports for writes.
Configuration and control share a separate sequence across ports. Collect
each result by sequence. Requests on different ports can finish out of
order. TinyUSB runs one control transfer at a time. Other controls wait
in their port queues, where the caller can still cancel them.

One application consumer acquires the oldest ready view across ports.
The view identifies its source in `attachment`. The consumer can hold
one view per port and release them in any order, even after detach.

## Receive ownership prevents reuse during application access

The USB task is the only caller of the [serial adapter](../include/sunstone_usb_serial.h).
The application declares the receive backlog with `ss_usb_serial_open`.
The adapter sizes each attached port's slot records from that declaration.
One additional slot supports the active USB transfer. Without a declaration,
the adapter sizes for one completed page and one active transfer.
Each page holds up to 4096 bytes and comes from the shared non-cacheable USB
page pool. The adapter continues reception behind the application's held view
while slots and pages are available. A port waiting for shared pages retries
on owner wakes, including wakes caused by a release from another class.
The controller and application use the same payload bytes.

A full receive pool stops rearming the endpoint and increments backpressure.
USB bulk flow control then limits host reception. A bridge may still overflow
its UART FIFO if its peer ignores RTS/CTS or lacks that wiring. A host test
cannot establish lossless operation at one megabaud.

FTDI status occupies the first two bytes of every USB packet. The adapter
publishes one payload view per packet and skips status-only packets. It keeps
the original DMA layout intact. Each view has a distinct token, so releasing a
previous packet cannot release a subsequent packet in the same buffer.

Disconnect invalidates ready data and retains both outstanding DMA and held
application views. The host owner scans the controller slots once per pass
and calls `os_usb_serial_native_quiesce(live)`. The snapshot marks each USB
address whose slots can still perform DMA. The serial driver retires DMA
and control state only after the address clears. A replacement device can
enumerate at the same index while the application holds a view.
Reception resumes on the current interface after
the application releases the view and the transport drains old completions.
Timeouts alone do not establish quiescence.

The counters record raw received and released USB bytes, including FTDI status;
dropped counts unread ready bytes discarded on disconnect. Errors count failed
or oversized completions. Stale counts rejected transfer cookies. Backpressure
counts attempts to arm reception with every serial slot occupied.

## Line coding and flow control use bridge protocols

The native owner exposes asynchronous line configuration to the application
service. Bits, parity and stop fields use CDC line-coding values. Baud requests
of 230400, 460800 and 1000000 are checked against captured control requests
from the actual upstream driver functions. FTDI and CH34x divisors may round
the requested rate. PL2303 HX uses its divisor encoding for one megabaud.

The [flow-control extension](../drivers/usb/host/serial-control.inc) programs
FTDI channel-indexed RTS/CTS, CH34x register `0x2727`, CP210x GET/SET_FLOW and
PL2303 variant-specific register masks. CP210x preserves the device's threshold
words; PL2303 preserves bits outside the flow mask. Linux supplies the CP210x
and PL2303 protocol reference. WCH supplies the CH341 flow-register reference.
CDC ACM has no standard request for automatic RTS/CTS; the adapter rejects that
mode and supports ordinary DTR/RTS control.

## Echo preserves the receive buffer through transmit completion

The native application service can submit a retained receive view for transmit.
The transport validates that the outgoing range belongs to a completed,
retained page from the same port. The reader and the OUT transfer share a lease.
The owner releases the page once the reader has returned the view and
the transfer has completed or drained. Other ports can continue to
receive and transmit.

For a write to a different port, the owner copies the bytes into an OUT
page before rearming the source. The application can release the view
as soon as the service accepts the write. For other caller buffers, keep
the data immutable until the write result. Writes are limited to 4096 bytes.

## A request ends by its caller's cancel or the device's disconnect

A USB device may NAK a transfer for as long as it likes. A bulk IN on an idle
port stays on the ring until data arrives, and an ESP32 ROM NAKs bulk OUT
while it erases flash. The host therefore sets no deadline on transfers. Only
host faults fail the host: HCE or HSE in USBSTS, a command that does not
complete within 5 s, or a lost controller.

An application bounds its own requests. When its timeout passes it calls
`ss_usb_serial_write_cancel` or `ss_usb_serial_config_cancel` with the request's
sequence. The host stops that endpoint (Stop Endpoint), moves its dequeue
pointer past the transfer (Set TR Dequeue Pointer) and then reports the result:
2 for a cancelled request, with the bytes the device took for a write, or the
request's own result if it finished first. Other endpoints of the device are
untouched. TinyUSB bounds control requests that have no caller timeout, such as
enumeration, at 5 s (`CFG_TUH_CONTROL_TIMEOUT_MS`, after Linux's
`USB_CTRL_SET_TIMEOUT`). On expiry it cancels that request in the same way.

## The host recovers a halted endpoint itself

A transaction error, babble or a STALL halts the endpoint. An ESP32-S3 can
cause a transaction error by not answering a bulk IN while it tunes PSRAM with
its caches off. Before this recovery, such an endpoint stayed halted: the
console stopped at "Enter psram timing tuning" and stayed silent across a chip
reset (entries `1796810022730254936-a52ad5c7` and
`1796810266533320890-dc3698b6`).

The host recovers a halted bulk or interrupt endpoint of a generic device or a
hub in four steps, as Linux does with `usb_clear_halt` for cdc-acm and
usb-serial:

1. Reset Endpoint, which also returns the host's data toggle to 0.
2. Set TR Dequeue Pointer, past the halted transfer.
3. CLEAR_FEATURE(ENDPOINT_HALT) to the device, which returns its toggle to 0.
4. The transfer again. An IN that moved no data is armed again; an IN that
   moved data completes with it. An OUT is sent again from the first byte the
   device did not take.

A class therefore sees no error from a device that recovers. If the device does
not answer the clear, the host asks again after 1 ms, doubling the wait up to
1 s. A device that stays silent then costs one request a second. One that
returns waits at most about as long again as it was away. A STALLed clear means
the device refuses it, and the caller gets the error. A cancel ends the
recovery with the caller's result 2. A disconnect ends it as it ends any
request: the device is torn down and its pending requests fail with -1.

`ss_usb_serial_identity` reports the halt record for the attachment: the number
of halts, the last one's xHCI completion code, endpoint and endpoint context
state, and the clears the device accepted.

`checks/usb-generic-host.py` covers these cases against a modeled CP2102:

- a bulk IN NAKed for 6 s;
- a bulk OUT NAKed for 5 s that then completes;
- cancelled bulk OUT and control requests, after which the port keeps working;
- a control request whose status stage is NAKed when the device leaves;
- a bulk IN halted by a transaction error whose first four clears fail, which
  then receives again;
- the OS return's USB shutdown after that halt, and while the device holds a
  write and a control request.

## Host checks exercise upstream code and ownership

Run `checks/usb-serial.py --output OUT` in an integrated checkout. During
independent development, `--services CHECKOUT --transport CHECKOUT` supplies
the sibling headers. The checks run with address and undefined-behavior
sanitizers and record their commands, results and input hashes outside source.

The protocol check opens descriptors derived from public operator recordings
of RPLIDAR CP2102, CH340 and FT232R hardware. It captures baud and flow request
bytes from the generated TinyUSB class, including FTDI channel selection,
CP210x thresholds and PL2303 masked updates. These recordings establish real
descriptor layouts; the control traffic is produced by the host fixture.

The lifetime check exercises multiple FTDI packets, duplicate releases, pool
backpressure, disconnect retention and stale completions after attachment
reuse. The native service check verifies pointer identity for borrowed echo,
deferred receive release, transport result conventions and quiescence before
reattachment. It also models four functions behind two hubs and
holds one echo pending while the others finish or cancel.
The [application service check](../checks/app-usb-service.c)
covers discovery, independent requests, unplug and replacement before dispatch.
The protocol fixture checks that forwarding to another port copies the
payload before the source page returns to the controller.
These checks do not model electrical signaling, UART timing or
physical DMA visibility.

`checks/usb-serial-capture.py` also replays 1,401 public FT2232H transfers
through the retained packet-view API. Its 472,568 payload bytes match an
independent decoder. The [traffic source record](usb-serial-traffic-sources.json)
identifies the captured FPGA/FIFO mode. This establishes packet handling and
status stripping; it does not establish UART operation or one-megabaud timing.

## Serial completion timing

The returning `usbserial-probe` image times 32 successive ROM SYNC commands
into a 4,864-byte timing output.
It drains a warm-up exchange before recording. Each timed command expects
eight replies and records the architectural counter at application submission,
write-result delivery and each receive buffer acquisition. The decoder
counts the delivered USB receive buffers and reports the median, 95th
percentile and maximum. Its intervals include full-speed bus pacing, the
peripheral, application and owner scheduling, and xHCI interrupt moderation.
The compared images change the xHCI interval while retaining the endpoints,
payload, application and acquisition loop.
