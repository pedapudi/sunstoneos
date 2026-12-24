# Video decoder in the OS image

Applications link `sunstone-a733-os-video-decode` and call the
[decoder API](../include/sunstone_video_decode.h) for JPEG, H.264 or HEVC.
One device owner in the elastic A55 pool serializes open, decode and close.
These calls block and return 1 on success or -1 on refusal or failure. The
image routes INTID 81 to CPU 0. The owner uses the shared encoder and decoder
lifecycle helpers for the DCDC2 rail, clocks, PCK600 row and binding close.
VE0 at `0x01c0e000` uses PCK600 domain 2. See the
[decoder owner](../apps/os/video_decode.c), [video lifecycle helpers](../apps/os/video-unit.c)
and [interrupt routing table](../apps/os/image-tables.c).

An open powers and clocks the decoder and admits its hardware identity.
One open accepts jobs for one codec. To switch, call `ss_video_decode_close`
and check for success before calling `ss_video_decode_open_codec_until` with
`SS_VIDEO_DECODE_JPEG`, `SS_VIDEO_DECODE_H264` or `SS_VIDEO_DECODE_HEVC`.
The owner rejects a different codec while open. Close retires the DMA mappings
before another codec can reuse the engine. Switching releases the previous
codec's frame buffers. The board has reopened JPEG and [switched from JPEG to H.264](status/video.md) after a clean close. The
[linked owner check](../checks/os-vdec-sequence.py) covers sequence
reopen and retention on timeout, stale interrupt or a late fault. A fault
after programming begins makes the decoder unavailable for the rest of
the power lifetime.

Use `ss_video_decode_jpeg_until` to receive the packed pixels and
their dimensions, byte count, status and timing in one request. Keep a
separate writable result for each outstanding call. The owner fills it
only on success, before serving the next request. The separate query
`ss_video_decode_fault` reports the latest service fault, which may
belong to another task.

After success, `ss_video_decode_jpeg_view` checks the result against the
request and returns Y, U and V views into the packed output. The webcam
luma path and G2D use these views without another copy. Keep that storage
intact until the last consumer completes or drains.

Open and decode calls ending in `_until` take absolute system-counter
deadlines in microseconds. Without a job deadline the owner waits for the
completion interrupt or OS stop. The shared quiesce step notifies the
owner, which ends the interrupt wait and retains ownership for fault
close if completion is uncertain. A deadline can expire while the owner
copies pixels. Discard the destination contents if the call returns -1.

## Vendor sequence and the native diff

The reference is the vendor VE driver `cedar_ve.c` and the clock framework (`ccu_gate.c`, `ccu_common.c`, `ccu-sun60iw2.c`) in linux-orangepi 2ac08e8c, the PCK600 domain driver `pck600_domains.c`, the device tree `sun60iw2p1.dtsi` and the operating-point table `sun60iw2p1-cpu-vf.dtsi`. The [PLL design](designs/video-pll.md) and the [platform binding](video-platform.md) derive each step; this table gives the order and the difference.

