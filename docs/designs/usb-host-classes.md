# USB host classes share one OS owner

All Universal Serial Bus (USB) host classes run under one operating system (OS) owner task on FreeRTOS. The USB host stack is implemented, host-tested, and physically verified on Orange Pi Zero 3W boards for empty-port bus power (VBUS) control, full-speed ESP32-S3 Communications Device Class Abstract Control Model (CDC ACM) serial, 1080p30 USB Video Class (UVC) Motion JPEG (MJPEG) capture and hotplug, direct Human Interface Device (HID) boot keyboard input, and bus-powered hub enumeration. See [the USB status](../status/usb.md) for current board evidence and open qualification items.

Applications consume input events, camera frames, microphone audio, Ethernet sockets, Controller Area Network (CAN) frames, and serial streams through the application kit (`include/sunstone_app.h`). The single USB owner task executes enumeration, class control transfers, and transfer completion. Application tasks acquire completed data and release each lease explicitly without accessing controller registers.

## TYPEC24 carries the host connection

The pinned vendor board device tree selects the USB2 controller's host role, its independent USB2 physical layer (PHY), and the COMB0 PHY for SuperSpeed. The board schematic wires those signals to the TYPEC24 Type-C and DisplayPort connector. An FUSB302 Type-C controller on Secure Two-Wire Interface 1 (S_TWI1) detects cable attachment, and General-Purpose Input/Output (GPIO) pin PL8 enables the SY6280 current-limited switch from the board's 5 V rail to connector VBUS. Connector TYPEC16 supplies board power and carries USB0, including Allwinner FEL boot mode. USB1 data pads have no documented connector route on this board.

The host classes use the Type-C, clock, rail, and power-domain providers and change no supply voltage or clock operating point. USB2 runs on the vendor reference clocks, which are the 24 MHz reference, microframe, and suspend clocks alongside the 480 MHz PERI0 branch divided by four for replacement PIPE clocking. Routing evidence and source pins live in [USB host support](../usb2-host.md), [Type-C power](../typec.md), and [cold USB preparation](../usb-platform.md).

## Class code builds on TinyUSB and native adapters

TinyUSB supplies USB host enumeration, multi-tier hub handling, HID, Mass Storage Class (MSC), and CDC serial control protocols. The pinned CDC driver supports ACM, CP210x, CH34x, FTDI, and PL2303 bridges. Its first-in, first-out (FIFO) receive path is adapted by `drivers/usb/host/serial-source.py` to expose controller-owned Direct Memory Access (DMA) buffers directly and strip two-byte FTDI status headers per USB packet. Because TinyUSB provides no video, audio, Ethernet, or CAN host classes in the pinned tree, SunstoneOS implements native host class drivers for UVC, USB Audio Class 1.0 (UAC1) microphones, CDC Ethernet Control Model (ECM), and `gs_usb` CAN adapters using the USB class specifications and Linux kernel drivers as development references.

The narrower storage profile restricts descriptor admission to mass storage. Under the OS host profile, the eXtensible Host Controller Interface (xHCI) adapter admits complete configuration descriptors, class controls, and endpoints together so any supported device class works through the same native controller path.

## DMA ownership lasts through application release

The native xHCI driver allocates transfer buffers from its retained non-cacheable DMA arena (`include/a733_usb_memory.h`). A submitted transfer owns its destination page until hardware completes or tears down the endpoint. Completed camera payloads and serial packets stay in that non-cacheable memory while an application holds a lease. Camera frames consist of arrays of slice pointers into those pages, and UVC headers or FTDI status bytes are excluded by advancing slice start offsets with zero payload copy.

An attachment generation and a unique release token identify every completed lease. Device disconnect retires unpublished data and queued input state while preserving every page still leased by an application until the application releases it. A completion notice, timeout, or detach callback alone never releases memory that the controller might still write. Slot and endpoint teardown (`Stop Endpoint` and `Disable Slot`) prove hardware quiescence independently.

