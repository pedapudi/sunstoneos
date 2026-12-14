# Camera, CSI and ISP

**Status: implemented.**

OV5640 control, both CSI connector bindings, TWI9 for CAM2, the local PHY and parser, ISP1/VIPP0 pass-through and the DMA and IOMMU paths have software evidence. Default capture is nominal 640x480 at 30 frames per second. Sensors sit behind a class interface (`include/camera_sensor.h`).

**Software evidence:** emulator, source.

**Board-qualified scope:** The returning ISP0 idle control on port 3-3 checks
and restores the video PLL and camera reset words at the configured 324 MHz
point. Sensor capture, frame processing, interrupt delivery and pixel output
remain unqualified. See [the ISP0 evidence](../evidence/camera-isp.jsonl).

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| OV5640 sensor control, CAM1 and CAM2 selected by the MCLK mask | host-tested | 8,126 modeled register accesses on either connector | [design](../designs/camera-cam2-native.md), `camera-cam2-native-software` |
| Ten image sizes, 160 by 120 through 2592 by 1944, with a guarded 32 MiB pool for large modes | host-tested | largest three-slot stream allocation 30,334,976 bytes | [layout](../designs/camera-native-modes.md) |
| Three-slot frame delivery with DMA0 wake and retained snapshot | host-tested | 999 complete frames from 1,000 modeled starts with prompt release | [capture](../camera-capture.md#continuous-capture-delivers-complete-ring-slots) |
| ISP1/VIPP0 pass-through, DMA and IOMMU paths | host-tested | none | [camera-native.md](../camera-native.md) |
| ISP0 idle clock/reset control | qualified on the board | 8.905 ms from probe setup through retirement at the configured 324 MHz point | [ISP0 evidence](../evidence/camera-isp.jsonl) |
| Physical frames, receiver timing, deskew, drain | open | none | open work 1 to 3 |

## Open work

1. Add the camera and ISP0 OS service (a separate stream; the standalone `camera` and `isp0` images were deleted on 2026-12-13, and the drivers and their unit checks stay). On it, replay a recorded input through ISP0 that drains TOP, ISP/VIPP, output DMA and IOMMU, measure frame and IRQ timing, and compare output against the reference.
2. Qualify the module wiring, electrical operation, sensor writes, deskew, address latching, DMA visibility, frame capture and drain.
3. Complete ongoing native frame delivery.
4. Establish whether the interpolation and color-conversion algorithm is equivalent to ISP600.
5. Qualify repeated operation. Both IOMMU masters, allocations and provider leases stay owned until fresh status and fault checks pass.

The A733 boards have no CSI module attached.
The USB host's UVC camera path uses a separate controller and buffers.

## Evidence

Designs: [camera connector selection](../designs/camera-cam2-native.md) (`docs/evidence/camera-cam2-native.jsonl`) and [image sizes and bounded memory](../designs/camera-native-modes.md) (`docs/evidence/camera-native-modes.jsonl`).

Board results are records in `docs/evidence/camera-isp.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-camera-isp-20261101.md).

<!-- evidence-table:begin -->
2 records in `docs/evidence/camera-isp.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793564777999778474-b729382b` | 2026-11-01 | 3-3 | `635ddbb6a9c1` | returned | passed | run_total 28.556 s, control_work 8905.12 µs, parent_phase 5611.54 µs, configured_isp_rate 324 MHz, frames 0, irq_deliveries 0 |
| `1793564843562209133-fdcb38e3` | 2026-11-01 | 3-3 | `635ddbb6a9c1` | watchdog-reset | failed | run_total 42.484 s, frames 0 |
<!-- evidence-table:end -->
