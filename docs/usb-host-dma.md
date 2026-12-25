# Retained DMA pages for USB class data

The eXtensible Host Controller Interface (xHCI) core supplies non-cacheable Direct Memory Access (DMA) pages to native Universal Serial Bus (USB) serial and camera consumers. Because the memory is non-cacheable, CPU reads and writes bypass the processor data cache and remain coherent with controller DMA without per-packet cache maintenance. Application data stays in these pages after a transfer completes, and the application releases its lease when it finishes reading. In six [camera runs](status/usb.md#capabilities), streaming resumed after unplug and reattachment. Each run delivered 60 more frames without a slice mismatch or a refused release.

## Arena allocation and controller geometry

Before the FreeRTOS scheduler starts, the native constructor `a733_memory_uncached_init` in `apps/os/usb-memory.c` runs once at Exception Level 1 (EL1). It requests a 2 MiB-aligned non-cacheable extent below 4 GiB (`OS_MEMORY_DEVICE`) from the unified memory ledger, allocates cached pool tracking records, initializes an identity-mapped `DEVICE_MEMORY_NON_CACHEABLE` parent pool, and publishes it with release semantics ([ledger non-cacheable conversion](designs/ledger-nc.md)). `a733_usb_memory_parent_base` returns zero until publication, and `a733_usb_memory_pool_valid` verifies that a pool pointer still matches the published non-cacheable backing. If initialization fails, the constructor retains the allocation and blocks later attempts. The parent lease stays `DEVICE`-owned throughout operation and is never returned to the allocator.

[a733_usb_memory.h](../include/a733_usb_memory.h) computes the arena layout from `SUNSTONE_USB_HOST_DEVICES` (default 127 in ledger operating system (OS) builds, range 1 to 127) and `SUNSTONE_USB_HOST_ENDPOINTS` (default 4, range 2 to 31, counting Endpoint 0). Each device record reserves ten 4 KiB pages at the default endpoint count. Two pages hold the 64-byte input context and device context, one page holds the Endpoint 0 (EP0) transfer ring, and one page holds the EP0 bounce buffer. The remaining ring and bounce page pairs enter a shared pool that the owner allocates as endpoints open. A single device can open up to the 31 endpoint contexts allowed by xHCI whenever enough shared pairs are free, and those pairs return only after Disable Slot completes and every application DMA lease on that device is released.

The parent extent lays out its regions in a fixed order from base offset zero.

1. Controller tables occupy the first `A733_USB_CONTROL_BYTES` (44 KiB at the default endpoint count), holding the Device Context Base Address Array (DCBAA), command ring, Event Ring Segment Table (ERST), scratchpad pointer array, and event ring segments.
2. Eight scratchpad pages (32 KiB) follow immediately at `A733_USB_CONTROL_BYTES`.
3. Device records that fit before offset `0x40000` (four records at four endpoints per device) precede the shared data pool.
4. The shared data pool starts at offset `0x40000` (`A733_USB_MEMORY_DATA_OFFSET`) and spans 12 MiB (3,072 pages of 4 KiB) in ledger OS images or 4 MiB (1,024 pages) in legacy fixed-layout diagnostic images.
5. The remaining device records follow the shared data pool starting at `A733_USB_TAIL_BASE`.

`A733_USB_MEMORY_PARENT_FOR(n)` gives the parent lease size in bytes for `n` device records. `A733_USB_MEMORY_ARENA_FOR(n)` adds `A733_USB_MEMORY_RETAINED_BYTES` (3 MiB reserved for retained Joint Photographic Experts Group (JPEG) buffers) and rounds up to whole 2 MiB blocks.

| Configuration (4 endpoints per device) | Head records | Tail records | Parent lease bytes | Total arena backing |
| --- | --- | --- | --- | --- |
| 24 devices, OS ledger (12 MiB data pool) | 4 | 20 | `0xd08000` | 18 MiB |
| 127 devices, OS ledger (12 MiB data pool) | 4 | 123 | `0x110e000` | 22 MiB |
| 127 devices, linked diagnostic (4 MiB data pool) | 4 | 123 | `0x90e000` | 14 MiB |

The OS reserves up to 127 device records before reading the controller so the ledger allocation completes before the scheduler runs. USB 2.0 section 4.1.1 defines 127 nonzero bus addresses shared across hubs and functions. During initialization, the xHCI driver reads `HCSPARAMS1.MaxSlots`, caps `CONFIG.MaxSlotsEn` to the backed record count, and allocates cached CPU records for devices, hubs, and descriptors up to that cap. Images with a tighter memory budget can lower `SUNSTONE_USB_HOST_DEVICES`. Legacy non-ledger diagnostic images link a fixed arena inside `0x42200000` through `0x42a00000` (8 MiB, 4 MiB data pool), or up to `0x43000000` when a host check widens `A733_USB_MEMORY_END`. The host allocates cached Human Interface Device (HID) parser records separately by [TinyUSB interface instance](usb-hid.md#report-protocol-and-state-ownership). Every DMA page retains its admitted physical address for the lifetime of the lease.

## Event ring sizing and root-port acknowledgment

The driver sizes the event ring from the worst-case burst of concurrent completions allowed by the enabled slot count and endpoint pairs, plus 254 queued isochronous Transfer Request Blocks (TRBs), one active command, one port-change event per root port, an isochronous ring overrun, a Stop Endpoint completion that races another event, and one free dequeue entry. The host splits contiguous event-ring backing at 64 KiB boundaries, programs up to the controller's reported ERST limit, and publishes the dequeue segment index.

The owner acknowledges a root port only after advancing and publishing the Event Ring Dequeue Pointer (ERDP) past its port-change event (xHCI 1.2 section 4.19.2). It clears the full port-change bit field and reads the Port Status and Control (`PORTSC`) register again so a status change arriving during the write can neither disable future events nor hide a disconnect. The [xHCI 1.2 specification, sections 4.9.4, 4.19.2 and table 6-95](https://www.intel.ie/content/dam/www/public/us/en/documents/technical-specifications/extensible-host-controler-interface-usb-xhci.pdf#page=515) defines these dequeue, event, and segment-size rules.

## Bulk and interrupt transfers retain completed pages

The owning task calls `a733_xhci_dma_acquire` with a device address and endpoint. On success, it receives a 4 KiB page pointer, its 4,096-byte capacity, and a 64-bit lease token. The caller submits that same pointer to `a733_xhci_transfer`, which programs the page's admitted physical address directly with zero copy. One transfer may be outstanding on a bulk or interrupt endpoint at a time. When the transfer completes, the notice reports the actual byte count and returns the page to application ownership. The endpoint can immediately acquire and submit a second page while earlier completed pages stay leased by the application.

Lease tokens pack the shared buffer index in the low 12 bits (`TOKEN_INDEX_BITS = 12`) for constant-time lookup across the 3,072-page pool, while the upper 52 bits hold a process-wide monotonic sequence counter that survives controller reinitialization. Counter exhaustion retains the session before another token can be issued. `a733_xhci_dma_release` rejects a page still owned by hardware, a token belonging to another endpoint, an already released token, or a page referenced by an outstanding OUT transfer. Because release looks up the unique token before checking the recorded owner, a newly attached device can reuse the same USB bus address without blocking release of the detached device's pages.

An OUT endpoint may submit a completed IN page from the same device, including a byte offset inside that page. Serial echo uses this mechanism to strip protocol status headers (such as two-byte FTDI status headers) without copying payload bytes. The core increments a reference count on the shared page until the OUT transfer completes or Disable Slot proves hardware has stopped. The original IN lease remains the sole release authority, and the core validates that the submitted byte range stays inside the 4 KiB page.

Callers that submit external buffers continue to use each endpoint's private 4 KiB bounce page with a copy on submission or completion. Full-speed bulk endpoints admit maximum packet sizes of 8, 16, 32, or 64 bytes. High-speed bulk endpoints admit 512 bytes, and SuperSpeed bulk endpoints admit 1,024 bytes. Single-transaction interrupt endpoints support both IN and OUT directions (up to 8 bytes at low speed, 64 bytes at full speed, and 1,024 bytes at high speed or SuperSpeed).

## Camera packets share the retained page pool

Command, control, bulk, and interrupt transfer rings each serialize a single pending entry using three ring slots (`A733_XHCI_SERIAL_RING_TRBS = 3`), consisting of one pending TRB, one unused dequeue slot, and one Link TRB. An isochronous IN ring occupies one 4 KiB page (256 TRBs of 16 bytes), leaving 254 Transfer Descriptor (TD) slots alongside the same two overhead slots. The controller follows the Link TRB back to the ring base and toggles its cycle bit as defined in [xHCI 1.2 sections 4.9.2 and 4.9.3](https://www.intel.la/content/dam/www/public/us/en/documents/technical-specifications/extensible-host-controler-interface-usb-xhci.pdf#page=175).

Each queued isochronous interval takes a free page in constant time from the pool's free list (`buffer_take` and `buffer_give`). Calling `a733_xhci_isoch_acquire` removes a completed interval from the ring queue and returns its page pointer, actual byte count, and lease token. The USB Video Class (UVC) assembler keeps those pages as zero-copy slices of a camera frame while the controller fills later intervals into other free pages.

All USB classes share the 3,072 data pages (12 MiB) in the OS ledger image. A 1920 by 1080 uncompressed frame of 4,147,200 bytes (a value many USB 2.0 webcams also report as `dwMaxVideoFrameSize` for Motion JPEG (MJPEG) modes) requires 1,351 pages at 3,070 payload bytes per 3,072-byte packet after subtracting the 2-byte UVC header. Holding two full frames (one assembling and one held by the application) plus a full 254-TD transfer ring consumes 2,956 of the 3,072 pages. Actual payload headers and shorter packets determine how many pages remain free for other classes. When the pool empties, refill stops without overwriting any leased bytes, and releasing a lease returns the page to the free list immediately. Dropped isochronous intervals carry no application lease.

The isochronous open call accepts the raw USB `wMaxPacketSize` field, including its high-speed additional-transactions bits. Full-speed isochronous endpoints support up to 1,023 bytes per service interval, and high-speed endpoints support up to three 1,024-byte transactions (3,072 bytes) per microframe. The endpoint context records the packet size, burst count, and complete service payload. Each isochronous TRB describes one service interval and encodes the last burst packet count. The core enforces a 100 ms bound (`ISOCH_US`) on an active isochronous ring that posts no completion events.

## Disconnect stops DMA before page reuse

When a device disconnects, the core immediately revokes legacy bounce-buffer caller pointers and blocks new submissions. Endpoint Stop, Endpoint Reset, and Disable Slot commands keep matched-command checks and 5 s hardware bounds (`DETACH_US`). A completed Disable Slot proves that the controller can no longer access that slot's contexts or rings, and any pages still queued to hardware are discarded at that point.

Completed application leases survive Disable Slot. The detached device record and its leased data pages remain reserved until the application releases every token. There is no hardware timeout for returning a borrowed page. If one hub child detaches, its siblings can continue transferring data. If the root device detaches, the host waits for all detached records to be reclaimed before announcing the next connection.

If the controller session loses its authority, a stale event arrives, or a teardown command fails or times out, the core keeps the entire pool reserved. This prevents page reuse while hardware may still have access.

Descriptor lookup in the TinyUSB adapter selects the active core record when a USB bus address is reused. An older detached record still pinned by an application lease remains bound solely to its old lease tokens and cannot shadow the new attachment's descriptor state. The adapter regression tests both record orderings and refuses lookup when every matching record is detaching.

## Host checks verify ownership and controller geometry

Two host test suites exercise this code under AddressSanitizer and UndefinedBehaviorSanitizer without board access.

- `checks/a733-xhci-dma.py --devices 127` compiles `drivers/usb/a733_xhci.c` against a ring-level controller model that walks command and transfer rings, updates output contexts, and writes the physical addresses named in TRBs. It verifies 127-slot controller geometry, direct serial echo with offsets, shared-pool exhaustion, stale tokens, generation loss, bulk and isochronous releases held 6 s after Disable Slot, full-speed bulk packet sizes, interrupt OUT, control STALL recovery, all occupied slots, and an interrupt service loop that leaves completions queued until explicitly drained. Its isochronous case retains 700 short packets totaling 716,800 bytes across transfer and event ring wraps while verifying high-speed three-transaction TRB fields.
- `checks/usb-ledger-memory.py` compiles `apps/os/usb-memory.c` for AArch64 and executes it in an instruction emulator at 24 and 127 device records, verifying ledger allocation below 4 GiB, 2 MiB alignment, typed pool publication, `a733_usb_memory_pool_valid`, retained JPEG separation, and refusal paths when the scheduler is already running or allocation fails.

`checks/a733-xhci-detach.py` continues to verify command failures, disconnect races, hub hierarchy teardown order, and stale events. These host checks model register and DMA interactions only and establish no physical throughput or hardware recovery result.

The implementation follows xHCI 1.2 sections 4.8.2.3, 4.8.2.4, 4.11.2.3, and 6.4.1.3 alongside the pinned Linux `xhci-ring.c` isochronous packet-count and endpoint-recovery references. URLs, revisions, SHA-256 digests, and licenses are recorded in `sources.lock.json`. Linux serves as a development reference while FreeRTOS runs on the board without linking Linux driver code.
