# USB host classes share one OS owner

Status: implemented and host-tested; qualified on the board only for the
source-disabled Type-C control cases in [the USB status](../status/usb.md).
Physical devices, DMA visibility, sustained traffic and recovery are open.

Applications use input events, camera frames and serial streams through the
application kit. The USB owner task performs enumeration, class requests and
transfer completion. Application tasks receive completed data and release it
explicitly; they never access controller registers.

## TYPEC24 carries the host connection

The pinned vendor board device tree selects the USB2 controller's default host
role, its independent USB2 PHY and COMB0 for SuperSpeed. The board schematic
connects these signals to TYPEC24, the Type-C/DisplayPort connector. The FUSB302
on S_TWI1 detects attachment. PL8 enables the SY6280 switch from the board's
5 V supply to connector VBUS. TYPEC16 supplies board power and carries USB0,
including FEL. USB1 data pads have no documented connector route.

The host classes use the Type-C, clock, rail and power-domain providers and
change no supply voltage or clock operating point. USB2 uses the vendor
reference clocks: 24 MHz reference, microframe and suspend clocks, and the
480 MHz PERI0 branch divided by four for replacement PIPE. These register
settings need physical verification; a device-tree selection does not
establish actual connector power or fitted-board wiring.

The source pins and routing evidence are in [USB host support](../usb2-host.md),
[Type-C power](../typec.md) and [cold USB preparation](../usb-platform.md).

## Class code uses the existing host stack

TinyUSB supplies host enumeration, hubs, HID and CDC serial control protocols.
The pinned CDC driver includes ACM, CP210x, CH34x, FTDI and PL2303 support.
Its FIFO receive path is adapted to expose completed DMA buffers and to remove
FTDI status headers from every USB packet. TinyUSB has no video host
class in the pinned source. UVC negotiation and payload handling therefore use
the USB Video Class layouts and the Linux UVC driver as references.

The storage profile keeps its narrower descriptor admission. A device the generic
classes can serve is admitted with its complete configuration descriptor,
class controls and endpoints together; a parser alone does not make a device
reachable through the native controller.

## DMA ownership lasts through application release

The native controller allocates buffers from its retained, non-cacheable DMA
reservation. A transfer submission owns its destination until completion.
Completed camera payloads and serial packets remain in that memory while an
application holds a lease. Camera frames may consist of multiple payload spans;
UVC headers and bridge status bytes are excluded by adjusting span boundaries.
Neither operation requires a payload copy.

An attachment generation and a release ticket identify each completed lease.
Disconnect retires unpublished data and input state. It preserves memory held
by an application until release. A completion, timeout or detach notification
alone cannot release memory that the controller may still write; slot and
endpoint teardown establish that condition independently.

## Budgets for the requested traffic

At 1 Mbaud with eight data bits, one start bit and one stop bit, a serial
stream carries 100,000 payload bytes per second. Four 4 KiB receive buffers
provide about 164 ms of storage before accounting for bridge packet headers.
Qualification measures maximum application hold time, queue occupancy and
device overrun status; passing baud-control tests cannot establish loss-free
physical streaming.

A 640 by 480 YUYV frame contains 614,400 bytes. At 30 frames per second it
requires 18.432 MB/s of payload. A high-speed endpoint with three 1,024-byte
transactions per microframe has a nominal service capacity of 24.576 MB/s.
Endpoint and memory admission cover the negotiated mode, including UVC
headers. The retained packet pool holds complete queued frames while new
transfers run; a larger span count alone supplies no memory.

A 1920 by 1080 YUYV frame contains 4,147,200 bytes; at 30 frames per second
it needs 124.4 MB/s, five times that endpoint's 24.576 MB/s, so a USB 2.0
camera offers uncompressed 1080p only at a few frames per second and carries
its large modes at full rate as MJPEG. Cameras commonly report the
uncompressed size as the MJPEG mode's dwMaxVideoFrameSize. The retained data
pool is 12 MiB (3,072 pages of 4 KiB, one per isochronous payload): two such
frames of 1,351 payloads of 3,070 bytes, plus the transfer ring, fit
(include/a733_usb_memory.h).

## Choosing the camera mode

An application lists the attached camera's modes and chooses one
(include/sunstone_app.h):

