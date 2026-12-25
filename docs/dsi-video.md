# A733 DSI video host preparation

Once a MIPI Display Serial Interface (DSI) panel is initialized with low-power
commands, high-speed video mode streams continuous pixel packets from the
Display Engine (DE) and Timing Controller (TCON) over serial lanes. The native
DSI video component
([`drivers/display/a733_dsi_video.c`](../drivers/display/a733_dsi_video.c),
[`include/a733_dsi_video.h`](../include/a733_dsi_video.h)) computes register
plans for timing, pixel packets and high-speed instructions, prepares and
starts the local instruction engine, samples error flags on request, and
executes a bounded stop. Host source comparisons and AArch64 compilation pass,
while physical scanout and electrical signaling remain unqualified. Preparing
the DSI host alone produces no visible image until DE and TCON supply the
pixel stream.

## Admitted modes use four lanes and continuous clock

Both A733 DSI controllers accept this component, and the board LCD connector
wires `DSI1`. The component admits single-link operation on virtual channel 0
with four data lanes and a continuous high-speed clock. Supported pixel
formats are `RGB888` (`A733_DSI_RGB888`) and loosely packed `RGB666`
(`A733_DSI_RGB666_LOOSE`), both carrying 24 bits per pixel on the wire.
Supported video modes are nonburst with sync pulses (`A733_DSI_SYNC_PULSE`),
which transmits sync and blanking packets at the nominal pixel rate, and burst
mode (`A733_DSI_BURST`), which speeds up active pixel transmission to `10/9`
of the nominal rate so the link can enter low-power blanking longer while
keeping the same frame rate.

Calling `a733_dsi_video_plan` validates timing geometry and computes an
all-or-nothing register plan without touching hardware. Horizontal counts are
in pixels, vertical counts are in lines and clock rates are in hertz. Active
dimensions must be nonzero and at most 1920 × 1200, with `htotal <= 8192` and
`vtotal <= 8191`. Minimum horizontal intervals are `hsync >= 4`, `hback >= 5`
and `hfront >= 20` (so the wire packet subtractions below cannot underflow).
Vertical sync and porches must be nonzero, with `vsync <= 4095` and
`vback <= 4095`. These bounds enforce hardware field widths and do not qualify
a panel or refresh rate.

For nominal pixel rate `P`, the planner enforces these exact integer clock
relationships.

| Quantity | Nonburst | Burst |
| --- | --- | --- |
| Display PLL low-speed output (`LS`) | `P` | `10 * P / 9` |
| Display PLL high-speed output (`HS`) | `6 * LS` | `6 * LS` |
| Per-lane byte clock | `HS / 8` | `HS / 8` |
| Controller module clock | 150 MHz | 150 MHz |

The factor `6` comes from dividing 24 wire bits per pixel across 4 data lanes.
The planner calls `a733_dsi_pll_plan` from [DSI PHY preparation](dsi-phy.md)
and refuses any rounding or truncation. It programs no clocks. In burst mode,
the host line counter keeps the vendor driver's integer truncation
`floor(floor(htotal * 24 / 32) * 10 / 9)`. The paired [TCON LCD
component](tcon-lcd.md) must align its dot clock (`actual_dclk_hz`) with `LS`.

Other lane counts, `RGB565`, packed `RGB666`, noncontinuous clock, nonburst
sync events, nonzero virtual channels, alternate End-of-Transmission (EoT)
packet settings, dual-link DSI and Display Stream Compression (DSC) remain
open work. The vendor nonburst front-porch formula assumes 3 bytes per pixel,
its request threshold assumes four lanes, and its packed `RGB666` divider
truncates `18 / lanes`, so those formulas cannot simply be reused for excluded
modes. In addition, the A733 supports DSC only on `DSI0`, leaving the board's
`DSI1` connector uncompressed.

## Packet counts retain the source's wire overhead

Each DSI long packet carries a 4-byte header, a payload and a 2-byte Cyclic
Redundancy Check (CRC). The planner writes the pixel data type (`0x3e` for
`RGB888`, `0x2e` for loose `RGB666`), byte count, 6-bit header
Error-Correcting Code (ECC) parity with zeroed reserved bits, and CRC seed
`0xffff`. Hardware computes active-pixel CRC on the fly from incoming pixels.
Blanking packets carry zero bytes whose CRC-16 (polynomial `0x8408`, seed
`0xffff`) is precomputed by the planner.

In nonburst mode, let `HSA`, `HBP`, `HFP` and `W` be horizontal sync, back
porch, front porch and active width in pixels, and let `HT` be their sum. The
planner sets blanking and pixel payload lengths to match the vendor driver.

| Packet | Payload bytes |
| --- | --- |
| Horizontal sync | `3 * HSA - 10` |
| Horizontal back porch | `3 * HBP - 10` |
| Horizontal front porch | `3 * HFP - 12` |
| Horizontal blank line | `3 * (HT - HSA) - 10` |
| Vertical blank | 4 |
| Active pixels | `3 * W` |

The constants subtracted account for DSI packet framing overhead within each
interval. The nonburst data-request threshold is `floor((HFP - 20) * 24 / 32)`,
which must fit in 10 bits (`<= 1023`), and the delay instruction uses loop
count 49.

