# Camera, CSI and ISP

**CSI capture is implemented and host-checked. Physical capture remains
unqualified. ISP0 processing is driver code only.**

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
| OV5647 RAW10 at four sizes through 2592 × 1944 | Implemented. Host checks cover both module control polarities and one-plane delivery. | [Service check](../../checks/camera-service.py) |
| Two- or four-slot capture, IRQ wake, cache maintenance and guarded IOMMU mappings | The host model covers normal capture and buffer retention if capture or VIPP stays active. Detach checks for pending and prior translation faults under the IOMMU lock and fails closed on a failed scan. | [Service check](../../checks/camera-service.py) and [application](../../apps/camera-capture/main.c) |
| ISP0 idle clock/reset control | A standalone probe on port 3-3 configured 324 MHz and restored the entry reset and PLL words. The measured control work took 8.905 ms. | [Board evidence](../evidence/camera-isp.jsonl) |
| ISP0 processing from memory | Driver and host comparison retained. No OS image links the driver. A replay board run stopped before the frame trigger. | [ISP0 driver and qualification](../camera-isp0.md) |
| CSI sensor-to-memory capture | Unqualified. Confirm the module wiring and read the sensor ID before capture. | [Connector wiring and acceptance](../camera.md) |

On 3-3 the [CAM1 service](../os-device-services.md#csi-camera) passed
its clock, PHY calibration and I2C idle checks and closed cleanly.
TWI11 received [no acknowledgement](../evidence/camera-isp.jsonl)
at the [OV5647 address](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/arch/arm/boot/dts/overlays/ov5647.dtsi)
`0x36` with PE6 low or high at 100 and 400 kHz. The pin functions,
PE6 output latch and clock settings matched the intended configuration
at 100 kHz. Even with PE5 disabled and a single 50 ms enable before
the request, TWI11 sampled `0x6c` and SDA high on the ninth clock.
CAM1 and the spare connector responded alike to weak pulls on their
control pins. Neither observation establishes continuity or power at
the [camera](../handoff.md#board-state-and-recovery).

## Open work

1. Verify the OV5647 connection on CAM1 and read its ID. For both OV5647
   and OV5640, confirm the module clock and sensor configuration before
   capture. Check PHY settle and deskew,
   DMA address latching, IRQ delivery, pixel layout and coherence, then
   qualify stop and restart on each connector.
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
9 records in `docs/evidence/camera-isp.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