## Bandwidth and buffer budgets

Serial reception at 1 Mbaud with 8 data bits, 1 start bit, and 1 stop bit delivers 100,000 payload bytes per second. Four 4 KiB receive pages hold about 164 ms of raw bytes before subtracting bridge status headers. Physical qualification must measure worst-case application hold time, queue occupancy, and bridge Universal Asynchronous Receiver-Transmitter (UART) overrun status because host baud-control checks cannot prove lossless streaming at 1 Mbaud.

An uncompressed 640 by 480 YUYV (4:2:2 packed YUV) frame contains 614,400 bytes, requiring 18.432 MB/s at 30 frames per second. A high-speed isochronous endpoint with three 1,024-byte transactions per 125 us microframe supplies a nominal 24.576 MB/s service rate, leaving headroom for UVC payload headers. Endpoint admission and memory admission validate the negotiated mode together because raising the metadata slice count alone adds no DMA pages.

An uncompressed 1920 by 1080 YUYV frame contains 4,147,200 bytes. At 30 frames per second that requires 124.4 MB/s, which exceeds the 24.576 MB/s USB 2.0 high-speed isochronous ceiling by five times. USB 2.0 webcams therefore expose uncompressed 1080p only at low frame rates and carry 1080p30 as MJPEG. Webcams commonly still report the uncompressed 4,147,200-byte size as `dwMaxVideoFrameSize` for MJPEG modes. The OS ledger image reserves a 12 MiB shared data pool (3,072 pages of 4 KiB, one per isochronous payload), which fits two full 4,147,200-byte frames (1,351 payloads of 3,070 image bytes each, 2,702 pages total) plus a full 254-slot isochronous transfer ring (2,956 of 3,072 pages in `include/a733_usb_memory.h`).

## Choosing the camera mode

An application lists attached camera modes and selects one through `include/sunstone_app.h`.

```c
struct ss_usb_camera_mode { uint32_t format, width, height, fps_max; };
int ss_usb_camera_modes(struct ss_usb_camera_mode *modes, unsigned max);
int ss_usb_camera_select(const struct ss_usb_camera_mode *want,
                         struct ss_usb_camera_mode *chosen);
```

`ss_usb_camera_modes` merges MJPEG and YUYV modes across all configured cameras, ordered from largest frame area downward and then by frame rate. It writes up to `max` entries and returns the full mode count. `fps_max` reports the shortest frame interval rounded to whole frames per second. Passing zero for format, size, or rate in `want` matches any value for that field. Among matching modes, selection chooses the largest frame area, then the highest frame rate, then camera attachment order, and finally descriptor order. A nonzero requested rate selects the listed frame interval that rounds to it, or in a continuous range the nearest step that rounds to it.

`ss_usb_camera_select` returns `-1` when no mode matches. A selection made before a camera attaches is stored and applied when the stream starts. Without an explicit selection, the stream starts in the largest available mode. The camera's negotiated `dwMaxVideoFrameSize` reaches the application in `frame.max_bytes` so the caller can size downstream buffers. If the retained page pool cannot hold the negotiated mode's frames and transfer ring, stream startup refuses the mode and `ss_usb_camera_acquire` returns `-1`.

## Isochronous pacing, batching, and interrupt load

Transfer completion wakes the USB owner task through the USB2 CPU interrupt route. The owner drains the event ring and rearms the interrupt source with an empty-ring race check before returning to wait.