Burst mode drops horizontal sync packets and sets horizontal front-porch and
vertical-blank payloads to zero. The back-porch payload starts at
`3 * HBP - 14`, and the horizontal-blank payload combines back porch, 6 bytes
of packet overhead and `3 * W` active bytes. Following the vendor driver, the
planner adds 1 to 4 alignment bytes (`4 - (10 + hblk) % 4`, adding 4 even when
already 4-byte aligned) to both counts. Burst request edges, sync point 40 and
trigger delay follow `dsi_basic_cfg()`, checking that request edges and total
horizontal packet bytes fit within the four-lane burst line budget. The burst
delay loop count is zero, and burst vertical sync-end uses the vendor's
horizontal-sync-start packet type (`0x21`).

## Preparation and engine operations retain combined ownership

Callers provide ordered memory-mapped I/O (MMIO) reads and writes, a
write-completing barrier, monotonic microsecond time and an `admit` callback.
A nonzero lease token proves no hardware ownership by itself. The platform
provider must authenticate power, pins, shared host/PHY reset and gate, the
inherited display PLL, exact clocks and exclusive controller ownership. That
production provider remains unimplemented.

`A733_DSI_VIDEO_PREPARE` requires a prepared PHY, an enabled host with an idle
instruction engine, masked host interrupts and no active pixel producer.
Baseline reads reject mismatched source selection, active first-in, first-out
(FIFO) reset or gating, disabled EoT packets, manual start, ready-threshold or
selector overrides, non-default endianness, FIFO self-test, active conditional
jumps or latched instruction faults. Preparation then performs 42 masked host
writes with full readback, configures the eight continuous-clock instructions
(leaving extended instructions untouched) and executes a barrier before
entering `A733_DSI_VIDEO_READY`.

Requesting `A733_DSI_VIDEO_START` via `a733_dsi_video_request` requires the
`admit` callback to verify an armed TCON and DE producer plus a prepared panel,
excluding command-mode transfers and competing interrupts. Start writes and
verifies the high-speed jump graph (`0x63f07602` at offset `0x48`), runs the
start-bit clear and set sequence at offset `0x10`, and verifies that the start
bit remains set. Reaching `A733_DSI_VIDEO_ACTIVE` confirms that local engine
bit only and does not prove panel reception or visible scanout.

The continuous-clock instruction loop runs as follows.

```text
LP11 -> HS clock -> data stop -> HS data -> delay -> data stop -> ...
                                  |
                          conditional stop
                                  v
                            HS clock exit -> END
```

Requesting `A733_DSI_VIDEO_OBSERVE` verifies that the engine is running and
checks the transfer-fast and unknown-instruction fault flags without clearing
them or trusting the unreliable FIFO-underflow debug bit. Either fault enters
`A733_DSI_VIDEO_RETAINED` with `A733_DSI_VIDEO_ENGINE`. Callers must schedule
`OBSERVE` explicitly because the driver runs no background polling.

Requesting `A733_DSI_VIDEO_STOP` requires the pixel producer to keep feeding
until the DSI engine stops. The driver sets bit 28 of offset `0x4c` to enable
the conditional branch from data-stop to high-speed clock exit, reads it back,
polls offset `0x10` until the start bit clears (bounded by the caller's
absolute deadline, avoiding the vendor driver's fixed 30 ms sleep), checks
instruction error flags and executes a barrier to reach
`A733_DSI_VIDEO_STOPPED`.

Each `a733_dsi_video_poll` performs at most one admission, MMIO or barrier
operation, checking monotonic deadlines before and after. Any I/O error,
expired or backward clock, readback mismatch, lost authority, engine fault or
callback reentry enters `A733_DSI_VIDEO_RETAINED`. Retained state is terminal,
performs no further I/O and keeps all leases held with no rollback, reset,
release or retry. Independent watchdog recovery is required before board use.

## Source evidence and qualification boundaries

Register layouts and sequences come from Orange Pi Linux revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` and the A733 hardware manual.

- `bsp/drivers/drm/sunxi_device/hardware/lowlevel_lcd/dsi_v1.c` defines
  `dsi_basic_cfg()`, `dsi_packet_cfg()`, `dsi_start()` and `dsi_close()`.
- `dsi_v1_type.h` defines register bit fields and offsets.
- `bsp/drivers/drm/sunxi_drm_dsi.c` defines the A733 DSI clock ratios.
- A733 User Manual V1.00 (PDF SHA-256
  `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`) documents
  controller limits and the `DSI0`-only DSC constraint.

The host check compares ten complete 1 KiB register images against the
unchanged vendor functions (excluding unused extended instructions) across
both controllers, both pixel formats, both video modes and minimum-porch
boundaries, verifying all ECC parity bits, zeroed reserved ECC bits, blanking
CRCs, start and stop writes and termination of the conditional stop graph.
Under AddressSanitizer and UndefinedBehaviorSanitizer, lifecycle tests cover
producer admission, baseline refusal (including ready-threshold, selector and
FIFO self-test overrides), readback failure, uncertain writes, I/O errors,
deadlines, reentry, engine error flags, stop timeout and quiet retained
states. Archived host evidence lives under
`~/.cache/sunstoneos/evidence/dsi-video-20261016/`.

The freestanding AArch64 object occupies 4,244 bytes of code and read-only
data, with direct stack frames of 752 bytes for planning, 640 bytes for
initialization and 64 bytes for polling (excluding nested planning and
callback frames). These are static build sizes from the compiler and linker.

Physical qualification still requires cold or inherited display-PLL
provisioning, a combined OS resource owner, TCON and DE routing and pixel
feed, panel power and command setup, and a selected physical panel. Panel
reads, bus turnaround (BTA), frame progress, electrical signal timing and
excluded profiles remain open. The vendor's noncontinuous-clock graph lacks a
proven finite exit via the conditional branch and needs separate analysis.
Mini-HDMI uses a separate TCON and output path.
