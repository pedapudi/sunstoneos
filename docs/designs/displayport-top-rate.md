# Use the vendor's 5.4 Gb/s DisplayPort rate

This component is implemented and host-tested. No physical board run qualifies
the 5.4 Gb/s link rate, and the standalone DisplayPort image was retired
without a qualified normal return path.

The native DisplayPort component
([`drivers/display/a733_dp.c`](../../drivers/display/a733_dp.c),
[`include/a733_dp.h`](../../include/a733_dp.h)) configures a four-lane link at
5.4 Gb/s per lane, known in DisplayPort 1.4 as High Bit Rate 2 (HBR2). In the
pinned Linux driver, the Trilinear DisplayPort controller reports 5.4 Gb/s as
its maximum rate via `trilinear_get_max_rate()`, and the Cadence combo physical
layer (PHY) driver supplies the matching initialization sequence and voltage
swing and pre-emphasis tables. The pixel source selects a progressive 720p or
1080p Consumer Technology Association (CTA) timing carrying 24-bit RGB888.
During preparation, the controller verifies that the exact timing appears in
the sink's Extended Display Identification Data (EDID), and before enabling
the stream it calls the source's `armed` callback to confirm that scanout is
armed for that exact timing.

Reference sources are pinned in
[`drivers/display/displayport-sources.json`](../../drivers/display/displayport-sources.json)
at Linux revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, adapted to run
under FreeRTOS. Maximum link rate comes from `trilinear_dp14.c`, PHY tables
come from `sunxi-cadence-combophy.c`, and link training pattern selection
comes from `sunxi_edp.c`.

One internal constant (`A733_DP_LINK_RATE_MBPS`, set to `5400`) drives PHY
initialization, signal-level tables, sink admission and controller setup. The
sink must advertise at least 5.4 Gb/s and four lanes in its DisplayPort
Configuration Data (DPCD) registers. A sink with lower link capability is
rejected before transmitter enable with no automatic fallback to 2.7 or
1.62 Gb/s. During link training, the receiver enters training mode before the
transmitter sends patterns (A733 manual §15.4.5.1). Channel equalization
selects Training Pattern Sequence 3 (TPS3) when DPCD byte 2 bit 6 advertises
support, and TPS2 otherwise.

The [EDID host check](../../checks/display-edid.c) verifies the Trilinear
stream transport registers for both pixel clocks. At 5.4 Gb/s, DisplayPort uses
link bandwidth code `20` (`20 × 270 MHz = 5.4 Gb/s`) and `NVID = 540000`, so
the ratio `MVID / NVID` reproduces the pixel clock from the 540 MHz link
symbol clock. Trilinear truncates the fractional active-symbol count per
transfer unit to sixteenths.

| Timing | MVID | Transfer unit | Secondary window in link clocks |
| --- | ---: | --- | ---: |
| 720p60 | 74250 | `0x09060040` | 945 |
| 1080p60 | 148500 | `0x030d0040` | 349 |

An immutable linked rate marker encodes `5400` Mb/s for host preparation
checks. Physical analog and serializer/deserializer (SERDES) authority must
explicitly authorize 5.4 Gb/s, because the shared preparer refuses missing
authority, lower-rate authority or a mismatched marker before scheduling an
image. Session sizes and public interfaces stay fixed, and the build identity
binds the driver and marker together.

Link initialization runs once per open. Training permits at most ten
clock-recovery attempts and five channel-equalization attempts, updating all
four lanes' drive levels on each sink request. Running at 5.4 Gb/s adds no
heap allocation, extra data copy, Input-Output Memory Management Unit (IOMMU)
translation, lock, periodic wakeup, extended timeout, voltage change or
power-domain transition. Every failure moves the controller into
`A733_DP_FAILED_RETAINED`, keeping clocks, power rails, PHY ownership, memory
mappings and pixel buffers held until independent recovery isolates hardware.

## Checks and qualified figures

The standalone PHY trace comparator and fault-injection host harness were
deleted with the standalone DisplayPort image. No current in-tree host check
reproduces the PHY trace match against vendor functions, the Auxiliary Channel
(AUX) timeout, repeated `DEFER`, short reply, lost clock recovery and
configuration mutation faults, or the preparer marker rule. The table below
preserves the recorded values from the archived host run, where all hardware
facts were modeled and rejected by production authority.

| Figure | Value | Record |
| --- | --- | --- |
| Matching PHY traces and linked controller cases | 22 PHY traces, 4 controller cases (both Type-C orientations, patterns 2 and 3) | [displayport-top-rate.jsonl](../evidence/displayport-top-rate.jsonl) `displayport-top-rate-host` |
| Preparation memory-mapped I/O (MMIO) and wait operations | 1483 (1487 at 1.62 Gb/s) | same |
| Operations per signal-level update | 26 | same |

## Open work

Physical qualification requires coordinator approval of the 5.4 Gb/s operating
point, matching host preparer validation, a reviewed watchdog return path,
independent AUX host-clock evidence, an OS DisplayPort owner integrated with
Type-C alternate-mode negotiation, and a compatible Type-C DisplayPort monitor.
Physical link frequency, signal integrity, visible sink output, interrupts and
buffer drain remain unqualified.
