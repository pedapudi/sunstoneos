# G2D in the OS image

The A733 2D Graphics accelerator (G2D, register base `0x05440000`) offloads
rectangular pixel operations from the CPU. Internally, G2D contains two
sub-engines sharing one clock, one Input-Output Memory Management Unit (IOMMU)
master (`10`) and one interrupt line (`INTID 83`). The **mixer** performs
color fills, alpha-aware blits, scaling and YUV-to-RGB color-space conversion
by executing a 4 KiB Register Command Queue (RCQ) page in memory. The
**rotator** performs byte-exact rectangular copies, 90-degree-step rotations
and axis flips through direct register writes.

The OS image runs one privileged owner task ([`apps/os/g2d.c`](../apps/os/g2d.c))
that serializes all application calls to
[`include/sunstone_g2d.h`](../include/sunstone_g2d.h). Calling `ss_g2d_open`,
`ss_g2d_run` or `ss_g2d_close` blocks the caller until the owner returns `1`
on completion or `-1` on refusal or fault. The owner performs all register
access, manages cache maintenance and IOMMU mappings, and wakes from the
`INTID 83` interrupt handler. The shared power-domain owner supplies `DE_SYS`
(PCK600 power domain 1). See [current G2D qualification](status/display-g2d.md#g2d).

Callers can supply an absolute monotonic system-counter deadline in
microseconds through `ss_g2d_open_until` and `ss_g2d_run_until`. Passing `0`
sets no caller deadline, letting the call wait until completion or OS
shutdown. An OS stop request wakes the owner during open or job waits. If a
job is still in flight, the owner attempts to stop and reset G2D before
detaching IOMMU master 10.

```c
struct ss_g2d_info info;
struct ss_g2d_done done;
struct ss_g2d_closed closed;
if (ss_g2d_open(&info) == 1) {
    struct ss_g2d_job job = {
        .op = SS_G2D_ROTATE,
        .source = { .base = (uint64_t)(uintptr_t)src, .format = 0,
                    .width = 96, .height = 40, .stride = 96 * 4 },
        .output = { .base = (uint64_t)(uintptr_t)dst, .format = 0,
                    .width = 40, .height = 96, .stride = 40 * 4 },
        .w = 96, .h = 40, .degrees = 90,
    };
    (void)ss_g2d_run_until(&job, &done, ss_counter_ticks() / 24u + 100000u);
    (void)ss_g2d_close(&closed);
}
```

## Vendor sequence and the native diff

The register sequence adapts the vendor Linux `g2d_rcq` driver in
`linux-orangepi` revision `2ac08e8c` (`bsp/drivers/g2d/g2d_rcq`, hashes in
the adjacent `source-identities.json`), the Clock Control Unit (CCU) driver
`ccu-sun60iw2.c` and the `g2d@5440000` device-tree node in `sun60iw2p1.dtsi`.

| Vendor step | Reference | OS image |
| --- | --- | --- |
| Attach to PCK600 domain 1 before clock or reset writes | `genpd` attach at probe (`pck600_domains.c` lines 104–155) | Startup registers a domain-1 row before the scheduler starts. Open waits for `DCDC2` verification until `a733_power_supply_deadline`, reads domain state, requests ON and waits until `a733_power_row_deadline` (PCK600 bound plus two 1 ms ticks, 12,000 µs total), both clipped to the open deadline (`include/a733_power_domains.h`). An already-ON domain is adopted with no write. OS stop wakes both waits (`os_owner_domain_hold` and `os_owner_domain_on` in `apps/os/device-owner.c`). |
| Deassert G2D reset (`0xa44` bit 16) | `g2d_clock_enable`, `g2d.c` lines 580–586 | Same, under the shared CCU register lock, with readback. |
| Deassert shared `DE_SYS` reset (`0xa74` bit 16) | `g2d.c` lines 587–593 and 1534 (optional shared reset) | Same. |
| Enable `DESYS` Memory Bus (MBUS) and Display Engine (DE) Advanced High-performance Bus (AHB) gates (`0x5e0` bit 11, `0x5c0` bit 5) | `g2d.c` lines 599–602, both marked `CLK_IS_CRITICAL` (`ccu-sun60iw2.c` lines 597–600 and 673–676) | Left unwritten because the power-domain owner already verifies both critical gates open before admitting the domain row. |
| Set module clock to 300 MHz from `PERI0_300M` | `assigned-clock-rates` in `sun60iw2p1.dtsi`, applied with gate off | With the gate off, open writes `0x0` (mux 0, divide by 1) to CCU `0xa40`. Open never programs `PLL_PERI0` and refuses unless CCU `0xa0` shows it enabled and locked at 1,200 MHz with the 300 MHz output gated on. |
| Enable bus gate (`0xa44` bit 0), then module gate (`0xa40` bit 31) | `g2d.c` lines 607–610 | Same, verifying `0xa40 == 0x80000000`. |
| Open engine-local gates and resets | `g2d_bsp_open`, `g2d_top.c` lines 62–72 | Sets `0x00 |= 3`, `0x04 |= 3`, `0x08 |= 3` and `0x18 |= 1`, reading each back. |
| Close module gate, bus gate, G2D reset and `DE_SYS` reset | `g2d_clock_disable`, `g2d.c` lines 642–669 | Same order. The last `DE_SYS` user asserts `DE_SYS` reset via `os_de_sys_put` ([sharing DE_SYS](os-device-services.md#sharing-de_sys)) only when display and deinterlace hold no uses. Critical gates and domain 1 stay on. |
| Clear engine-local gates at close | `g2d_bsp_close`, `g2d_top.c` lines 74–84 | Omitted after bus gating because asserting the G2D bus reset clears those registers. Close clears RCQ interrupt enables (`0x20` bits 4 and 6) before gating clocks. |

Open adds four read-only entry checks before its first hardware write.

- CCU `0xa44 & 0x10001` reads `0` (bus gate closed and G2D reset asserted).
- `INTID 83` is neither pending nor active in the Generic Interrupt Controller Distributor (`GICD_ISPENDR2` and `GICD_ISACTIVER2` bit 19).
- If the module clock is already gated on, it already reads `0x80000000`.
- The power-domain owner's read-only domain-1 check passes, confirming both critical gates and the Power Policy Unit (PPU) bus clock (`R_CCU 0x1ac` bit 0) are open, and policy and status agree at `0` (OFF) or `8` (ON).

A failed entry check leaves G2D closed without changing hardware. Any failure
after an engine write records its step and detail for `ss_g2d_fault`, marks
the service faulted and invokes the close sequence. During an OS stop, a job
fault is reported to quiesce only if close also fails, allowing an interrupted
job to settle cleanly when close restores G2D to idle. See
[fault-return check](../checks/os-g2d-fault-return.py).

## The open record

`ss_g2d_open` populates `struct ss_g2d_info` (magic `G2DT`, 392 bytes). It
records 23 platform register words both before the first write (`entry`) and
after open (`after`), covering `PLL_PERI0`, G2D, `DE_SYS`, DE and
deinterlacer (DI) clocks, critical bus gates, the PPU clock, domain-1 policy,
status and delay words, IOMMU gates, and `INTID 83` enable, pending and active
bits. It also stores 11 G2D-local registers (including the version word at
`0x10`), open timestamps, and the domain-1 `struct ss_g2d_transition` copied
from the power-domain owner (`commands == 0` when adopting an ON domain, or
all zero on refusal). Older records with magic `G2DI` are rejected by
[`apps/g2d-check/host.py`](../apps/g2d-check/host.py). Bit 8 of domain-1
policy and status is logged in `pck_bit8` for observation only.

The record also logs supply verification timing. `verify_at_us` is the earliest
power-owner timestamp at which rail verification may begin, `verified_seen_us`
is the first time open observed `DCDC2` verified (an upper bound because the
power owner keeps no verification timestamp of its own), and `settled_supply`
is `1` when startup marked the supply settled.

## The supply verification wait

The power-domain owner verifies `DCDC2` and `DCDC4` once per boot. By default
it waits `A733_POWER_SUPPLY_SETTLE_US` (5,160 µs, covering a 1,000 µs enable
delay and a 1,040 mV ramp) after its first step unless a consumer calls
`a733_power_domains_settled_supply()` beforehand. Both G2D and NPU startup
make that call because no rail in the OS image is ramping at startup for three
reasons.

- **No OS task writes `DCDC2`.** Every `DCDC2` user (G2D, NPU, PCIe and USB2)
  takes a shared read-only rail lease.
- **Both `DCDC4` writers cover their own settle times.** The GPU platform
  raises `DCDC4` from 800 mV to 960 mV under an exclusive lease
  (`drivers/gpu/a733_gpu_platform.c`) and waits its own settle before powering
  GPU domain 5. The GPU performance service changes `DCDC4` only after
  `A733_POWER_SUPPLY_DONE`.
- **Boot writers finish long before OS entry.** Vendor `boot0` configures
  `DCDC2` and `DCDC4` at power-on, and any earlier image from the same power
  cycle finishes seconds before USB upload completes.

The verifier checks each rail's enable bit and voltage selector (`800 mV` for
`DCDC2`, and `800 mV` or `960 mV` for `DCDC4`) without measuring live analog
voltage. G2D's power domain depends on `DCDC2` alone.

## Operations

`ss_g2d_run` submits one `struct ss_g2d_job` to the open engine. Each
`struct ss_g2d_surface` names an allocation `base` from `ss_memory_acquire`,
an `offset`, `width`, `height`, `stride` and pixel `format`. The owner maps
each distinct allocation for IOMMU master 10.

The mixer accepts fill or blit rectangles up to 2,048 × 2,048 pixels (A733
User Manual §14.5). Full surfaces can be larger as long as all rows including
padding fit inside the allocation. A 1920 × 1080 frame fits in one job, while
larger frames must be split into tiles.

- **Fill (`SS_G2D_FILL`)** writes a 32-bit `ARGB` color into a rectangle of an
  `ARGB8888` output surface.
- **Blit (`SS_G2D_BLIT`)** copies a rectangle from source to output and
  converts among the eight 32-bit RGB channel orders (`0` for `ARGB8888`
  through `7` for `BGRX8888`). Source and output may share an allocation if
  their rectangles are disjoint. Matching the vendor's `g2d_bsp_bitblt`, pipe
  0 enables fill color (`blender 0x00` bit 0, fill color `0` at `0x10`) with
  straight (un-premultiplied) alpha and per-pixel alpha mode 0, while the
  native path uses `COPY` (`0x00010001`) where the vendor uses `SRCOVER`
  (`0x03010301`) with pipe 1 disabled in both. As a result, any source pixel
  with alpha `0` writes `0x00000000` (run `445859c1`). Blit treats alpha as
  coverage for UI composition. What format conversions write into unused `X`
  bytes (formats 4 through 7) remains unqualified on hardware.
- **Rotate (`SS_G2D_ROTATE`)** copies a rectangle through the
  [rotate module](#rotate-module) with a clockwise turn of 0, 90, 180 or 270
  degrees followed by optional output-space flips (`SS_G2D_FLIP_H`,
  `SS_G2D_FLIP_V`). Because it bypasses the blender, it preserves every byte
  including RGB channels of alpha-zero pixels. Source and output must share
  one RGB format, with width and height swapped for 90 and 270 degrees.
  Invalid angles, flip masks above 3, format mismatches or nonzero colors are
  rejected before mapping. See [first rotate stage](#first-rotate-stage).
- **Convert (`SS_G2D_CONVERT`)** converts and scales a rectangle from `YU12`,
  `NV12`, `NV16` or packed 4:2:2 YUV to any of the eight 32-bit RGB orders through the
  mixer's video layer and scaler ([camera-frame conversion](#camera-frame-conversion)),
  selecting one of four Color Space Conversion (`csc`) tables. Use `ARGB8888`
  for a verified opaque alpha byte.

Select between rotate and blit based on whether the alpha byte carries data or
coverage.

- **Exact 32-bit copy.** Use `SS_G2D_ROTATE` at 0 degrees when the alpha byte
  carries payload data (such as packed sensor words or raw camera words).
  Rotate requires an output stride divisible by 8 bytes, 4-byte-aligned
  origins and identical source and output formats. Violating the stride rule
  refuses at step 50 with detail 3 before any register write.
- **Alpha-coverage copy or RGB reorder.** Use `SS_G2D_BLIT` for graphics
  composition or RGB byte-order conversion, where alpha-zero pixels zero out
  to `0x00000000`.

Before launch, the owner cleans and invalidates CPU cache lines touching the
output rectangle (cleaning first preserves neighboring bytes sharing an edge
cache line) and cleans lines touching every source plane rectangle, using one
barrier pair per plane. After completion, it cleans and invalidates the output
rectangle again so the application reads fresh Direct Memory Access (DMA)
bytes. Callers must keep both allocations live and leave the source bytes and
every 64-byte cache line overlapping the output rectangle unwritten until the
call returns or fault drain completes. The owner holds both allocations in the
memory ledger through completion and cache handback, retaining them on fault
until close stops DMA. See [linked operation check](../checks/os-g2d-operation.py).

| Vendor step | Reference | OS image |
| --- | --- | --- |
| Build RCQ command blocks | `g2d_fillrectangle`, `g2d_mixer.c` lines 83–135 (`g2d_vlayer_set`, `g2d_ovl_v_fc_set`) | `a733_g2d_commands_at` (`drivers/g2d/a733_g2d.c`) or `a733_g2d_convert_commands` writes commands with device I/O virtual addresses (IOVAs) into a non-cacheable 4 KiB command page. |
| Map buffers in IOMMU | `iommus = <&mmu_aw 10 1>` | First job after open calls `os_iommu_attach` (`apps/os/iommu.h`) mapping output read-write, source read-only (or sharing output's read-write mapping if in the same allocation) and the command page read-only. Later jobs reuse matching mappings and swap changed regions. |
| Clear update, set RCQ address and length, enable IRQ and launch | `g2d_mixer_apply`, `g2d_mixer.c` lines 996–1030 | Writes `0x28 = 0`, checks `0x28` bit 0 and `0x100` bit 31 clear, writes `0x20 = 0` and `0x24 = 1` verifying bit 0 clear, loads `0x2c = rcq_iova`, `0x30 = 0`, `0x34 = 128`, enables `0x20 = 0x10` and launches `0x28 = 1`. Bit 2 of `0x24` (`cfg_finish`) stays sticky high on hardware (run `2b77c3eb`) and its enable (`0x20` bit 6) stays off. |
| Wait for task end | `g2d_wait_cmd_finish`, `g2d.c` lines 778–800 (100 ms per frame) | Blocks on owner task notification ([notifications.md](notifications.md)) until `INTID 83`, OS stop or caller deadline. Timeout disarms the interrupt handler, faults and runs fault close. |
| Service interrupt | `g2d_handle_irq`, `g2d.c` lines 802–812 (`g2d_top.c` lines 95–100 and 133–140) | `os_g2d_irq` (compiled with `-mgeneral-regs-only`) writes `0x24 = 1`, pulses `0x08` bit 0 low then high, and wakes the owner. An unarmed interrupt masks `INTID 83` and increments `stray`. The next job verifies the mask, retires both block sources and clears distributor pending state before rearming. |

Admission errors that leave the engine idle and the IOMMU clean (invalid
arguments, command-build failure or pre-launch cache errors) refuse with `-1`,
record their step and value in `ss_g2d_fault` and leave the service open.
Calling `ss_g2d_run` while closed refuses without overwriting an earlier fault
record. Failures after engine state can change (busy engine, launch readback
mismatch, timeout, bad interrupt status, IOMMU fault or failed attach/map)
fault the service.

On a fault, the owner immediately runs close before returning `-1`. Explicit
`ss_g2d_close` or OS stop can retry a close that failed earlier. When G2D's
bus clock and reset are open, fault close stops hardware while master 10 is
still confined by the IOMMU.

1. Clear `0x20` bits 4 and 6 (interrupt enables) and disable `INTID 83` in the
   GIC distributor, verifying it disabled.
2. Clear `0x28` bit 0 (RCQ update), matching `g2d_mixer_apply`.
3. Pulse `0x08` bits 0 and 1 low then high with readback to reset both mixer
   and rotator AHB logic (`g2d_bsp_reset`, `g2d_top.c` lines 86–93).
4. Verify the engine reads idle (`0x28` bit 0 and `0x100` bit 31 clear).
5. Detach IOMMU master 10 whenever the IOMMU owner records it attached
   (including after a partial attach failure).
6. Close module and bus gates and assert G2D reset.

The shared parent-clock lease and domain-1 row remain held across close. If a
close step fails, local resources remain held too, and a failed job return
alone does not prove DMA drain. `ss_g2d_fault` preserves the first failure,
and a failed stop-close reports at fault site `0x931`. Host tests
([`checks/os-g2d-operation.py`](../checks/os-g2d-operation.py)) cover close
after timeout, launch mismatch and attach fault. Physical recovery from
non-draining faults and mixed mixer/rotator failures remains open.

`ss_g2d_run` returns a 248-byte `struct ss_g2d_done` (magic `G2DD`) holding
mixer status and reset words, IOMMU attach snapshot, prefetch registers and
master-10 fault record, stray-interrupt counts and first stray status word,
IOVA and physical addresses, submission/launch/IRQ/done counter timestamps,
and (for rotate jobs) `ROT_CTL`, `ROT_INT` and `ROT_TIMEOUT` readbacks.

## Copy paths

Blit applies alpha coverage and turns alpha-zero pixels into `0x00000000`. No
tested blender configuration preserved RGB values at alpha zero. Use a
0-degree rotate for exact copies of disjoint 32-bit rectangles. See
[blit and rotator evidence](evidence/display-g2d.jsonl).

## Rotate module

The G2D rotate module copies a rectangle with 0, 90, 180 or 270 degrees of
clockwise rotation and optional horizontal and vertical flips while bypassing
the blender. The reference is `g2d_rotate_set_para` in `g2d_rotate.c`
(`linux-orangepi 2ac08e8c`, `CONFIG_G2D_ROTATE=y`).

Unlike the mixer, the rotator is programmed by direct register writes starting
at `G2D + 0x28000` (`0x05468000`, inside the kernel's Device-nGnRnE first-GiB
mapping). [`a733_g2d_rotate_words`](../drivers/g2d/a733_g2d_rotate.c) emits
the 24 register writes in the vendor's order.

- **Control word (`ROT_CTL`).** Mode 1, clockwise degree code in bits 5:4
  (`0` to `3`), vertical flip in bit 6 and horizontal flip in bit 7.
- Input format, input size (`(h - 1) << 16 | (w - 1)`, 13 bits each), three
  plane pitches and three 40-bit plane addresses (low 32 bits plus high byte).
- Output size (with `w` and `h` swapped for 90 and 270 degrees), three pitches
  and three addresses.
- `ROT_INT = 0x10000` to enable the finish interrupt.
- `ROT_CTL` again with start bit 31 set.

For single-plane formats, unused plane addresses are written as zero. Before
writing any register, the builder checks 4-byte alignment on both rectangle
origins, 8-byte alignment on output pitch, rectangle bounds inside each
stride, 40-bit address limits and dimensions from 1 through 4,096 pixels
(A733 User Manual §14.5). [`checks/g2d-rotate-words.py`](../checks/g2d-rotate-words.py)
compares all 24 words against the vendor function across four angles, four
flip combinations, three formats and five geometries including 40-bit
addresses.

The rotator shares clock gates, resets, IOMMU master 10 and `INTID 83` with
the mixer. Because `INTID 83` is level-triggered and only one sub-engine runs
at a time, `os_g2d_irq` dispatches by the armed engine kind
([`include/a733_g2d_irq.h`](../include/a733_g2d_irq.h)). If the unarmed
sub-engine asserts finish (a stray interrupt), the handler clears that block's
interrupt-enable bit (`0x20` bit 4 for mixer, `ROT_INT` bit 16 for rotator)
without clearing its status bit, logs the stray count and status word, and
leaves the active job armed. Masking prevents an interrupt storm while
preserving status for close. [`checks/g2d-irq-dispatch.py`](../checks/g2d-irq-dispatch.py)
verifies dispatch logic and level-triggered re-entry counts across stray
scenarios.

During a rotate job, the owner validates bounds, maps memory, builds the 24
words, performs cache maintenance, clears `ROT_INT` status (`ROT_INT = 1`) and
verifies bit 0 clear, writes the first 22 words and reads back `ROT_CTL`, arms
the handler for rotate, writes `ROT_INT` enable and `ROT_CTL` start, and waits
for completion or deadline. The handler clears `ROT_INT` by writing back the
status word without touching mixer registers or pulsing mixer reset.

[`checks/os-g2d-operation.py`](../checks/os-g2d-operation.py) exercises the
linked rotate code and interrupt handler against a register model covering all
four angles and flip combinations, mixed fill/rotate/blit/rotate sequences,
cross-block stray interrupts, timeout fault at step 62 and zero-write
refusals.

### First rotate stage

The [rotation fixture](../apps/g2d-rotate/main.c) rotates a 96 × 40 `ARGB8888`
rectangle containing alpha-zero pixels through 0, 90, 180 and 270 degrees. On
board port 3-1, all four rotations produced exact copies with clockwise
90-degree orientation
([record `1794743298175050163-4ed14c80`](evidence/display-g2d.jsonl)).

Stage 14 on port 3-3 also verified horizontal, vertical and combined flips at
0 degrees, switching `INTID 83` from rotator to mixer (for a blit) and back.
Only the blit zeroed alpha-zero pixels, every output byte matched, and both
allocations were released after close. The
[host decoder](../apps/g2d-rotate/host.py) verified padding, interrupt order
and mapping reuse
([record `1797953051433210161-f7230e9b`](evidence/display-g2d.jsonl)).

### Flips after a clockwise quarter turn

Flips apply in the rotated output coordinate system. For a source pixel
`(x, y)` inside a `w × h` crop (zero-indexed), a clockwise 90-degree rotation
places it at `(h − 1 − y, x)`. Adding `SS_G2D_FLIP_H` reverses output columns
to `(y, x)`, and adding `SS_G2D_FLIP_V` reverses output rows to
`(h − 1 − y, w − 1 − x)`.

On port 3-3, both 40 × 96 `ARGB8888` outputs matched every pixel, with Cyclic
Redundancy Check (CRC-32) `616454fd` for horizontal flip and `df75d94e` for
vertical flip (input-order flips would swap those two outputs). Flips at 180
and 270 degrees and combined two-axis flip at 90 degrees remain unqualified.
See [quarter-turn record `1797956143671677583-b61356af`](evidence/display-g2d.jsonl).

## Camera-frame conversion

`SS_G2D_CONVERT` converts and scales a YUV decoded JPEG or camera frame into
32-bit RGB in a single hardware job. For example, output format `1`
(`ABGR8888`) stores bytes in `R, G, B, A` memory order. Consumers needing
24-bit RGB or floating-point normalized tensors still unpack from the 32-bit
output.

### Source format and the job

Choose the format by plane layout and chroma sampling.

- **Planar 4:2:0 (`SS_G2D_FORMAT_YU12`, also called `I420`, code `0x2a`).**
  Width and height must be even, and all three planes sit in one allocation.
  `Y` starts at `offset` (`stride >= width`), `Cb` starts at `chroma_offset`
  after `Y`, and `Cr` starts `chroma_stride * (height / 2)` bytes after `Cb`.
  Each chroma plane holds `height / 2` rows of `width / 2` bytes. For padded
  buffers, set `height` to the stored row count and `h` to the active crop
  height. After [JPEG decode](../include/sunstone_video_decode.h), a
  1920 × 1080 packed active output uses `stride = 1920`,
  `chroma_offset = offset + 1920 * 1080` and `chroma_stride = 960`. Because
  every stride must be a multiple of 4 bytes, tightly packed `YU12` requires a
  width divisible by 8. Select `SS_G2D_CSC_BT601_FULL` for full-range JPEG
  input, as buffer layout alone does not specify the color matrix.
- **Semi-planar 4:2:0 (`SS_G2D_FORMAT_NV12`, code `0x28`).** Each 2 × 2
  group of luma samples shares one Cb, Cr pair. Both dimensions must be even.
  The planes must fit without overlap in one allocation. They can have
  different strides. For tightly packed [HEVC output](video-decode-os.md)
  with width divisible by four, set both strides to the visible width and
  `chroma_offset = offset + width * height`. For other even widths, copy
  each row into a buffer with aligned strides before conversion.
- **Semi-planar 4:2:2 (`SS_G2D_FORMAT_NV16`, code `0x24`).** Luma `Y` starts
  at `offset` (`stride >= width`), and interleaved `U`/`V` pairs start at
  `chroma_offset` in the same allocation (`chroma_stride >= width` rounded up
  to even), with one `U, V` pair per two horizontal pixels on every row.
- **Packed 4:2:2 (`SS_G2D_FORMAT_YUYV`, `UYVY`, `YVYU` and `VYUY`, codes
  `0x20`–`0x23`).** One plane at `offset` uses 2 bytes per pixel
  (`stride >= 2 * width`), packing two pixels' luma and shared chroma into
  every 4 bytes in the byte order named.

All offsets and strides must be multiples of 4 bytes. RGB and packed surfaces
must set `chroma_offset` and `chroma_stride` to `0`. Conversion reads `w × h`
at `(sx, sy)` and writes `ow × oh` at `(dx, dy)`. Keeping `sx` even preserves
horizontal chroma pair alignment.

Before mapping memory, the owner runs three admission checks.

- **Step 48** validates source format, `csc` table (`1`–`4`), even `sx` (and
  even `sy` for `YU12` and `NV12`), even `w <= 2048` for packed formats, zero
  `degrees`/`flip`/`color` for convert, zero `ow`/`oh`/`csc` for non-convert
  jobs, and zero `reserved`.
- **Step 49** requires an RGB output, checks every plane inside its allocation
  and row width, rejects odd dimensions or overlapping planes for either 4:2:0 format, and
  rejects nonzero chroma fields on RGB or packed surfaces.
- **Step 50** checks rectangle bounds and verifies that the output rectangle
  is disjoint from every source plane (and from the gap between `Y` and `Cb`
  in `YU12`).

In `sunxi-g2d.h`, Allwinner names bytes from most significant to least
significant inside a 32-bit little-endian word (the same convention where
`ARGB8888` stores `B, G, R, A` in memory). Under that convention, hardware
code `0x24` (`G2D_FORMAT_YUV422UVC_V1U1V0U0`) stores `U0, V0, U1, V1` (`NV16`,
verified in stage 7) while `0x25` is `NV61`, and codes `0x20`–`0x23` store
`YUYV`, `UYVY`, `YVYU` and `VYUY` in memory (verified in
[packed conversion stage](#packed-conversion-stage)).

The four `SS_G2D_CSC_*` tables convert YUV to full-range (`0`–`255`) RGB.

| Table | Source | Y coefficient |
| --- | --- | --- |
| `SS_G2D_CSC_BT601_LIMITED` | BT.601, Y 16 to 235, chroma 16 to 240 | 255/219, 1.164 (1192) |
| `SS_G2D_CSC_BT601_FULL` | BT.601, Y and chroma 0 to 255 | 1.0 (1024) |
| `SS_G2D_CSC_BT709_LIMITED` | BT.709, Y 16 to 235, chroma 16 to 240 | 255/219, 1.164 (1192) |
| `SS_G2D_CSC_BT709_FULL` | BT.709, Y and chroma 0 to 255 | 1.0 (1024) |

Hardware computes each RGB channel as `(cy * Y + cu * U + cv * V + k) >> 10`
clamped to `0`–`255`, with signed 13-bit coefficients and a signed 20-bit
offset `k`. [`tools/g2d-csc-tables.py`](../tools/g2d-csc-tables.py) generates
[`include/a733_g2d_csc_tables.h`](../include/a733_g2d_csc_tables.h) from
ITU-R BT.601-7, ITU-R BT.709-6 and ITU-T H.273, scaling coefficients by 1,024
rounded to nearest and adding `+512` to `k` so the hardware's truncating shift
rounds to nearest.

### Vendor conversion path and the native diff

[`a733_g2d_convert_commands`](../drivers/g2d/a733_g2d_convert.c) builds the
mixer RCQ page after the vendor's `g2d_bsp_bitblt` (`G2D_BLT_NONE`,
`g2d_mixer.c` lines 304–371), with one key correction to color conversion.

- **Video layer `V0`** (`g2d_vlayer_set`, `g2d_ovl_v.c` lines 244–335) sets
  format, plane addresses, pitches and crop rectangle.
- **Coarse decimation** (`g2d_ovl_v_calc_coarse`) triggers when `w >= 8 * ow`
  or `h >= 4 * oh`, capping scaler input width at 2,048. Packed 4:2:2 formats
  never use coarse decimation (`g2d_ovl_v.c` lines 88–95), capping packed crop
  width at 2,048 pixels.
- **Video scaler** (`g2d_vsu_para_set`, `g2d_scal.c`) runs for every YUV
  source even at 1:1 scale. `NV16` uses control word `0x10101`, full-rate luma
  steps, half-rate horizontal chroma step, full-rate vertical chroma step,
  `lan2coefftab32_full` filter banks and phase 0.
- **Blender and `csc0`** configure `SRCOVER` (`0x03010301`), ROP `0xf0`,
  `ch3_index0 = 0x41000` and pipe 0 enabled (`0x101`). The native builder
  converts at pipe 0's input (`csc0`, 12 words at `blender + 0x110`) and sets
  `out_color = 0` so the blender runs in RGB and preserves luma 0 through 15,
  avoiding the luma-16 floor of `g2d_bsp_bitblt`'s YUV blend and `csc2` path
  ([second conversion stage](#second-conversion-stage)).
- **Write-back** (`g2d_wb_set`) sets output RGB format, address, pitch and
  size.

A733 User Manual §14.5 caps each input axis at 7,680 pixels, each output axis
at 2,048 pixels and scale ratios to `1/16` through `32`. For `YU12` (code
`0x2a`), the video layer takes explicit `Y`, `Cb` and `Cr` addresses
(`g2d_ovl_v.c` lines 317–324), halves horizontal and vertical crop offsets for
chroma, halves the vertical chroma step and sets chroma phase to `0xfffc0000`
(`-1/4` sample). In [`apps/g2d-check/main.c`](../apps/g2d-check/main.c),
`/input/yu12` triggers stage 11 to check `YU12` channel separation and write
bounds.

Packed 4:2:2 differs from `NV16` in five settings. It uses one plane (pitch 1
and address 1 set to zero), skips coarse decimation, sets scaler control
`0x101` (`filter_type = 0` for codes `<= 0x23`) and loads `linearcoefftab32`
(two-tap linear weights `(64 - 2p, 2p)`) for vertical luma while keeping
`NV16` horizontal filters and chroma steps.

Because the [scaler hardware](../drivers/g2d/g2d_mixer_type.h) has no separate
vertical chroma coefficient table, the host model predicts vertical chroma as
linear interpolation. For `YU12` at output row `j` in the 4× downscale
replay, source chroma sits at `2j − 1/4` (phase 24 of 32 after row `2j − 1`,
linear weights `16/64` and `48/64`, repeating row 0 at the top edge). Other
`YU12` chroma phases remain untested on hardware.

In the vendor driver, the `csc0` path in `g2d_mixer.c` line 202 has a bug
(`if (src->resize.w == 0 || src->resize.h)`) that rejects every nonzero-height
job. SunstoneOS borrows only its `csc0` conversion order while keeping the
scaler setup from `g2d_scal.c`.

The vendor's built-in YUV-to-RGB tables (`Ycbcr2rgb_601` and `Ycbcr2rgb_709`
in `g2d_bld.c`) also have constant and rounding defects compared in
[`checks/g2d-csc-tables.py`](../checks/g2d-csc-tables.py) at neutral chroma
(`U = V = 128`).

| Table | Vendor block | Vendor's grey for Y 0, 16, 128, 235, 255 | Derived table's grey |
| --- | --- | --- | --- |
| BT.601 limited | `Ycbcr2rgb_601` words 0 to 11 | 0, 0, 130, 254, 255 | 0, 0, 130, 255, 255 |
| BT.601 full | `Ycbcr2rgb_601` words 24 to 35 | 0, 15, 127, 234, 254 | 0, 16, 128, 235, 255 |
| BT.709 limited | `Ycbcr2rgb_709` words 0 to 11 | 0, 0, 130, 254, 255 | 0, 0, 130, 255, 255 |
| BT.709 full | `Ycbcr2rgb_709` words 24 to 35 | 0, 0, 112, 219, 239 | 0, 16, 128, 235, 255 |

The vendor's BT.709 full table erroneously subtracts 16 from luma (clipping
luma 0–16 and capping white at 239), and all vendor blocks lack the `+512`
rounding term. The derived tables fix all four constants and correct BT.601
full green coefficients to `-352` and `-731`.

Before writing commands, `a733_g2d_convert_commands` rejects invalid source
formats (outside `0x20`–`0x25`, `0x28` and `0x2a`), output formats above 7, unknown
CSC tables, zero dimensions, out-of-range sizes or ratios, odd `sx`, packed
inputs with odd `w`, `w > 2048` or nonzero chroma fields, strides narrower
than the rectangle, non-4-byte-aligned addresses, post-decimation scaler steps
of 16 or more (which bounds packed downscaling below 16×), and any rectangle byte
at or above `2^32`.

[`checks/g2d-convert-words.py`](../checks/g2d-convert-words.py) compares the
command page against transcribed vendor functions and derived tables,
including 1920 × 1080 `YU12` to 224 × 224, odd crops, coarse decimation, ratio
bounds and invalid addresses. [`checks/os-g2d-operation.py`](../checks/os-g2d-operation.py)
tests launch, mapping reuse and cache maintenance for every source format,
verifying that a `Cr` plane running past the allocation fails before mapping
or cache work.

### NV12 replay with independent strides

Run `checks/g2d-check-host.py --output DIR --nv12-from CAPTURE/output.bin`
with a successful [single JPEG replay](#jpeg-replay). The host interleaves
the saved chroma samples and pads the 1920 × 1080 frame to 1,984 bytes per
luma row and 2,048 per chroma row. It compares the modeled result with the
saved 480 × 270 pixels and borders before writing `DIR/frame.nv12`.

Use `g2d-check` with `--input nv12=DIR/frame.nv12 --decoder apps/g2d-check/host.py`.
G2D reads the file buffer directly. The video layer uses separate pitches
for luma and interleaved chroma (`g2d_ovl_v.c` lines 284–324). The scaler
uses the same steps, phases and filters as planar 4:2:0 (`g2d_scal.c`
lines 384–404 and 453–463). Require stage 14, `passed` true and
`nv12_sha256` equal to the submitted file digest.

### JPEG replay

Pass `--input jpeg=FRAME.jpg` and `--decoder apps/g2d-check/host.py` to
`g2d-check` with a 1920 × 1080 horizontal 4:2:2 webcam JPEG
([USB camera status](status/usb.md)). Stage 12 decodes with
[VE0](video-decode-os.md#jpeg-frames-share-one-open-and-reuse-dma-mappings),
closes VE0, and runs G2D on the same active `YU12` allocation to output
480 × 270 `ARGB8888`. Dividing both axes by 4 keeps each filter on one phase
with no coarse decimation. Compare `jpeg_sha256` against the submitted file.

The host decoder checks each `Y` sample against FFmpeg and checks each chroma
sample against the paired source rows (tolerance 2 levels for independent IDCT
rounding), then predicts every G2D word from the returned `YU12` planes using
the [derived coefficients](#vendor-conversion-path-and-the-native-diff) and
vertical-first filtering. Passing requires zero pixel errors, intact guards,
unchanged input, ordered timestamps and clean closes. Run
`checks/g2d-check-host.py --output DIR --jpeg FRAME.jpg` to exercise the same
path on the host with modeled owners. Reported board handoff time includes
decoder close, source checksum and G2D open for one replay.

### Reusing both surfaces across a decoder restart

Stage 13 accepts two 1080p webcam JPEGs (`--input jpeg=seq1.jpg --input
jpeg2=seq32.jpg`) with the same `g2d-check` image and decoder. Verify the
reference captures on the host first with
`checks/g2d-check-host.py --jpeg FIRST/output.bin --jpeg SECOND/output.bin`.

The application runs two 30-frame sessions alternating the two JPEGs. After
frame 1, it submits a truncated copy of the second JPEG (missing its last
byte), requiring the parser to refuse at step 11 detail 1 within 250 ms
without altering either surface, followed by normal recovery on the full
frame. VE0 closes and reopens between sessions while G2D remains open, testing
that the [IOMMU owner](iommu.md) detaches VE0 masters cleanly while retaining
G2D's mappings. Passing requires stage 13, all 60 frames, matching CRCs on
compressed input, `YU12` guards and uncached RGB borders, one G2D attach,
unchanged disjoint IOVAs, ordered completions and clean opens and closes.
Pipeline time spans decoder submission through G2D return, while elapsed rate
includes checksums and open/close overhead for serial in-memory replay.

### First conversion stage

Hardware format code `0x24` was confirmed as `NV16` (`U0, V0` chroma pairs) on
a 640 × 480 board frame. See [conversion records](evidence/display-g2d.jsonl).

### Second conversion stage

Moving color conversion from `csc2` (post-blend in YUV) to `csc0` (pipe 0
input, blending in RGB) eliminated the hardware luma floor at 16 and preserved
luma 0 through 15 on board port 3-1
([record `1794752244516494656-bd8feb22`](evidence/display-g2d.jsonl)).

### Third conversion stage

Across all `256^3` 8-bit YUV triples, [`checks/g2d-csc-tables.py`](../checks/g2d-csc-tables.py)
confirms at most 1 code of channel error against rounded real-valued BT.601
and BT.709 matrices. On port 3-1, all four tables matched the fixture model
exactly on 640 × 480 `NV16`, and downscales to 320 × 240 and 224 × 224 matched
horizontal-ramp frames using nearest-of-32-phase sampling
([record `1794754244027087094-2256ed85`](evidence/display-g2d.jsonl)). `NV16`
upscaling and coarse decimation remain unqualified.

### Packed conversion stage

The [packed diagnostic](../apps/g2d-convert/main.c) runs unscaled 640 × 480
jobs across `YUYV`, `UYVY`, `YVYU` and `VYUY`, plus four scaling jobs. On
[port 3-1](evidence/display-g2d.jsonl) (`1797927718463229219-f34fc304`),
`YUYV` and `UYVY` matched CRC `cf470249` while `YVYU` and `VYUY` matched
`eefdaea0` (swapping U and V), uniquely identifying all four byte orders with
padding intact (`YVYU` took 1,048.125 µs and `VYUY` took 1,048.667 µs on the
engine).

Scaling jobs convert generated bytes as 640 × 480 (stride 1,280), 1920 × 1080
(stride 3,840) and 160 × 120 (stride 320) into 224 × 224 `ARGB8888` (BT.601
limited, 100 ms deadline each), plus a row ramp to 224 × 250. The
[host decoder](../apps/g2d-convert/host.py) models linear vertical filtering
with intermediate rounding and clamping followed by horizontal filtering. All
words matched on board downscales
([640 × 480 record `1797919171817707322-e774e994`](evidence/display-g2d.jsonl),
[both sizes `1797953276779642505-2f8538c8`](evidence/display-g2d.jsonl)).

On port 3-3, [enlarging 160 × 120 to 224 × 224](evidence/display-g2d.jsonl)
(`1797957580594210160-3e6f74bb`) matched all 50,176 words in 224.708 µs,
confirming that hardware clamps sample coordinates to the final input pixel
before filtering (clamping only the filter tap indices would alter 441 words
in the last two columns). Live USB Video Class (UVC) conversion still needs a
contiguous frame buffer and camera color metadata.

### NV16 scaling with varying rows

The [conversion diagnostic](../apps/g2d-convert/main.c) also reinterprets the
first 614,400 generated bytes as 640 × 480 `NV16` (matching OV5640 VGA layout,
640-byte stride, `UV` at offset 307,200, without camera DMA) and scales to
224 × 224 with BT.601 limited conversion. Below the coarse-decimation
thresholds, `a733_g2d_convert.c` selects the Lanczos vertical luma bank at
phase 0, while the [host model](../apps/g2d-convert/host.py) applies linear
vertical interpolation for chroma (`checks/g2d-convert-host.py` confirms that
using the luma bank for chroma fails comparison). On port 3-3, all 50,176
output words matched in 1,124.917 µs from submission to completion
([record `1797967795111727318-09538317`](evidence/display-g2d.jsonl)).
