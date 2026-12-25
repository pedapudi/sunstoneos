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
changed exposure and gain during one VGA stream. The sensor reported
500 lines at 2× after frame two, 250 lines at 8× after frame five and
automatic mode at 502 lines and 2× after frame eight. All eight frames
arrived in order with no drops. The [record](../evidence/camera-isp.jsonl)
`1798144859410903017-3d3d3493` covers register readback and clean shutdown.
The [in-place brightness check](../evidence/camera-isp.jsonl)
`1798174178879297359-96042c6a` reproduced the readbacks without drops.
The mean fell from 13.658 to 12.716 out of 1,023 between frames one and
five. With [eight frames per setting](../evidence/camera-isp.jsonl),
automatic gain reached 15.5×. The means stayed near black at both manual
settings and in automatic mode. All 24 frames arrived in order. Capture
kept statistics only. In run `1798180737597169087-cb56933e`, the brightest
80 × 80 tile averaged 14.83, 14.01 and 14.46 out of 1,023 at the three
readbacks. No sample exceeded 44. A controlled change in lighting remains
necessary to assess optical response.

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

<!-- evidence-table:begin -->
26 records in `docs/evidence/camera-isp.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793564777999778474-b729382b` | 2026-11-01 | 3-3 | `635ddbb6a9c1` | returned | passed | run_total 28.556 s, control_work 8905.12 µs, parent_phase 5611.54 µs, configured_isp_rate 324 MHz, frames 0, irq_deliveries 0 |
| `1793564843562209133-fdcb38e3` | 2026-11-01 | 3-3 | `635ddbb6a9c1` | watchdog-reset | failed | run_total 42.484 s, frames 0 |
| `1797258089982367490-ac76fdea` | 2026-12-14 | 3-3 | `b2440b33414c` | returned | passed | run_total 46.123 s, open_status -1, fault 11, frames 0 |
| `1798076373483123338-c835386c` | 2026-12-24 | 3-3 | `0a914f113959` | returned | inconclusive | run_total 19.326 s, open_status 1, close_status 1, sensor_id 0, open_us 55978, fault 0, frames 0 |
| `1798076724213097560-ab782ce3` | 2026-12-24 | 3-3 | `47072755e3be` | returned | passed | run_total 18.321 s, open_status 1, close_status 1, fault 0, sensor_id 0, open_us 55389, attempts 6, address_nacks 6, id_bytes 0, frames 0, configured_hz 400000 |
| `1798077716885789191-84491a93` | 2026-12-24 | 3-3 | `4f70bb41f9b7` | returned | failed | run_total 18.394 s, open_status 1, close_status 1, configured_hz 100000, pe6_low_hold_us 21121, pe6_high_hold_us 21005, low_transfer_us 114, high_transfer_us 114, address_nacks 6, id_bytes 0, frames 0 |
| `1798078505250029799-040878af` | 2026-12-24 | 3-3 | `b8d492898b74` | returned | failed | run_total 18.465 s, configured_hz 100000, pe6_high_hold_us 21005, clock_edges 9, address_byte 108, ack_bit 1, id_bytes 0, frames 0 |
| `1798079928621334922-c6323b03` | 2026-12-24 | 3-3 | `7f965b2da5a0` | returned | failed | run_total 18.359 s, configured_hz 100000, pe6_low_hold_us 26006, pe6_high_hold_us 50005, clock_edges 9, address_byte 108, ack_bit 1, id_bytes 0 |
| `1798080126997105576-96e18bf9` | 2026-12-24 | 3-3 | `6401d3316bf2` | returned | inconclusive | run_total 18.351 s, pe_pull_up_mask 2016, pe_pull_down_mask 384, transactions 0 |
| `1798080960631138128-ef236433` | 2026-12-24 | 3-3 | `7f965b2da5a0` | returned | passed | run_total 19.363 s, configured_hz 100000, pe6_high_hold_us 50005, clock_edges 9, address_byte 108, ack_bit 0, id_bytes 2, sensor_id 22087, frames 0 |
| `1798081092670487121-292df908` | 2026-12-24 | 3-3 | `7ead6d69b86d` | returned | passed | run_total 18.313 s, configured_hz 400000, open_status 1, close_status 1, fault 0, open_us 29415, sensor_id 22087, frames 0 |
| `1798084115567449788-fbfaf2fe` | 2026-12-24 | 3-3 | `33545438602d` | returned | failed | run_total 18.299 s, start -1, frames 0, fault 21, detail 7, close 1 |
| `1798084285494286089-17779213` | 2026-12-24 | 3-3 | `0ff07e08c86c` | returned | passed | run_total 18.282 s, frames 8, bytes_per_frame 614400, stride 1280, releases 8, dropped 0, iommu_fault 0, first_frame 58917 us, stop 1271 us |
| `1798084350008218745-705f0771` | 2026-12-24 | 3-3 | `28a92e7ac34e` | returned | passed | run_total 18.604 s, bytes 614400, minimum 6, median 14, maximum 20 |
| `1798084478121825296-be466f13` | 2026-12-24 | 3-3 | `c43ccb8f65c0` | returned | inconclusive | run_total 18.657 s, exposure_lines 500, gain 2, minimum 3, median 16, maximum 28 |
| `1798084533556060481-44ac4b0a` | 2026-12-24 | 3-3 | `d4059c2ede92` | returned | passed | run_total 18.691 s, minimum 0, maximum 1023, zeros 153600, full_scale 153600, stripes 8 |
| `1798084849195712725-3b0767c4` | 2026-12-24 | 3-3 | `a43da8f3e136` | returned | passed | run_total 18.388 s, starts 4, frames 8, releases 8, stops 4, dropped 0, iommu_fault 0, largest_frame 1.00777e+07, largest_stride 5184 |
| `1798085575150185711-549ab426` | 2026-12-24 | 3-3 | `d71584c9edb8` | returned | inconclusive | run_total 18.333 s, lines 500, frames 16, released 16, low_mean 13.346, high_mean 12.869, low_sd 1.482, high_sd 2.013, clipped 0 |
| `1798085646534561766-a2fca863` | 2026-12-24 | 3-3 | `490f87dee9a9` | returned | passed | run_total 18.413 s, exposure_lines 500, manual 3, vts 504, first_gain_x16 32, second_gain_x16 128, first_mean 13.828, second_mean 12.847, first_max 25, second_max 37, clipped 0, released 16 |
| `1798089244453165458-4216d7b9` | 2026-12-24 | 3-3 | `ff256236e114` | returned | failed | run_total 18.205 s, frames 0, stream_fault 23, dma_detail 2.09715e+06 |
| `1798089438002277259-a62a93ea` | 2026-12-24 | 3-3 | `c5215df48ed5` | returned | passed | run_total 18.263 s, frames 8, releases 8, dropped 0, vts 504, exposure_lines 502, gain_x16 248, mean_raw10 11.847, maximum_raw10 39, first_frame_us 61196 |
| `1798132596513239814-5ad82864` | 2026-12-24 | 3-3 | `c5215df48ed5` | returned | inconclusive | run_total 18.303 s, frames 8, releases 8, dropped 0, vts 504, exposure_lines 502, gain_x16 248, mean_raw10 27.825, maximum_raw10 374, clipped 0, first_frame_us 61102 |
| `1798144859410903017-3d3d3493` | 2026-12-24 | 3-3 | `a3820dc4d8b9` | returned | passed | run_total 18.772 s, frames 8, releases 8, dropped 0, initial_lines 500, initial_gain_x16 32, manual_lines 250, manual_gain_x16 128, automatic_lines 502, automatic_gain_x16 32, first_frame_us 60724 |
| `1798174178879297359-96042c6a` | 2026-12-24 | 3-3 | `49c0b7d5112c` | returned | inconclusive | run_total 18.734 s, frames 8, drops 0, first_mean 13.658, fifth_mean 12.716, last_mean 12.892 |
| `1798177923706968831-8b3c5a91` | 2026-12-24 | 3-3 | `817e8eb8296e` | returned | passed | run_total 18.664 s, delivered 24, dropped 0, auto_gain_x16 248, eighth_mean 13.611, sixteenth_mean 12.969, last_mean 12.264 |
| `1798180737597169087-cb56933e` | 2026-12-24 | 3-3 | `13178895c712` | returned | inconclusive | run_total 18.752 s, delivered 24, dropped 0, raw10_max 44, saturated 0, eighth_mean 13.607, sixteenth_mean 12.688, last_mean 12.244 |
<!-- evidence-table:end -->
