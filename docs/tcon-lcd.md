# LCD1 supplies the DSI1 timing and pixel-request path

A display scanout pipeline on the A733 has three stages. The Display Engine
(DE) reads framebuffers from memory and composites layers, a Timing Controller
(TCON) generates horizontal and vertical video timing and paces pixel bursts,
and a serial transmitter such as MIPI Display Serial Interface (DSI) sends
those pixels over differential lanes to a panel. The native TCON LCD component
([`drivers/display/a733_tcon_lcd.c`](../drivers/display/a733_tcon_lcd.c),
[`include/a733_tcon_lcd.h`](../include/a733_tcon_lcd.h)) configures `TCON_LCD1`
to feed `DSI1` from a DE pixel producer. It validates and programs timing and
trigger registers, starts the local controller, samples status on demand, and
disables the local controller after external quiescence. Source comparisons, a
host lifecycle check and AArch64 compilation provide software evidence.
Physical scanout remains unqualified.

## The admitted route is LCD1 to DSI1

`TCON_LCD1` registers begin at `0x05502000`, and the shared TCON top-level
control block (`TCON_TOP`) begins at `0x05500000`. The board routes `DSI1` to
its LCD connector. In `TCON_TOP` offset `0x04`, bit 4 selects the `DSI1`
pixel source, where `0` selects `LCD1` and `1` selects `LCD0`. That selector
encoding is inverted relative to the numeric TCON index.

The driver selects `LCD1` as the `DSI1` source and routes the display
Phase-Locked Loop (PLL) clock to `LCD1` (`TOP+0x0c` bit 1). Before PHY
preparation begins, the `DSI1` combo physical layer (PHY) clock source bit
(`TOP+0x0c` bit 5) must already select the display PLL while the PHY is
inactive. This component verifies that bit during baseline reads and preserves
it. It never switches a live PHY clock mux and never writes PLL or Clock
Control Unit (CCU) registers. The `LCD1`-to-`DSI` output gate (`TOP+0x20`
bit 17) stays closed during preparation and opens only during an authorized
start.

Because `TCON_TOP` offsets `0x04`, `0x0c` and `0x20` also control other video
outputs, the platform owner must exclude every competing writer across those
complete 32-bit words for the entire lifetime of `struct a733_tcon_lcd`.
Read-modify-write updates span multiple polls, so locking only a single bit
would race other display owners. Unrelated bits in every shared word are read
and preserved.

Setting the `LCD1` pixel-source field selects `DE` locally. On this A733
generation, the vendor helper `tcon_de_attach()` performs no hardware writes,
so programming `LCD1` alone does not connect a specific DE output channel. An
OS display owner must separately configure the DE-to-`LCD1` route, map
framebuffers through the Input-Output Memory Management Unit (IOMMU), flush
caches and hold memory ownership before starting `LCD1`.

`LCD0` routes, dual-link DSI, parallel RGB, Low-Voltage Differential Signaling
(LVDS), interlaced video, CPU-panel command mode, dithering, color processing
and other DSI profiles remain separate work. This component admits progressive
single-link `LCD1` operation up to 1920 × 1080 with the four-lane `RGB888` or
loose `RGB666` video modes described in [DSI video preparation](dsi-video.md).
Passing admission verifies register field ranges only and does not qualify a
physical resolution or refresh rate.

## Actual DCLK is explicit and uses only phase zero

Callers supply a `struct a733_tcon_lcd_timing` containing both the DSI video
timing and `actual_dclk_hz`. `actual_dclk_hz` must equal the authenticated
`DSI1` display-PLL low-speed output (`dsi.ls_hz`). Because `LCD1` uses an
internal divider of 1, its dot clock (`DCLK`) equals that PLL output. The
embedded call to `a733_dsi_video_plan` validates the exact PLL and lane-rate
ratios. Register checks cannot measure physical clock frequency on silicon.

In nonburst DSI video mode, `DCLK` equals the nominal pixel rate. In burst
mode, `DCLK` equals `10/9` of the nominal pixel rate so pixels transfer faster
during active lines and leave more time for low-power blanking. Callers must
distinguish these two rates when picking panel timings and checking frame
cadence. The native planner computes the safe-period first-in, first-out
(FIFO) threshold directly from `actual_dclk_hz`. The Linux wrapper programs
TCON before scaling up the burst clock, so host comparisons pass
`actual_dclk_hz` explicitly.

