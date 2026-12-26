# Recorded Bayer processing through ISP0

The [ISP0 driver](../drivers/camera/a733_isp0.c) implements configuration,
one-shot triggering, completion checks and rearm for a retained input and
output mapping. No current OS image links it. The CSI service uses ISP1
pass-through for live capture. Neither sensor uses the ISP600 image
processing path. [Camera integration](camera.md)

## Replay processes one frame from memory

The A733 TOP DDR reader supplies a recorded BGGR12 frame to ISP600
channel 0. Pass width and height to `a733_isp0_init` before generating
parameters. Width must be a multiple of 16 from 192 through 4224 and
height must be even from 128 through 4224. The input uses little-endian
16-bit containers with a stride of twice the width. Leave 64 zero bytes
after the payload for prefetch. The NV16 buffer holds two planes with
a stride equal to the width. The second starts at `uv_offset`.
ISP600 uses the pinned default coefficients with optional
processing and automatic exposure, focus and white balance disabled.
VIPP0 runs at unity.

A caller must own TOP, ISP0, VIPP0 and DMA0, set up the VI and IOMMU clocks,
and keep the input, parameters and output mapped. TOP and camera DMA use
IOMMU master 1. ISP parameter traffic uses master 2. Reserve the six spans
from `a733_isp0_init` in the [shared directory](iommu.md) and attach them
together for both masters. Before triggering TOP, the driver verifies
the armed DMA channel, both destination addresses and clear status.
Completion requires ISP save and load, VIPP load, TOP one-shot completion,
fresh DMA capture done and idle capture. Leave DMA status latched through
the first rearm step. Scan both masters for faults and establish transaction
drain before returning memory. [Driver interface](../include/a733_isp0.h) and
[rearm contract](../drivers/camera/isp0-replay.h)

The [parameter check](../checks/isp0-reference.py) compares the generated
image with setters from the pinned source. The
[CPU pixel checker](../tools/isp0-pixel-reference.py) uses FFmpeg for Bayer
interpolation, color conversion and per-plane error reporting against an
NV16 capture. Pass `--width` and `--height` for sizes other than 640 × 480.
Set the color range and allowable component error before a
comparison. The available source leaves ISP600 interpolation and rounding
unspecified, so the independent comparison cannot establish algorithmic
equivalence by itself. [Initialization provenance](../drivers/camera/isp0-sources.json),
[replay provenance](../drivers/camera/isp0-replay-sources.json) and
[CPU reference provenance](../drivers/camera/isp0-reference-sources.json)

## Replay lacks a safe release condition

The privileged [camera owner](../apps/os/camera.c) would have to exclude
live CSI capture for the entire replay. Both routes use VIPP0, capture
DMA0 and the same clock and reset controls. The driver checks the MBUS
reset state and opens the ISP and VIPP clocks before reading either block
(manual §§16.1.8.3–4). It sets ISP parameter readiness before enabling
capture. The [host check](../checks/isp0-reference.py) covers this order,
address reservation beside another master and stale DMA completion.
It models register status without issuing memory transactions.

The [A733 manual](../sources.lock.json) and the pinned VIN sources above
distinguish local completion from the conditions needed to return memory.

| Block | Available observation | Remaining uncertainty |
| --- | --- | --- |
| TOP | With zero extra cycles, hardware clears `PTN_START` after one pattern (manual §16.1.9.2). | The manual gives no completion signal for outstanding prefetch reads. |
| ISP0 | The driver checks parameter save and load. The vendor's `sunxi_isp.c` checks internal processing and SDRAM write states at shutdown only in offline mode (lines 1020–1039). | Replay uses online mode. The offline wait can expire with a warning and gives no guarantee for pending writes. |
| VIPP0 | Parameter load completes on bit 8. Capture disable can wait for a frame boundary ([scaler source](../drivers/camera/sensor-sources.json), `sunxi_scaler.c` lines 904–912). | A one-shot input need not supply another boundary. Load completion alone cannot establish capture shutdown. |
| Capture DMA0 | Capture done and capture in progress are distinct flags (manual §§16.1.14.35–37). | Neither flag specifies when the last write response arrives. |
| IOMMU | Scan master 1 for TOP, VIPP and output and master 2 for ISP parameters. The [owner](../drivers/iommu/a733_iommu_owner.c) records faults before switching to bypass. | A clean scan cannot establish that all transactions and page walks have finished. Detach requires drained masters. |

On a configuration refusal, report the zero-based `index`, `last_address`
and `last_read` together. The entry check and the capture write can both
read `0x8201` at `0x05900020`. The pinned `bsp_isp_capture_start` sets both
DMA feedback bits. The driver checks both after the write. See
[replay record `1793564843562209133-fdcb38e3`](evidence/camera-isp.jsonl).

## Physical processing requires an OS replay caller

A standalone idle control on port 3-3 configured 324 MHz from PLL_VIDEO0
and restored the entry PLL and reset words. It processed zero frames and
received zero device interrupts. The replay run refused configuration
before trigger and returned through the watchdog. Physical IRQ delivery,
pixel output and repeated capture remain open.
[Board evidence](evidence/camera-isp.jsonl)

Integrate replay with a privileged OS owner and establish a finite stop
and retirement condition for TOP reads, ISP/VIPP parameter traffic,
output writes and IOMMU page walks. Use a fixed input to complete one
frame by IRQ, check both masters and compare the returned pixels. Reuse
the same mapping for repeated capture only after verifying fresh
completion and ownership each time. This replay milestone needs no camera
module. Live ISP0 processing also requires an online sensor route and
sensor-specific image controls.
