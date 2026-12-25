# Camera, CSI and ISP

**CAM1 on 3-3 delivers OV5647 RAW10 at all four sizes. VGA feeds
live inference at 60 fps. Exposure and gain can change during capture.
Automatic metering under controlled lighting remains unverified.**

The [OS camera service](../../apps/os/camera.c) selects OV5640 or OV5647 by
chip ID on either CSI connector and exposes the
[shared camera API](../../include/sunstone_camera.h). Both sensors use
two CSI-2 data lanes. OV5640 supplies YUV422 and the service returns NV16
through ISP1 pass-through and VIPP0 at unity. OV5647 supplies RAW10 Bayer
and the service returns SBGGR10 through ISP1 pass-through with VIPP0 disabled.
Both routes use capture DMA0. See [camera integration](../camera.md).

## Capabilities

| Capability | Status | Evidence or design |
| --- | --- | --- |
| OV5640 sensor control and ten YUV422 sizes from 160 × 120 to 2592 × 1944 | Implemented. Host checks cover modeled VGA, 720p and full-resolution capture. | [Sensor mode reference](../evidence/camera.jsonl) and [service check](../../checks/camera-service.py) |
| OV5647 RAW10 at four sizes through 2592 × 1944 | CAM1 changed modes on one open. Each size returned two frames and stopped cleanly. | [Board evidence](../evidence/camera-isp.jsonl) `1798084849195712725-3b0767c4` |
| Two- or four-slot capture, IRQ wake, cache maintenance and guarded IOMMU mappings | The host model covers normal capture and buffer retention if capture or VIPP stays active. Detach checks for pending and prior translation faults under the IOMMU lock and fails closed on a failed scan. | [Service check](../../checks/camera-service.py) and [application](../../apps/camera-capture/main.c) |
| ISP0 idle clock/reset control | A standalone probe on port 3-3 configured 324 MHz and restored the entry reset and PLL words. The measured control work took 8.905 ms. | [Board evidence](../evidence/camera-isp.jsonl) |
| ISP0 processing from memory | Driver and host comparison retained. No OS image links the driver. A replay board run stopped before the frame trigger. | [ISP0 driver and qualification](../camera-isp0.md) |
| CSI sensor-to-memory capture | One minute of VGA inference with no DMA drops or sequence gaps. Sensor bars confirm the ten-bit Bayer layout. | [Vision and control](latency.md) and [capture](../camera.md) |

The [CAM1 service](../os-device-services.md#csi-camera) on 3-3 reads
chip ID `0x5647` at address `0x36` with TWI11 configured for 400 kHz.
With the 25 MHz profile, the [sensor pattern](../evidence/camera-isp.jsonl)
(`1798084533556060481-44ac4b0a`) covered 0–1023 in the expected BGGR
order. The room was dark. The eighth optical frame ranged from
3 to 28 (`1798084478121825296-be466f13`). Test bars bypass the optics.
[Manual start](../camera.md) sets integration time and gain per stream.
The sensor [retained](../evidence/camera-isp.jsonl) 500 lines and the
requested 2× and 8× gains (`1798085646534561766-a2fca863`). Mean
brightness stayed near 13 out of 1,023 at both settings.
[Automatic start](../camera.md) delivered and released all eight VGA frames
with the same image in two lighting conditions on 3-3. The eighth frame's
RAW10 mean rose from 11.85 in the dark to 27.83 under room lighting. The
maximum rose from 39 to 374 out of 1,023. Both readbacks showed automatic
mode, 502 lines of exposure, 15.5× gain and 504 total lines. The signal
responded to light. The scene was uncontrolled, so the unchanged settings
do not establish whether metering works. The runs kept only statistics.
[Camera records](../evidence/camera-isp.jsonl) `1798089438002277259-a62a93ea`
and `1798132596513239814-5ad82864`.

On 3-3, [live controls](../camera.md#live-ov5647-exposure-and-gain)
changed exposure and gain and restored automatic mode during a VGA stream.
[Register readback and frame delivery](../evidence/camera-isp.jsonl)
passed. The owner reported a dark room after the latest capture. The low
RAW10 values fit that condition. The light level during capture was
unmeasured, so the sensor's response to a brighter scene remains open.

The [preview conversion](../camera.md) maps each 2 × 2 Bayer cell to one
linear XRGB8888 pixel. The host converted the recorded VGA sensor bars
to 320 × 240 with the expected pixel values. White balance, gamma correction
and live color fidelity remain unverified.

## Open work

1. Check whether exposure or gain falls as a fixed target brightens.
   [Vision-control](../../apps/vision-control/README.md#use-cam1) selects automatic
   exposure with `csi` and fixed exposure with `fix`. Check sustained
   rates above VGA and buffer retirement after transport faults. CAM2
   and the OV5640 still need physical testing.
2. Integrate ISP0 replay with an OS owner that controls TOP, ISP0, VIPP0
   and output DMA. Establish transaction retirement and fault handling
   for both IOMMU masters before releasing any backing or provider lease.
   Complete a fixed recorded frame by IRQ and compare the output against
   the independent CPU reference.
3. Live ISP0 processing also needs sensor-to-ISP0 routing, online
   completion and drain, statistics, exposure and white-balance control,
   and sensor-specific tuning.

The USB host's UVC camera path uses a separate controller and buffers.

## Evidence

Use `tools/evidence.py add` to record board results in `docs/evidence/camera-isp.jsonl`.
