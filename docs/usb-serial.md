# USB serial receive leases and bridge control

Universal Serial Bus (USB) serial support is implemented and host-tested for Communications Device Class Abstract Control Model (CDC ACM), CP210x, CH340/341, FT232/2232, and PL2303 bridges through the pinned TinyUSB CDC host class. On board port `3-3`, the returning `usbserial-probe` image qualified full-speed ESP32-S3 enumeration, modem control lines, read-only memory (ROM) SYNC exchanges, and re-enumeration after a peripheral watchdog reset. Sustained throughput, electrical flow control, and other bridge chips still need board runs. See [USB status](status/usb.md).

TinyUSB handles descriptor matching, device initialization, and line-coding control requests. Before compiling, [serial-source.py](../drivers/usb/host/serial-source.py) verifies the SHA-256 digest of TinyUSB's `cdc_host.c` and generates a build-private copy. That adaptation replaces TinyUSB's first-in, first-out (FIFO) receive path with controller-owned Direct Memory Access (DMA) buffers and widens the control buffer to 16 bytes for the CP210x flow-control structure while preserving the upstream MIT license notice. [usb-serial-sources.json](usb-serial-sources.json) records URLs, revisions, digests, licenses, and execution roles.

## Addressing serial functions

Applications discover attached serial interfaces with `ss_usb_serial_next(after, &id)` in `include/sunstone_app.h`. Pass `0` to read the first identified function, then pass the returned `id.attachment` to advance through the catalog. A return of `1` copies an identity record, `0` indicates publication is in progress and the caller should retry after waking, `SS_USB_NO_DEVICE` marks the end of the scan, and `SS_USB_HOST_FAILED` reports host failure. Restart at `0` to refresh the list. Each `attachment` number identifies one enumeration of one interface, so a device reset assigns a new number even when the USB bus address is unchanged. The USB owner stores the catalog beside its native port records in a single allocation retained through shutdown and hands applications copied records.

When multiple identical bridges are connected, distinguish them by `id.hub_ports` and `id.interface_number`. The first nonzero entry in `hub_ports` names the port on the root-attached hub, and each following entry names the next downstream hub port. A directly connected device has an all-zero `hub_ports` array.

Pass `id.attachment` as the first argument to `ss_usb_serial_write_to`, `ss_usb_serial_configure_on`, and `ss_usb_serial_control_on`. Stale attachment numbers return `-1`. If the device detaches after queuing but before USB submission, the corresponding result call returns `-1`. For single-device applications, `ss_usb_serial_identity` returns the sole attached function and returns `-1` if several functions are present. After a device reset, `ss_usb_serial_follow` matches a replacement attachment only when the hub path, interface number, Vendor ID (VID), Product ID (PID), and nonempty UTF-8 serial string all match. A bridge lacking a serial string requires fresh selection.

Each serial port accepts one pending write and one pending configure or control request at a time. Assign strictly increasing nonzero sequence numbers across ports for writes, and a separate increasing nonzero sequence across ports for configure and control calls. Collect each result by sequence number before issuing another request of the same kind on that port. Requests on different ports may finish out of order. TinyUSB executes one control transfer at a time, leaving other ports' control requests queued and cancellable until their turn.

One application consumer calls `ss_usb_serial_acquire` to obtain the oldest ready receive view across all ports. `buffer.attachment` identifies the source port. The consumer can hold one view per port concurrently and release their tokens in any order, even after disconnect.

```c
#include "sunstone_app.h"

void serial_configure_and_echo(void)
{
    if (ss_usb_serial_open(4) != 1) ss_fail(1);
    struct ss_usb_serial_identity id;
    while (ss_usb_serial_next(0, &id) != 1) ss_usb_wait(10000);

    const struct ss_usb_serial_line line = {
        .baud = 115200, .bits = 8, .parity = 0, .stop = 0, .rtscts = 0
    };
    uint64_t cfg_seq = 1, tx_seq = 1;
    while (ss_usb_serial_configure_on(id.attachment, cfg_seq, &line) == 0)
        ss_usb_wait(5000);
    while (ss_usb_serial_config_result(cfg_seq) == 0)
        ss_usb_wait(5000);

    struct ss_usb_serial_buffer rx;
    while (ss_usb_serial_acquire(&rx) != 1) ss_usb_wait(5000);
    size_t sent = 0;
    if (ss_usb_serial_write_to(rx.attachment, tx_seq, rx.data, rx.bytes) == 1) {
        while (ss_usb_serial_write_result(tx_seq, &sent) == 0)
            ss_usb_wait(5000);
    }
    ss_usb_serial_release(rx.token);
}
```

## Receive ownership prevents reuse during application access