The vendor Linux driver enables all three `DCLK` clock phases (`0xf` in
`LCD+0x44` bits 31:28). The A733 manual requires a divider of at least 6 when
phases 1 or 2 are enabled. At divider 1, the native driver enables only phase
0 (`0x1` in bits 31:28, yielding `0x10000000` with divider 1 in bits 6:0),
which suffices for the CPU-trigger DSI path. Electrical tests must later
confirm this clock configuration and actual frequency on hardware.

## Timing arithmetic rejects field overflow and insufficient blanking

Horizontal timings are counted in pixels and vertical timings in lines. Let
`W` and `H` be active width and height, and let `HT` and `VT` be horizontal
and vertical totals (active plus front porch, sync width and back porch).
Calling `a733_tcon_lcd_plan` validates every bound before writing any field of
`struct a733_tcon_lcd_plan` and encodes these values.

| Register field | Encoded value |
| --- | --- |
| Active width and height | `W - 1`, `H - 1` |
| Horizontal total | `HT - 1` |
| Horizontal back porch | `hback + hsync - 1` |
| Vertical total | `2 * VT`, in half-line units |
| Vertical back porch | `vback + vsync - 1` |
| Horizontal and vertical sync | `hsync - 1`, `vsync - 1` |
| Trigger block size and count | `W - 1`, `H - 1` |
| Trigger block space | `HT - W - 40` |
| Trigger start delay | `floor(3 * HT / 8) - 1` |
| Transmission start threshold | 10 pixels |
| Safe-period FIFO threshold | `floor(actual_dclk_hz * 15 / 1000000)` |

For the admitted 24-bit, four-lane profile with DSI divider 6, the vendor
trigger block-space formula simplifies to `HT - W - 40`. The hardware manual
requires block space strictly greater than 20 pixel periods, so the planner
rejects horizontal blanking (`HT - W`) of 60 pixels or fewer so unsigned
subtraction cannot wrap.

Vertical back porch must be at least 4 lines (avoiding the Linux driver's
short-porch warning) and vertical front porch at least 2 lines. Register bit
widths cap `hsync` and `vsync` at 1,024 (`10` bits after subtracting 1),
combined back porches (`hback + hsync - 1` and `vback + vsync - 1`) and `VT`
at 4,095 (`12` bits, with `2 * VT` fitting `13` bits), block space at 4,095,
start delay at 65,535, and safe-period FIFO threshold at 8,191. Every DSI
video limit also applies before any output plan is written.

Preparation configures the trigger FIFO and direct pixel transfer path with
trigger mode disabled. In `LCD+0x60`, bit 1 (frame start) is
read/write-one-to-set (`R/W1S`) and bits 23:22 are read-only CPU flags, while
in `LCD+0x164` the upper 16 bits hold a read-only current-block counter.
`readback_mask()` excludes those bits from both write values and readback
checks so a read-modify-write can never accidentally write `1` back to
frame-start or fail on moving hardware counters.

## Start requires a DE producer and prepared DSI host

Calling `a733_tcon_lcd_init` validates the configuration and copies the pure
register plan into zeroed storage without touching hardware. Preparation
requires stable power, active bus clocks, released CCU reset, resolved boot
ownership, configured pins and independent watchdog recovery. A nonzero lease
number proves none of those conditions on its own, and the production platform
provider remains unimplemented.

During `A733_TCON_PREPARE`, baseline reads verify that global control, LCD
output, `DCLK`, CPU transfers, interrupts, test modes, color processing,
dithering, dual-link sync, LVDS output and frame-sync output are all disabled,
and that no FIFO underflow is latched. The driver then applies 14 masked
writes with full readback and executes a write-completing barrier before
entering `A733_TCON_READY`. Unlike the vendor Linux timing routine, native
preparation defers global enable, LCD output enable, trigger enable and the
shared output gate so `READY` keeps the output inactive.

Requesting `A733_TCON_START` via `a733_tcon_lcd_request` requires the `admit`
callback to prove that `DSI1` and the panel are prepared, the `DSI1`
instruction engine is idle, and `DE` is armed with visible pixels matching the
exact format and timing. Start enables global control, the shared output gate,
phase-0 `DCLK`, trigger mode and LCD output with readback, checks underflow
status (`LCD+0xfc` bit 31 and `LCD+0x04` bits 31:16 and bit 9) and runs a
barrier. Reaching `A733_TCON_ACTIVE` confirms local register enables and
readbacks only. It does not prove a visible frame or panel acceptance.

