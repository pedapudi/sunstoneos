# DSI PHY preparation with an inherited PLL

A MIPI Display Serial Interface (DSI) link requires an analog physical layer
(PHY) driven by a high-speed Phase-Locked Loop (PLL) to serialize bits onto
differential lanes. SunstoneOS implements bounded analog PHY and low-power
host preparation for either A733 DSI controller
([`drivers/display/a733_dsi_phy.c`](../drivers/display/a733_dsi_phy.c),
[`include/a733_dsi_phy.h`](../include/a733_dsi_phy.h)). This component
requires an already enabled and locked display PLL whose factors, gates and
reference clock match an explicit plan. AArch64 compilation passes, no active
in-tree host check remains, and physical signaling remains unqualified.

This preparer sets up the registers expected by
[DSI low-power command transport](dsi.md) and [DSI video host
preparation](dsi-video.md). Cold PLL activation, frequency retuning, shared
platform ownership binding, scanout and panel power sequencing remain separate
work. The driver never writes PLL, Clock Control Unit (CCU) gate or reset
registers.

## Exact clock plans exclude rounding and truncated dividers

The A733 manual specifies a display-PLL voltage-controlled oscillator (VCO)
range of 1.26–2.52 GHz with an operating cap of 2.4 GHz, a high-speed (`HS`)
serial output cap of 1 GHz and a low-speed (`LS`) timing-controller output cap
of 1.2 GHz. Those manual caps do not qualify any specific panel lane rate on
this board.

Calling `a733_dsi_pll_plan(hs_hz, ls_hz, &plan)` mirrors the vendor Linux
clock planner using a fixed 24 MHz reference oscillator. It selects the
smallest `HS` divider (`1` through `16`) that brings `vco = hs_hz × hdiv` to
at least 1.26 GHz, checks that `vco` stays at or below 2.4 GHz and is an exact
multiple of both 24 MHz and `ls_hz`, and factors `ldiv = vco / ls_hz` into
`m2 × m3` preferring `m2 = 3`, then `2`, then `1` with `m3` in `1` through
`16`.

The planner refuses rounded frequencies, divider-field overflow and rates
outside the manual's limits, leaving the output struct untouched on failure.
For example, `hs_hz = 480 MHz` and `ls_hz = 120 MHz` yield `vco = 1.44 GHz`,
reference multiplier 60, `HS` divider 3, and `LS` dividers `m2 = 3` and
`m3 = 4`. By contrast, the vendor driver's 48 MHz `HS` example fails because
reaching 1.26 GHz would require `hdiv = 27`, overflowing the 4-bit divider
field.

At runtime, `a733_dsi_phy_poll` verifies that the inherited PLL matches the
computed `factors` word, has PLL, low-dropout regulator (LDO), voltage control
and both output gates enabled, has lock detection active, and disables
fractional or spread-spectrum modulation. It reads the lock bit three
consecutive times at least 5 µs apart, waits an additional 20 µs, and rechecks
the PLL factors and lock bit after register programming before reporting
ready. Register readback confirms configuration and lock bits only and does
not measure actual output frequency or signal quality.

Both Linux and U-Boot on A733 enable the display PLL before modifying its
factors, and the available hardware manual provides no cold-start register
sequence for this PLL. Because activating a cold PLL without a verified
sequence is unsafe, this driver rejects any disabled or mismatched initial PLL
state before touching analog or host registers. Cold PLL bring-up remains
separate work.

## One authority covers the host, PHY and shared reset

The caller's `admit` callback must authenticate one combined lifetime lease
covering the DSI host, combo PHY, display PLL, Video Output (`VO`) power
domain, power rails, 24 MHz reference, 150 MHz controller clock and pins,
while excluding Timing Controller (TCON), video, Low-Voltage Differential
Signaling (LVDS), interrupt and remote-firmware writers. A nonzero lease token
alone proves none of those conditions. The production platform provider
remains unimplemented.

Baseline reads verify that the CCU selects the 150 MHz peripheral clock
undivided with its gate open and the shared host/PHY bus gate and reset
released. They also require host and PHY module enables, analog outputs, LVDS
and combo enables, manual transmit-force controls, debug overrides and
interrupts to be clear before the first write. Because host and PHY share one
reset bit, this component never asserts reset to clean up an unexpected
baseline.

The analog setup programs low-power transition (`LPX`) and high-speed timing
counts, termination calibration, bias currents, analog regulators and
transmitter drive levels in the vendor's order, combining consecutive fields
in the same word into masked updates. It enables combo power and the MIPI
path, waits at least 1 µs, enables clock termination, dividers and the PHY
module, writes timing registers and activates the requested one-to-four-lane
mask.

Host setup installs the `LP11` (low-power idle) and `LPDT` (low-power data
transmission) instructions, loop counts, packet Error-Correcting Code (ECC)
and Cyclic Redundancy Check (CRC) enables, and the vendor's conditional branch
outside the command path, then executes a write barrier before enabling the
host. High-speed video instructions and pixel registers belong to
[DSI video host preparation](dsi-video.md). Default high-speed timing counts
loaded here do not qualify high-speed transmission.

Each `a733_dsi_phy_poll` call performs at most one admission, memory-mapped
I/O (MMIO) or barrier step, checking monotonic microsecond deadlines before
and after callbacks. Masked writes preserve unrelated bits and verify readback.
Delays yield to the caller via `wait_until`. Any failed write, expired
deadline, backward clock, unexpected baseline, readback mismatch or callback
reentry enters `A733_DSI_PHY_RETAINED`, holding the combined lease quietly
with no rollback, reset, release or retry.

Reaching `A733_DSI_PHY_READY` confirms local register preparation only. The
pure helper `a733_dsi_phy_ready(phy, controller, lanes, lease)` lets a command
authority provider verify that preparation finished for the same controller,
lane count and lease, without substituting for live platform ownership checks.

## The board's DSI1 route has separate display limits

The A733 manual specifies four data lanes, bidirectional low-power traffic on
data lane 0, 5.6 Gbit/s aggregate PHY bandwidth, and single-link uncompressed
operation up to 1920 × 1200 at 60 frames/s. Display Stream Compression (DSC)
exists only on `DSI0`, whereas the Orange Pi Zero 3W LCD connector wires
`DSI1`. Any selected panel must fit `DSI1`'s uncompressed limits and undergo
physical qualification.

Dual-link DSI, DSC, high-speed video scanout, ultra-low-power transitions,
panel readback, panel power and reset, initialization commands, backlight and
touch remain separate work.

## No host check covers preparation or the composed command

The former host test harness was removed, leaving no active in-tree check
covering either controller address or lane counts 1 through 4 across the
clock planner, analog and host register comparison, lock filtering, fault
injection or composed DCS command submission.

The freestanding AArch64 object occupies 3,088 bytes of code and read-only
data with a maximum direct stack frame of 64 bytes (excluding nested callback
frames), and depends on `memcpy` and `memset`. No physical board run or
performance measurement has been performed.

Reference sources come from Orange Pi Linux revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, U-Boot revision
`b791be842935b27268ae3d00e943a9075495f30a`, and A733 User Manual V1.00
sections 15.5.1–15.5.5 (PDF SHA-256
`cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`). Archived
results from the removed host checks are preserved in
[the DSI PHY evidence record](evidence/dsi-phy.jsonl).