Only the USB owner task calls the internal serial adapter declared in `include/sunstone_usb_serial.h`. An application declares its desired receive backlog with `ss_usb_serial_open(retained)`. The adapter allocates slot records for `retained` completed pages plus one extra slot for the active USB bulk IN transfer. Without an explicit open call, the service retains one completed page alongside the active transfer. Each page holds up to 4,096 bytes from the shared non-cacheable eXtensible Host Controller Interface (xHCI) data pool. Reception continues behind an application's held view whenever both slot records and shared pool pages are available. If a port waits for a shared page, it retries on later owner wakes, including wakes triggered when another USB class releases a page. Controller DMA and application reads share the same bytes with zero copy.

When every receive slot on a port is full, the adapter stops rearming bulk IN and increments its `backpressure` counter. USB bulk flow control then paces the host side, though a bridge can still overflow its Universal Asynchronous Receiver-Transmitter (UART) FIFO if the serial peer ignores Request to Send and Clear to Send (RTS/CTS) or lacks those lines. Host checks cannot prove zero-drop reception at 1 Mbaud.

FTDI bridges place two modem-status bytes at the start of every USB bulk IN packet. The adapter publishes one view per packet with the starting pointer advanced past those two bytes, skips status-only packets, and leaves the underlying DMA buffer layout untouched. Each published view receives a unique token so releasing an earlier packet never frees a later packet still occupying the same 4 KiB page.

On disconnect, the adapter discards unread ready views while retaining both in-flight DMA transfers and views currently held by the application. On every owner pass, the host scans controller slots and calls `os_usb_serial_native_quiesce(live)` with a 128-entry bitmap of USB addresses whose slots may still run DMA. The serial adapter retires DMA and control state only after the address clears in that bitmap. A replacement device can enumerate at the same port index while the application still holds an old view, and reception resumes on the new attachment once the application releases its old view and the transport drains stale completions. Timeouts alone never declare DMA quiescence.

Adapter statistics in `struct ss_usb_serial_stats` track six counters. `received` and `released` count raw USB bytes including FTDI status headers. `dropped` counts unread bytes discarded on disconnect. `errors` counts failed or oversized completions. `stale` counts rejected transfer cookies. `backpressure` counts arm attempts blocked because every receive slot was full.

## Line coding and flow control use bridge protocols

The native owner runs line configuration asynchronously for the application service. Data bits, parity, and stop bits follow USB CDC line-coding values. Requests for 230,400, 460,800, and 1,000,000 baud are verified against captured control requests from the upstream TinyUSB driver. FTDI and CH34x clock divisors may round the requested rate, and PL2303 HX uses its divisor encoding for 1 Mbaud. `ss_usb_serial_configure_on` asserts both Data Terminal Ready (DTR) and RTS (`SS_USB_SERIAL_DTR | SS_USB_SERIAL_RTS`) after setting line coding, matching typical terminal open behavior. Call `ss_usb_serial_control_on` afterward to change DTR or RTS independently.

[serial-control.inc](../drivers/usb/host/serial-control.inc) implements hardware flow control for vendor bridges. It programs FTDI channel-indexed RTS/CTS, CH34x register `0x2727`, CP210x `GET_FLOW` and `SET_FLOW` (preserving existing threshold words), and PL2303 variant-specific register masks (preserving bits outside the flow mask). Linux supplies the CP210x and PL2303 references, and WCH supplies the CH341 register reference. Because USB CDC ACM defines no standard automatic RTS/CTS request, the adapter rejects `rtscts = 1` on CDC ACM ports while supporting manual DTR and RTS control.

## Echo preserves the receive buffer through transmit completion

An application can pass a retained receive view directly to `ss_usb_serial_write_to` on the same port for zero-copy echo. The transport checks that the outgoing byte slice falls inside a completed retained page belonging to that port. Both the reader and the bulk OUT transfer share the page lease, and the page returns to the pool only after the reader calls `ss_usb_serial_release` and the OUT transfer completes or drains. Other serial ports remain free to receive and transmit concurrently.

Writing bytes from a receive view to a different port copies the payload into an OUT buffer before returning, letting the application release the source view immediately after `ss_usb_serial_write_to` accepts the call. For ordinary caller-owned buffers, keep the memory immutable until `ss_usb_serial_write_result` returns `1`, `2`, or `-1`. Each write is bounded at 4,096 bytes.

## Caller cancellation and disconnect bound transfers

A USB device can legally respond with Negative Acknowledgment (NAK) indefinitely. An idle bulk IN endpoint stays armed until bytes arrive, and an ESP32 ROM NAKs bulk OUT while erasing flash. The host therefore places no transfer timeout on bulk operations. Only host faults fail the USB host, namely Host Controller Error (HCE) or Host System Error (HSE) in `USBSTS`, a command exceeding 5 s, or a lost controller.

Applications enforce their own deadlines by calling `ss_usb_serial_write_cancel` or `ss_usb_serial_config_cancel` with the pending sequence number. The xHCI core issues `Stop Endpoint` and moves the Transfer Ring (TR) dequeue pointer past the cancelled Transfer Descriptor with `Set TR Dequeue Pointer` (xHCI 1.2 section 4.6.9). The result call then reports `2` (cancelled, alongside the byte count already accepted by the device for writes) or the transfer's normal outcome if it finished first. Other endpoints on the device remain active. For internal control requests without an application timeout, such as enumeration, TinyUSB enforces a 5 s limit (`CFG_TUH_CONTROL_TIMEOUT_MS`, matching Linux `USB_CTRL_SET_TIMEOUT`) and cancels expired requests through the same stop path.