```c
struct ss_usb_camera_mode { uint32_t format, width, height, fps_max; };
int ss_usb_camera_modes(struct ss_usb_camera_mode *modes, unsigned max);
int ss_usb_camera_select(const struct ss_usb_camera_mode *want,
                         struct ss_usb_camera_mode *chosen);
```

The list combines MJPEG and YUYV modes from all configured cameras, largest
first and then by rate. The function writes up to `max` modes and returns
the full count. The field `fps_max` gives the rate at the shortest interval
rounded to whole frames per second. In a request, zero means any: format,
size or rate. Among the modes that match, the largest picture wins, then the
higher rate, then camera attachment order and descriptor order. A rate selects the frame interval
the camera lists that rounds to it; in a continuous range, the step nearest
the rate, if that step rounds to it. Select
returns -1 when nothing matches. A selection made before a camera attaches is
kept and applies when the stream next starts; without one the stream takes the
largest mode. The negotiated dwMaxVideoFrameSize reaches the application as
each frame's `max_bytes`, which sizes its buffers. A mode whose negotiated
frames the retained pages cannot hold is refused at start: the application's
acquire answers -1.

Transfer completion wakes the owner through the existing USB2 CPU interrupt
route. The owner drains the event ring and rearms the source with the existing
empty-ring race check. Host checks exercise the interrupt-selected build. Physical qualification
measures sustained completion latency and data continuity with the actual hub,
cable and peripheral.

The isochronous queue holds up to one negotiated frame of service
intervals within the transfer ring and the page budget remaining after
reserving the requested frames. The queue depth multiplied by the endpoint
service interval is the time available to replenish the ring. At 1920x1080
MJPEG the camera's commit asks for 3072 bytes per interval
(dwMaxPayloadTransferSize), which selects the 3 x 1024-byte alternate setting
at bInterval 1: one TD per 125 us microframe, 8000 per second. The ring holds
254 TDs (the TRB limit; a frame of dwMaxVideoFrameSize would need 1350), so it
covers 31.75 ms, and the owner must return TDs at 8000 per second on average.
When the ring runs empty, the controller reports Ring Overrun, takes the
endpoint off its schedule until the next doorbell (xHCI 1.2 section 4.10.3.1),
and the camera's packets for those intervals are lost. Three causes kept the
owner below that rate. Each is fixed where it arose:

- The core consumed one event per poll and refilled only once the event ring
  was empty. It returned about 4000 TDs per second, and the ring ran empty
  every 63.5 ms. The poll now consumes each run of isochronous completions
  together and tops the ring up after it.
- Each barrier around DMA memory repeated the platform liveness observation
  that a register access needs: 17 observations per TD at about 6 us each. A
  barrier now checks only that the memory is still held and that the deadline
  has not passed.
- About 80% of the camera's packets are empty (zero-length) intervals. UVC
  assembly took them for broken headers and dropped the frame around them; it
  now skips them, as Linux uvc_video_decode_isoc does.

The 100 ms isochronous bound is also part of the owner's wake deadline, so a
controller that stops posting completions is found even when no interrupt
arrives. While the ring is open, interrupts are moderated to 1 ms instead of
40 us. At 40 us each completion was its own interrupt and owner pass, about
80 us of core 0 each. That held the service core and starved the PMIC owner
past its supervision window. At 1 ms, a pass takes about 8 completions. Serial backpressure uses the
bridge's supported flow control or an application hold-time bound; finite
receive memory cannot preserve an indefinitely stalled UART source.

## Validation

Acceptance uses public device descriptors and recorded traffic for boot
keyboards, mice, a C270-class camera, a CP2102 lidar adapter, CH340 and FT232R.
Raw captures and downloaded sources remain in the cache. Component source
records identify download URLs, revisions, hashes, licenses and execution roles.
Tests cover malformed descriptors, packet boundaries, short transfers,
backpressure, detach, stale completion and explicit release.

The native class images link the transport, class and service branches. Each
image record names its hash, Git revision,
accessory, connector, expected result and remaining launch prerequisites.
Missing electrical admission, peripherals or recovery authority blocks a board
run and is listed in the handoff; host checks do not supply that authority.

## Open work

The returning serial probe has qualified the attached full-speed ESP32-S3
on port 3-3. HID, UVC and the UVC JPEG path need runs with their matching
accessories. See [USB status](../status/usb.md#open-work).
