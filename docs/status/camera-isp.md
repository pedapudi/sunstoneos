# Camera, CSI and ISP

**Status: implemented.**

The OS camera service (`apps/os/camera.c`) with the OV5640 driver, both CSI connector bindings, the local PHY and parser, ISP1/VIPP0 pass-through and the DMA and IOMMU paths have software evidence (`checks/camera-service.py`). Default capture is nominal 640x480 at 30 frames per second. Sensors sit behind a class interface (`include/camera_sensor.h`).

**Software evidence:** emulator, source.

**Board-qualified scope:** The returning ISP0 idle control on port 3-3 checks
and restores the video PLL and camera reset words at the configured 324 MHz
point. Sensor capture, frame processing, interrupt delivery and pixel output
remain unqualified. See [the ISP0 evidence](../evidence/camera-isp.jsonl).

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| OV5640 sensor control on either connector | host-tested | none | [OS device services](../os-device-services.md#csi-camera), `checks/camera-service.py` |
| Ten image sizes, 160 by 120 through 2592 by 1944 | host-tested | none | [OS device services](../os-device-services.md#csi-camera) |
| Frame delivery into four slots with DMA0 wake | host-tested | none | [OS device services](../os-device-services.md#csi-camera) |
| ISP1/VIPP0 pass-through, DMA and IOMMU paths | host-tested | none | [OS device services](../os-device-services.md#csi-camera) |
| ISP0 idle clock/reset control | qualified on the board | 8.905 ms from probe setup through retirement at the configured 324 MHz point | [ISP0 evidence](../evidence/camera-isp.jsonl) |
| Physical frames, receiver timing, deskew, drain | open | none | open work 1 and 2 |

## Open work

1. Add the ISP0 path to the OS camera service (the standalone `isp0` image was deleted on 2026-12-13; the ISP0 driver and its unit checks stay). On it, replay a recorded input through ISP0 that drains TOP, ISP/VIPP, output DMA and IOMMU, measure frame and IRQ timing, and compare output against the reference.
2. Qualify the module wiring, electrical operation, sensor writes, deskew, address latching, DMA visibility, frame capture and drain.
3. Establish whether the interpolation and color-conversion algorithm is equivalent to ISP600.
4. Qualify repeated operation. Both IOMMU masters, allocations and provider leases stay owned until fresh status and fault checks pass.

The A733 boards have no CSI module attached.
The USB host's UVC camera path uses a separate controller and buffers.

## Evidence

Board results are records in `docs/evidence/camera-isp.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-camera-isp-20261101.md).

<!-- evidence-table:begin -->
2 records in `docs/evidence/camera-isp.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793564777999778474-b729382b` | 2026-11-01 | 3-3 | `635ddbb6a9c1` | returned | passed | run_total 28.556 s, control_work 8905.12 µs, parent_phase 5611.54 µs, configured_isp_rate 324 MHz, frames 0, irq_deliveries 0 |
| `1793564843562209133-fdcb38e3` | 2026-11-01 | 3-3 | `635ddbb6a9c1` | watchdog-reset | failed | run_total 42.484 s, frames 0 |
<!-- evidence-table:end -->