## Automatic recovery of halted endpoints

A transaction error, babble, or STALL halts a bulk or interrupt endpoint. For example, an ESP32-S3 can trigger a transaction error by failing to answer bulk IN while tuning Pseudo-Static RAM (PSRAM) with caches disabled. Without recovery, that endpoint stayed halted across console output and chip reset (`1796810022730254936-a52ad5c7` and `1796810266533320890-dc3698b6`).

The host automatically recovers a halted bulk or interrupt endpoint on a generic device or hub in four steps, matching Linux `usb_clear_halt` for `cdc-acm` and `usb-serial`.

1. Issue `Reset Endpoint`, which resets the host's data toggle to zero.
2. Issue `Set TR Dequeue Pointer` past the halted transfer.
3. Send `CLEAR_FEATURE(ENDPOINT_HALT)` to the device so its data toggle returns to zero.
4. Resubmit the transfer. An IN transfer that moved zero bytes rearms silently, an IN transfer that already moved bytes completes with those bytes, and an OUT transfer resumes from the first unsent byte.

A device that recovers cleanly produces no error at the class layer. If the device ignores `CLEAR_FEATURE`, the host retries after 1 ms and doubles the wait up to 1 s, keeping overhead to one request per second on a silent device while recovering promptly when it resumes. If the device responds with STALL to the clear request, the transfer completes with an error. Calling cancel ends recovery with result `2`, and disconnect tears down the device and completes pending requests with `-1`.

`ss_usb_serial_identity` exposes the attachment's recovery counters in `halts`, `halt_code` (3 babble, 4 transaction error, 6 STALL), `halt_endpoint`, `halt_state` (2 Halted), and `clears`.

`checks/usb-generic-host.py` exercises these recovery and cancellation paths against a modeled CP2102 bridge.

- A bulk IN endpoint NAKed for 6 s without failing.
- A bulk OUT endpoint NAKed for 5 s that subsequently completes.
- Cancelled bulk OUT and control requests followed by continued normal traffic on the same port.
- A control request whose status stage is NAKed while the device disconnects.
- A bulk IN endpoint halted by a transaction error whose first four `CLEAR_FEATURE` attempts fail before the fifth succeeds and reception resumes.
- OS return shutdown after that halt recovery, and shutdown while a write and a control request remain pending.

## Host checks exercise upstream code and ownership

Run `checks/usb-serial.py --output OUT` in an integrated checkout. During split-tree development, optional `--services CHECKOUT` and `--transport CHECKOUT` flags supply alternate include and service paths. All checks compile with AddressSanitizer and UndefinedBehaviorSanitizer and write commands, results, and SHA-256 input manifests into `OUT`.

The protocol suite opens descriptors extracted from public recordings of RPLIDAR CP2102, CH340, and FT232R hardware and verifies the exact control request bytes emitted by the generated TinyUSB class, including FTDI channel selection, CP210x threshold preservation, and PL2303 masked updates. Those recordings validate real descriptor layouts while the host fixture drives the control exchanges.

The lifetime suite tests multi-packet FTDI buffers, duplicate releases, receive-pool backpressure, disconnect retention, and stale completions after attachment reuse. The native broker suite verifies pointer identity on zero-copy echo, deferred receive release, transport result codes, quiescence before reattachment, and four serial functions behind two hubs with one echo held while others finish or cancel. [app-usb-service.c](../checks/app-usb-service.c) checks catalog discovery, per-port request independence, unplug, and replacement before dispatch, and the protocol suite confirms cross-port forwarding copies payload bytes before returning the source page. These host tests establish no electrical signaling, UART timing, or physical DMA visibility.

`checks/usb-serial-capture.py` replays 1,401 public FT2232H transfers (472,568 payload bytes) through the retained packet-view API and compares every byte against an independent decoder. [usb-serial-traffic-sources.json](usb-serial-traffic-sources.json) records the captured Field-Programmable Gate Array (FPGA) FIFO mode, which validates FTDI status stripping without measuring UART baud rates.

## Serial completion timing

The returning `usbserial-probe` image (`apps/usbserial-probe/main.c`) times 32 consecutive ESP32-S3 ROM SYNC commands into a 4,864-byte binary output after draining one warm-up exchange. Each timed command receives eight reply packets and records the 24 MHz architectural counter at application submission, write-result delivery, and each receive-buffer acquisition. The host decoder counts delivered receive buffers and reports the median, 95th percentile, and maximum latencies. Measured intervals include full-speed bus pacing, peripheral response time, application and USB owner scheduling, and xHCI interrupt moderation. Paired board runs ([USB status](status/usb.md)) vary only the xHCI moderation interval while keeping endpoints, payload, application code, and the acquisition loop identical.
