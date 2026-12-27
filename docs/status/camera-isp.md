# Camera, CSI and ISP

**Physical board port 3-3 captures OV5647 `RAW10` frames on `CAM1` at all four
sensor sizes. [Live inference](latency.md) runs at 60 frames/s at VGA
and 30 frames/s at 1080p. Exposure and analogue gain can change during streaming. Automatic exposure
metering under controlled lighting remains unverified.**

The [OS camera service](../../apps/os/camera.c) probes either Camera Serial
Interface 2 (CSI-2) connector by reading the sensor chip ID over I2C and
exposes the [shared camera API](../../include/sunstone_camera.h). Both
supported sensors use two CSI-2 data lanes and capture Direct Memory Access
channel 0 (`DMA0`). An OV5640 delivers YUV 4:2:2 pixels that pass through
Image Signal Processor 1 (`ISP1`) and Video Input Post-Processor 0 (`VIPP0`)
at unity scale into two-plane `NV16` frames. An OV5647 delivers 10-bit raw
Bayer (`RAW10`) samples that pass through `ISP1` with `VIPP0` disabled into
single-plane `SBGGR10` frames. See [camera integration](../camera.md).

## Capabilities

| Capability | Status | Evidence or design |
| --- | --- | --- |
| OV5640 sensor control and ten YUV 4:2:2 sizes from 160 × 120 to 2592 × 1944 | Implemented and host-checked across modeled VGA, 720p and full-resolution capture. No physical board run yet. | [Sensor mode reference](../evidence/camera.jsonl) and [service check](../../checks/camera-service.py) |
| OV5647 `RAW10` at four sizes through 2592 × 1944 | Board-verified on `CAM1` (port 3-3). One open stepped through all four sizes, capturing two frames each and stopping cleanly. | [Board evidence](../evidence/camera-isp.jsonl) `1798084849195712725-3b0767c4` |
| Two- or four-slot capture ring, interrupt request (IRQ) wake, cache maintenance and IOMMU-guarded mappings | Host model covers normal capture and buffer retention if capture or `VIPP0` stays active. Detach scans for pending and prior Input-Output Memory Management Unit (IOMMU) translation faults under lock and fails closed on a failed scan. | [Service check](../../checks/camera-service.py) and [application](../../apps/camera-capture/main.c) |
| `ISP0` idle clock and reset control | Standalone probe on port 3-3 configured 324 MHz and restored entry reset and Phase-Locked Loop (PLL) registers. Control work took 8.905 ms. | [Board evidence](../evidence/camera-isp.jsonl) |
| `ISP0` processing from memory | The CPU reference processed recorded CAM1 BGGR10 bars and a dim scene. The driver accepts BGGR10 and BGGR12 up to 3264 × 4224 and checks both memory paths for faults. DMA and page walk retirement remain unproven. No OS image links the driver, and a board replay run failed before the frame trigger. | [ISP0 driver and qualification](../camera-isp0.md) |
| CSI sensor-to-memory capture | Board-verified on port 3-3 for one minute each of VGA and 1080p inference with zero DMA drops or sequence gaps. Sensor color bars confirm the 10-bit `BGGR` Bayer layout. | [Vision and control](latency.md) and [capture](../camera.md) |

On board port 3-3, the [CAM1 service](../os-device-services.md#csi-camera)
reads OV5647 chip ID `0x5647` at 7-bit address `0x36` over `TWI11` (Two-Wire
Interface 11) at 400 kHz. With the 25 MHz sensor-clock profile, the
[sensor color-bar pattern](../evidence/camera-isp.jsonl)
(`1798084533556060481-44ac4b0a`) spanned raw codes 0–1023 in `BGGR` order.
Because test bars bypass the optics, optical captures in a dark room yielded
lower levels. The eighth optical frame ranged from 3 to 28
(`1798084478121825296-be466f13`).

[Manual start](../camera.md) sets exposure lines and analogue gain for a
stream. On port 3-3, readback confirmed 500 lines with 2× and 8× gain
(`1798085646534561766-a2fca863`), while mean brightness stayed near 13 out of
1,023 in the dark room. [Automatic start](../camera.md) delivered and released
all eight VGA frames with the same image under two lighting conditions on
port 3-3. The eighth frame's `RAW10` mean rose from 11.85 in the dark to 27.83
under room light, and the maximum rose from 39 to 374 out of 1,023. Both
readbacks showed automatic mode at 502 exposure lines, 15.5× gain and 504
total lines. Although the optical signal responded to light, the scene was
uncontrolled, so unchanged registers do not yet prove automatic metering. Both
runs kept statistics only. See [camera records](../evidence/camera-isp.jsonl)
`1798089438002277259-a62a93ea` and `1798132596513239814-5ad82864`.

On port 3-3, [live controls](../camera.md#live-ov5647-exposure-and-gain)
switched manual exposure and gain and restored automatic mode within one VGA
stream. [Register readback and frame delivery](../evidence/camera-isp.jsonl)
passed. The room was reported dark after capture, matching the low `RAW10`
values, so sensor response to a brighter target remains open.

The [preview helper](../camera.md) turns each 2 × 2 Bayer cell into one linear
`XRGB8888` pixel. Host verification converted the recorded VGA sensor color
bars to 320 × 240 with the expected pixel values. White balance, gamma
correction and live color fidelity remain unverified.

## Open work

1. Measure whether OV5647 automatic exposure or gain drops as a fixed target
   brightens. [Vision-control](../../apps/vision-control/README.md#use-cam1)
   selects automatic exposure with `csi` and fixed exposure with `fix`. Verify
   sustained frame rates above VGA and buffer retirement after transport
   faults. Qualify `CAM2` and a physical OV5640 module.
2. Integrate `ISP0` memory replay into an OS owner that controls `TOP`,
   `ISP0`, `VIPP0` and output `DMA0`. Establish transaction drain and fault
   handling for IOMMU masters 1 and 2 before releasing memory or clock leases,
   then complete a recorded frame by IRQ and compare pixels against the CPU
   reference.
3. Add online sensor-to-`ISP0` routing, live completion and drain checks,
   statistics readback, exposure and white-balance control, and sensor tuning.

USB Video Class (UVC) webcams use the separate USB host controller and its own
buffer pool.

## Evidence

Use `tools/evidence.py add` to record board results in `docs/evidence/camera-isp.jsonl`.