Requesting `A733_TCON_OBSERVE` verifies active control registers and samples
`debug_status` (`LCD+0xfc`, including current line) and `irq_status`
(`LCD+0x04`). FIFO or DSI-trigger underflow moves the driver into
`A733_TCON_RETAINED` with `A733_TCON_UNDERFLOW`. Ordinary event bits stay
untouched because the manual defines them as write-zero-to-clear (`W0C`) and
this driver never acknowledges interrupts. A single line reading does not
prove continuous scanout, and callers must schedule `OBSERVE` calls explicitly
because the driver runs no background polling.

## Shutdown requires DSI idle and a drained DE producer

During teardown, the `DSI1` host must stop first while `TCON_LCD1` is still
supplying pixel requests. Once `DSI1` is idle, the higher-level owner must
quiesce `DE` and prove that its memory transactions have drained. The `admit`
callback for `A733_TCON_STOP` authenticates both facts independently, because
`TCON_LCD1` register reads cannot verify Direct Memory Access (DMA) drain or
return framebuffer ownership to the CPU.

Stop clears LCD output enable (`LCD+0x40` bit 31) and then global enable
(`LCD+0x00` bit 31), which the manual documents as resetting the local TCON
state machine to idle. Only after both readbacks succeed does the driver
disable `DCLK` and close the shared output gate (`TOP+0x20` bit 17). Clearing
global enable avoids waiting on LCD output disable alone, which hardware
samples only at the next blanking line. Final status checks and a barrier
reach `A733_TCON_STOPPED`. Stop releases no clocks, pins or leases and allows
no restart.

Every `a733_tcon_lcd_poll` call performs at most one admission, memory-mapped
I/O (MMIO) or barrier operation, checking monotonic microsecond deadlines
before and after. Any I/O error, failed readback, expired or backward clock,
lost authority, underflow or callback reentry enters `A733_TCON_RETAINED`.
That state is terminal and issues no further callbacks, leaving all buffers,
clocks, pins and shared registers held until external recovery resolves them.

## Preserved evidence separates source agreement from physical qualification

Register definitions and sequences come from Orange Pi Linux revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` and the A733 hardware manual.

- `bsp/drivers/drm/sunxi_device/hardware/lowlevel_lcd/tcon_lcd.c` and its
  adjacent headers define timing, trigger, enable and stop operations.
- `bsp/drivers/drm/sunxi_device/hardware/lowlevel_tcon/tcon_top.c` and
  `tcon_top_type.h` define shared source, clock and gate registers.
- A733 User Manual V1.00 (sections 15.1.9 and 15.1.10, PDF SHA-256
  `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`) defines
  selector polarity, phase-divider rules, trigger access types and idle reset.

In the host check ([`checks/a733-tcon-lcd.py`](../checks/a733-tcon-lcd.py)),
eight timing profiles cover both admitted video modes and both pixel formats
at ordinary and minimum-blanking timings. Each run compares the complete
defined `LCD1` and `TCON_TOP` register images after prepare, start and stop
against the unchanged vendor functions, asserting the vendor's exact enable
values before accounting for the four deferred enables and the phase-0
correction.

The host fault model runs under AddressSanitizer and UndefinedBehaviorSanitizer
and exercises authorization, timing bounds, shared-word preservation, readback
mismatch, failed writes, deadlines, clock regression, reentry, underflow,
quiet retained states and refusal to stop when `DSI1` is active or `DE` has
not drained. Detailed host evidence is archived under
`~/.cache/sunstoneos/evidence/tcon-lcd-20261016/`.

The freestanding AArch64 object occupies 3,040 bytes of code and read-only
data, with direct stack frames of 672 bytes for planning, 320 bytes for
initialization and 80 bytes for polling (excluding nested `a733_dsi_video_plan`
and callback frames). These are static build sizes from the compiler and
linker.

Physical qualification still requires an OS display owner with combined
resource admission, DE routing and framebuffer binding, panel power and
initialization sequencing, verified clocks and signal timing, frame-progress
evidence and recovery. Other display routes and profiles remain open work.