| Vendor step | Reference | OS image |
| --- | --- | --- |
| Power domain 2 on before any decoder clock or reset changes | genpd attach at probe; delay row and ON command, `pck600_domains.c` 126-142 and 547-569 | The start entry registers a domain-2 row before the scheduler starts. Open requests ON once; the owner writes the delay row and the ON command, or adopts a domain already ON with no write. The binding writes no PCK600 word. |
| VDD-VE on DCDC2 at 800 mV | board schematic v1.2, sheets 2 and 6 | The owner task holds the DCDC2 rail token and requires the owner's DCDC2-verified bit. No PMIC write. |
| Critical MBUS clock gates `0x5c0` bit 0, `0x5e0` bit 14, `0x5e4` bit 18 | `CLK_IS_CRITICAL`, `ccu-sun60iw2.c` 622, 663, 688-692; enable `ccu_gate_helper_enable`, `ccu_gate.c` 213-240 | `0x5c0` and `0x5e0` are read and must be set; `0x5e4` is opened once with the key value `0x40302` ([video-platform.md](video-platform.md#cold-startup-identifies-a-fixed-rom-profile-before-power-on), "The MBUS clock gate"). |
| Reset release (`0xa8c` bit 18), bus gate (`0xa8c` bit 2) | `enable_cedar_hw_clk_reset`, `cedar_ve.c` 368-386; `enable_cedar_hw_clk_module`, 416-472 | The binding releases reset and then enables the bus gate, with readback after each step. |
| Module parent PLL_VE0 (mux 1), divider 1, gate closed | `clk_set_parent` at probe, `cedar_ve.c` 1789; parent list `ccu-sun60iw2.c` 965-981 | `0xa88` selector and divider `0x01000000`, gate closed. |
| PLL_VE0 at 624 MHz with LDO, factors, enable, lock enable, LOCK wait and output gate | `setup_ve_freq`, `cedar_ve.c` 351-366; `ccu_gate.c` 157-211; lock wait `ccu_common.c` 47-64 | Factors `0x00204d00` (N=78, P0=3) written before the enable, as the manual's enable method 2 orders them; one lock wait with the kernel's bounds (three reads in a row with LOCK, at most 100 reads, 3 µs apart, then 20 µs); output gate; readback `0xf9204d00`. |
| Module gate (`0xa88` bit 31) last | `enable_cedar_hw_clk_module`, `cedar_ve.c` 416-472 | The module gate opens last, and `0xa88` reads `0x81000000`. |
| Cold VCU pulse at `0x01c0e804`, bits 0 and 4 set then cleared | `set_vcu_en_regmode_to1_to0`, `cedar_ve.c` 388-405 (`CONFIG_ARCH_SUN60IW2`): read, write with the bits set, read, write with them clear; no readback check | The binding logs the two reads and uses the vendor pulse sequence. Pulse-bit readback is undocumented. It then reads the identity words at `+0xf0`, `+0xe0` and `+0xe4`. |
| Close in order of module gate, bus gate, reset, then PLL_VE0 output gate, lock enable, enable and LDO | `disable_cedar_hw_clk_module`, `disable_cedar_hw_clk_reset`; `ccu_pll_gate_helper_disable`, `ccu_gate.c` 40-69 | Same order in one register-lock hold ([video-platform.md, Close](video-platform.md#close)). |

Open first checks the reset and gate state, the module mode and power status
in `0x1b10`, fabric and parent clocks, the expected ROM register words and
GIC state. The native decoder writes registers only after the power-domain
owner has confirmed ON. The row wait has distinct bounds for supply
verification and domain transition, both capped by the open deadline. If
the row remains pending at the caller's deadline, the binding discards
that deadline so a later open can resume the row request.

## JPEG frames share one open and reuse DMA mappings

Input is a baseline 8-bit YCbCr JPEG with one interleaved scan, up to
16 MiB and 16,384 pixels per side. VE0 produces planar 4:2:0 from either 4:2:0 or horizontal
4:2:2 input. The [4:2:2 programming check](video-codecs.md#instruction-comparisons-verify-preparation-and-programming)
covers register settings and allocation. For a saved 1080p 4:2:2 frame,
the [board replay](status/display-g2d.md#g2d) checked each luma sample
and compared each chroma sample with its reference pair of rows.
The application supplies source and destination ranges from live allocations
obtained through `ss_memory_acquire` and retains both until the request
returns. The owner holds both allocations through the final CPU copy.
The ranges may share a CPU-only allocation if they do not overlap.
The owner copies and parses the JPEG in private cached memory. Only the
private buffers are mapped for DMA.

Masters 6 and 7 share the IOMMU directory. The input span is read-only
and the padded luma and chroma spans are write-only. Each span has its own
guarded device-address range sized to the cached pages it needs. The owner
reuses each buffer until it needs more space. After the preceding frame
drains, the owner retires the old translation before releasing its pages.
The replacement can have a different device address. A request needs room
for the padded planes as well as the application’s packed output.

The owner cleans the input pages for each JPEG. It cleans and invalidates
each entire output allocation after zeroing it, including space that a
larger frame could use. Only the decoder writes those pages between
allocations. The diagnostic image also writes guard bytes and repeats
the clean and invalidate before each job.

The owner enables INTID 81 for the trigger. The handler masks the line and wakes the owner. The owner
acknowledges completion, checks idle status and both IOMMU masters, and
invalidates the output lines. It copies active rows into the application's
packed YU12 extent, which has no DMA padding.

Wrong input, insufficient destination capacity and other job validation
refusals leave the decoder open for later requests. An uncertain mapping
change or a failure once programming starts puts the service in FAULT.
Close checks that INTID 81 is masked. It detaches the masters before stopping
a drained decoder and after reset when a fault may have left it running.
The first picture after reopening must attach both masters again, even
when the backing pages and device addresses match the previous session.
The owner refuses to issue the JPEG trigger without an attachment.
[Two-session replay](status/display-g2d.md#g2d) keeps G2D in the shared
directory across the decoder restart.

The diagnostic image also checks poisoned guards and hashes every frame.
Ordinary images skip those checks and rely on the IOMMU, device status and
cache ownership for completion. The result's digest field is zero in those
images.

## Faults after the first write

The device owner serializes close with open and decode. A fault after the
first hardware write retains the hardware leases. Outside an OS stop, the
service records the fault, becomes unavailable, and attempts close before
answering the failing call. During a stop the quiesce path invokes the same
close. The existing first fault remains available through
`ss_video_decode_fault`.

A successful fault close leaves reset asserted, detaches the IOMMU
translations and settles quiesce. An uncertain binding failure or a close
step that fails readback leaves the service in FAULT. The quiesce record
uses fault site `0x941` with the step in bits 31:24 and the low 24 bits of its
value. See the [failure-return design](designs/failure-return-audit.md#a-faulted-device-service-closes-before-it-reports)
and [binding](video-platform.md#close).

The [fault-return host check](../checks/os-vdec-fault-return.py) exercises
the native owner and quiesce registry, including a queued call or stop
during close, failed close readback and retention after uncertain hardware
failure. This covers lifecycle serialization. At the deadline or stop
boundary, the JPEG path can disarm after the ISR has taken the armed
flag but before it has published completion. The owner can classify that
picture as unfinished and take the fault close. Physical fault recovery
and this interrupt interleaving remain unqualified.

## The programming as batches

The executor writes word 0, then words 2 to 657 in chunks of 64.
Each batch validates its offsets before issuing stores under one hold of
the register mutex. The native writer uses a DSB SY before and after the
batch. The byte write at `0x11b` and trigger at `0x118` use separate writes.
The [cold-start model](../checks/video-cold.py) checks programming values,
chunk boundaries and mutex ownership.

## The board record

The measurement image includes a 6,120-byte
[`vdec_check_record`](../apps/vdec-check/record.h). The first 560 bytes
record the power-domain row, identity, and platform state at open and close,
including the first hardware fault and whether the fault close completed.
The decode section records the picture geometry, buffer IOVAs and mapped
sizes, guard and IOMMU checks, interrupt state, and timing from request to
pixel publication. It carries 661 register writes, including codec
interrupt disable and acknowledgement.

The result carries the first frame’s pixels and the timing of every frame.
The [host decoder](../apps/vdec-check/host.py) verifies the pixels and device
state and can compare the register writes against the cold model after
binding the observed addresses, format and completion status.

## Board stages

The `vdec-check` returning image opens the decoder, verifies a 64-frame
stream of the 520-byte fixture and closes it. The host verifies the first
frame's 2,304 output bytes against the independent reference. The application
overwrites its output between requests and compares each later frame to the
first copy. The report carries the first frame's register record and
request and trigger-to-IRQ times for every frame.

On port 3-1, the owner completed the first request in 642.0 µs from its
receipt of the request through pixel publication. The remaining
requests took a median of 343.8 µs and a maximum of 369.6 µs from application
submission through pixel publication. Their median trigger-to-IRQ time was
12.8 µs. These timings include diagnostic guards and hashing.
Host verification, CPU clock setup, cold open and close are outside the
per-frame measurement. See the [64-frame video record](evidence/video.jsonl).

## Decode an H.264 or HEVC sequence

List `sunstone-a733-os-video-decode` under `LIBRARIES`. The service provides
JPEG by default. To choose codecs, call `sunstone_video_decoder(jpeg h264 hevc)`
before `add_sunstone_application` and omit any codecs the image does not need.
`ss_video_decode_open` selects the first linked codec in the order JPEG, H.264,
HEVC. HEVC needs the pinned parser and
reader sources. Set `SUNSTONE_HEVC_SOURCE` and `SUNSTONE_HEVC_READER_SOURCE`
to the `hevc-decode` and `h264-high` directories under the source cache.

Call `ss_video_decode_sequence_until` with complete Annex B pictures and
room for consecutive outputs. Start a stream with parameter sets and an
IDR picture. Each P picture references its predecessor, including across
calls on one open. Serialize submissions to preserve stream order.
Close before changing coded dimensions. The [API](../include/sunstone_video_decode.h)
reports the visible width, height and byte count per picture.

| Codec | Input | Output per picture | `first_picture_bytes` |
| --- | --- | --- | --- |
| H.264 Baseline or High | Up to 16 progressive pictures per call, coded through 1920 × 1088 | Packed YU12, 3 bytes per 2 visible pixels | 0 |
| HEVC Main 8-bit | VPS, SPS, PPS and IDR with optional P, then one P per call | Packed NV12, 1.5 bytes per pixel | Input length for IDR alone, P start code offset for a pair, zero for continuation |

H.264 accepts one CAVLC slice per picture. It supports one short-term
reference, consecutive frame numbers, picture order count type 2 or
type 0 with counts increasing by two, and the High profile 8×8 transform
used by the board encoder. Omit repeated parameter sets or keep their
decoded settings unchanged. The owner checks every header before
programming VE0 and keeps both coded frame slots for prediction.
For 1920 × 1080 output it retains 1088 coded rows and copies only
the visible rows, totaling 3,110,400 bytes.

The [returning application](../apps/vdec-check/return-check.c) takes
`/input/stream`. For H.264 use an IDR and two P pictures. The application first
decodes the embedded 48 × 32 JPEG and closes VE0. The host checks its
2,304 YU12 bytes separately from the H.264 pictures. The VGA group comes
from [`fixture('vga')`](../checks/os-vdec-sequence.py). For 720p High use
the first 74,384 stream bytes from VE1 run `1796829691347889894-77fe8b17`.
The 1080p group uses the first 184,318 bytes of the full HD H.264 fixture.
The host compares packed YU12 against FFmpeg's decoded pixels, including
the cropped final rows. The board's High stream enables the 8×8 transform
in AVC_PPS bit 0 (`h264_hal.h`). It follows the same power and interrupt
sequence as Baseline. The two frame slots use the coded dimensions.

For HEVC use the `stream` file that
[`hevc-decode-model.py`](../checks/hevc-decode-model.py) generates.
It starts with three little-endian 32-bit offsets to the P start codes,
measured from the start of the 2048 × 1080 Annex B stream that follows.
The application submits the IDR and first P together, then each remaining
P separately on the same open. Each continuation reuses the older of the
two frame slots. The [host decoder](../apps/vdec-check/return-host.py)
checks the packed NV12 digest for each call against FFmpeg.
