# USB serial receive leases and bridge control

USB serial is implemented and host-tested for CDC ACM, CP210x, CH340/341,
FT232/2232 and PL2303 through the pinned TinyUSB CDC host class. Physical
serial transfers, sustained throughput, electrical flow control and reconnect
recovery remain unqualified.

TinyUSB owns descriptor matching, initialization and line coding. The
[CDC adaptation](../drivers/usb/host/serial-source.py) verifies the source hash
before generating its private build copy. It replaces the receive FIFO path
with controller-owned buffers and expands the control buffer to sixteen bytes
for the CP210x flow-control structure. The generated file retains the upstream
MIT notice. The [source record](usb-serial-sources.json) gives URLs, revisions,
hashes, licenses and execution locations.

## Receive ownership prevents reuse during application access

The USB task is the only caller of the [serial adapter](../include/sunstone_usb_serial.h).
The transport supplies four noncacheable 4096-byte DMA pages per endpoint.
The serial adapter submits one transfer at a time and retains completed pages
until their application views are released. It can submit another free page
while the application retains a previous page. No payload copy occurs between
controller completion and application access.

A full receive pool stops rearming the endpoint and increments backpressure.
USB bulk flow control then limits host reception. A bridge may still overflow
its UART FIFO if its peer ignores RTS/CTS or lacks that wiring. A host test
cannot establish lossless operation at one megabaud.

FTDI status occupies the first two bytes of every USB packet. The adapter
publishes one payload view per packet and skips status-only packets. It keeps
the original DMA layout intact. Each view has a distinct token, so releasing a
previous packet cannot release a subsequent packet in the same buffer.

Disconnect invalidates ready data and retains both outstanding DMA and held
application views. A proven controller drain calls
`os_usb_serial_native_quiesce(address)` before retiring DMA slots and control
state. A held application view continues to prevent reuse of its attachment
index until release. The transport must drain old completion events before
reusing that index. Timeouts alone do not establish quiescence.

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
retained page from the same device. The controller holds that page through the
OUT completion. An application release arriving earlier is deferred until
transmit completion. This serial echo path copies no payload bytes.

Other caller buffers use one bounded copy into an acquired noncacheable OUT
page. The caller still retains its buffer until the asynchronous write result.
The fallback is limited to 4096 bytes and refuses concurrent writes.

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

A transaction error halts the endpoint without a completion. If the device has
left, the disconnect that follows tears the device down and fails its pending
requests with -1. If the device is still attached, the caller's cancel resets
the endpoint and reports the error.

`checks/usb-generic-host.py` covers four cases against a modeled CP2102:

- a bulk IN NAKed for 6 s;
- a bulk OUT NAKed for 5 s that then completes;
- cancelled bulk OUT and control requests, after which the port keeps working;
- a control request whose status stage is NAKed when the device leaves.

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
reattachment. These checks do not model electrical signaling, UART timing or
physical DMA visibility.

`checks/usb-serial-capture.py` also replays 1,401 public FT2232H transfers
through the retained packet-view API. Its 472,568 payload bytes match an
independent decoder. The [traffic source record](usb-serial-traffic-sources.json)
identifies the captured FPGA/FIFO mode. This establishes packet handling and
status stripping; it does not establish UART operation or one-megabaud timing.