The isochronous transfer ring holds up to one negotiated frame of service intervals bounded by the 254 Transfer Descriptor (TD) ring limit (a 4 KiB page holds 256 Transfer Request Blocks (TRBs) minus one Link TRB and one dequeue slot) and the data pages remaining after reserving the requested frames. The ring depth multiplied by the endpoint service interval sets the refill budget. At 1920 by 1080 MJPEG, a typical commit negotiates `dwMaxPayloadTransferSize = 3072`, selecting the 3 times 1,024-byte alternate setting at `bInterval = 1` (one TD every 125 us microframe, 8,000 TDs per second). A 254-TD ring spans 31.75 ms, so the owner must consume and refill at an average rate of 8,000 TDs per second. If the ring empties, xHCI reports Ring Overrun, removes the endpoint from its schedule until the next doorbell (xHCI 1.2 section 4.10.3.1), and drops packets for the missed intervals.

Four design mechanisms in `drivers/usb/a733_xhci.c` and `drivers/usb/host/uvc.c` keep CPU overhead low and sustain 8,000 TDs per second without starving other tasks on core 0.

- **Batching isochronous interrupts with Block Event Interrupt (BEI).** The xHCI Interrupt Moderation (`IMOD`) interval stays at 40 us (`IMOD_INTERVAL = 160` units of 250 ns, matching Linux `xhci-plat`). Every isochronous TD still writes a completion event carrying its byte count and status, while `isoch_refill` sets `BEI` (Isoch TRB bit 9, xHCI 1.2 section 6.4.1.3) on every TD except the last TD of each batch of `depth / ISOCH_BATCH_FRACTION` (`ISOCH_BATCH_FRACTION = 8`). On a 254-TD ring, each batch is 31 TDs (3.875 ms per interrupt), leaving seven eighths of the ring (27.8 ms) still queued as margin when the interrupt arrives. If a refill runs out of free pages and leaves the ring short, its last queued TD also omits `BEI` so completion still wakes the owner.
- **Draining contiguous stream completions before releasing EHB.** Each owner poll consumes contiguous isochronous completions together in a loop up to `depth` and tops the ring up immediately. In `a733_xhci_interrupt_finish`, the driver also drains any stream completions written during the pass before publishing the Event Ring Dequeue Pointer (`ERDP`) and clearing Event Handler Busy (`EHB`), because releasing `EHB` with unread events behind `ERDP` causes xHCI to assert an immediate follow-up interrupt regardless of `BEI` (xHCI 1.2 sections 4.17.2 and 5.5.2.3.3). Non-isochronous events still drain one per pass so control and bulk requests complete deterministically.
- **Caching platform liveness across each pass.** Register accesses check `admitted()`, which caches platform liveness for `PASS_US` (1,000 us) per pass. Pure DMA memory barriers (`barrier()`) and isochronous acquire or release calls check only `memory_held()` (that the parent pool remains `DEVICE`-owned and the deadline has not passed) and avoid repeating full platform liveness queries on every TD.
- **Skipping empty isochronous intervals.** Roughly 80% of 1080p30 MJPEG microframes carry zero payload bytes. The UVC assembler skips zero-length packets cleanly, matching Linux `uvc_video_decode_isoc`, without treating them as malformed headers.

The 100 ms isochronous inactivity bound (`ISOCH_US`) feeds into the owner task's wake deadline so a stalled controller is detected even when no interrupt arrives. Serial backpressure relies on bridge hardware flow control or an explicit application hold-time bound because finite receive pages cannot absorb an indefinitely unthrottled UART sender.

## Host validation

Host test suites run under AddressSanitizer and UndefinedBehaviorSanitizer using public device descriptors and recorded traffic for boot keyboards, mice, a C270-class webcam, and CP2102, CH340, and FT232R serial bridges. Raw captures and downloaded sources stay outside tracked source, pinned by URL, revision, SHA-256 hash, license, and execution role in the component source records (`docs/usb-*-sources.json`). Checks exercise malformed descriptors, packet boundaries, short transfers, pool backpressure, disconnect races, stale completions, and explicit lease release.

## Remaining board work

See [USB status](../status/usb.md#open-work) for the current list of unverified physical cases, including 1 Mbaud serial stress, USB audio, USB Ethernet, `gs_usb` CAN, multi-device hubs under load, and device removal during active DMA.
