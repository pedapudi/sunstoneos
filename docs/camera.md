# Native OV5640 control and camera integration

The [OV5640 driver](../drivers/camera/ov5640.c) implements sensor power sequencing,
identity checks, the reference driver's ten output sizes in three CSI-2 pixel
formats, stream start/stop, and bounded shutdown. The OS service uses this
driver for OV5640 and selects a separate OV5647 driver for RAW10.
[CAM1 captures all four OV5647 sizes](status/camera-isp.md) on board 3-3.
The OV5640 and CAM2 have host coverage. FreeRTOS runs the drivers.

## Modes follow the reference driver's mode table

Every OV5640 mode uses two CSI-2 data lanes, virtual channel 0 and a 24 MHz external
sensor clock. `ov5640_mode_get` derives a mode from an output size, a pixel
format and an optional frame length, and `ov5640_select` installs it before
open. Without a selection the driver uses 640 × 480 UYVY. The derivation
uses the reference driver's mode geometry and clock calculations.

- The crop rectangle, line length and default vertical blanking of each size.
- The starting pixel rate of each size and the link rate it implies for the
  format's bits per pixel, halved in the lanes when it exceeds 490 MHz.
- The PLL multiplier and system divider, chosen as the first PLL output at or
  above the required rate with the smallest excess.
- The timing clock the sensor derives from those dividers, and the 50 Hz and
  60 Hz automatic-exposure band steps and limits for the selected frame length.

The formats are UYVY and YUYV, both CSI-2 data type `0x1e` with 16 bits per
pixel, and 8-bit raw Bayer starting with a blue/green row (`SBGGR8`), data type
`0x2a`. A raw frame carries 8 bits per pixel, so the reference link rate for
the low-resolution sizes halves and so does the frame rate.

| Size | Output | Timing clock | Link clock | Frames/s, YUV422 | Frames/s, raw |
| --- | --- | ---: | ---: | ---: | ---: |
| QQVGA | 160 × 120 | 48 MHz | 192 MHz | 30.06 | 15.03 |
| QCIF | 176 × 144 | 48 MHz | 192 MHz | 30.06 | 15.03 |
| QVGA | 320 × 240 | 48 MHz | 192 MHz | 30.00 | 15.00 |
| VGA | 640 × 480 | 48 MHz | 192 MHz | 30.00 | 15.00 |
| NTSC | 720 × 480 | 96 MHz | 384 MHz | 30.03 | 15.02 |
| PAL | 720 × 576 | 96 MHz | 384 MHz | 30.03 | 15.02 |
| XGA | 1024 × 768 | 96 MHz | 384 MHz | 30.03 | 15.02 |
| 720p | 1280 × 720 | 62 MHz | 248 MHz | 30.27 | 30.27 |
| 1080p | 1920 × 1080 | 74 MHz | 296 MHz | 30.00 | 30.00 |
| QSXGA | 2592 × 1944 | 84 MHz | 336 MHz | 15.01 | 15.01 |

The table gives the YUV422 clocks. In Bayer mode the four lowest sizes use
24 MHz and 96 MHz, and NTSC, PAL and XGA use 48 MHz and 192 MHz. A frame takes `htotal × vtotal` timing-clock periods. The frame
length `vtotal` may be set between the output height plus 24 lines and 3,375
lines, the range of the reference vertical-blanking control. For example, VGA
with 2,000 lines runs at 15 frames/s. Changing the frame length changes how
many complete anti-banding steps fit in a frame. The step sizes in lines stay fixed for that mode.

For VGA UYVY the link clock is 192 MHz, 384 Mbit/s per data lane, and the
48 MHz timing clock divided by 1,600 clocks per line and 1,000 lines per frame
gives a nominal 30 frames/s. Each active line carries 1,280 image bytes. A tightly packed frame occupies 614,400 bytes before any receiver stride or
allocation padding. No physical clock or frame rate has been measured.

The sensor handles automatic exposure, gain and white balance. The initial
anti-flicker setting is 50 Hz. Initialization selects ordinary images or the
sensor's color-bar test pattern, which register `0x503d` = `0x84` enables as in
the Linux driver. The OS camera service configures ordinary UYVY output at the size the
application selects. The service exposes neither the sensor's test pattern
nor runtime exposure, autofocus or orientation controls. JPEG, RGB and
OV5640 Bayer modes are outside the service's current capture contract.

The reference sensor driver is
[Linux `drivers/media/i2c/ov5640.c`](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/media/i2c/ov5640.c),
SHA-256 `cdebbcd75dd5212d26a4d762144e07fbcdb9355fe9d73fb6b7883f9d76845783`.
The adapted code and unchanged register tables retain its GPL-2.0-or-later license
and original copyright notices. The separate older board sensor driver is not the
MIPI programming reference for this component.

## Platform admission precedes sensor I/O

One privileged worker serializes the [public API](../include/ov5640.h).
The worker initializes fresh zeroed storage once, requests open with an absolute
microsecond deadline, and polls until ready or faulted. Each poll performs at
most one I2C or platform operation, plus clock reads. Masked register updates
use separate read and write polls. The worker sleeps during delays and supplies the driver storage.

A platform can supply an optional block-write operation. The driver then writes
a run of up to 40 configuration entries at consecutive register addresses in
one I2C transaction, relying on the sensor's register-address auto-increment.
Masked entries, entries followed by a delay and the test-pattern register are
always written alone. Every register receives the same value in the same order
as with single writes. With block writes, configuration takes 125 write
transactions instead of 308. The native binding supplies the operation. The
sensor's auto-increment behavior on this board remains unverified.

The platform acquire callback must reserve the sensor, bus, pins, clocks and
power resources. It publishes a nonzero lease before any change that could
require recovery. Successful admission proves stable 24 MHz XCLK, suitable
module rails, PWDN asserted, and RESETB asserted when RESETB has its own control.
A module that combines the controls needs equivalent timing and electrical
behavior from its adapter. Neither connector voltage nor a
matching connector establishes this.

After admission, the driver waits at least 5 ms, deasserts PWDN, waits at least
1 ms, deasserts RESETB, and waits at least 20 ms before reading the chip identity.
A module whose RESETB has no separate control, such as one that ties RESETB to a
pull-up, selects the power-down-only sequence before open. That sequence omits
only the RESETB step and keeps both waits. The Linux driver uses the same
sequence when no reset GPIO is supplied.
It requires `0x5640`. Sensor I2C uses 7-bit address `0x3c`, a 16-bit big-endian
register address, and one data byte. This address is distinct from an 8-bit
address byte containing the read/write bit. An I2C read sends the register
address and uses a repeated start for the data byte.

Initialization disables frame transmission before the reference table exits
software standby. It preserves the table's 300 ms delay, programs the selected mode,
configures the lanes to enter the low-power LP11 idle state, and waits at least
500 microseconds. Readback verifies the clock, dimensions, format, virtual
channel, packet-disable state and selected test pattern. Ready indicates that the sensor register values match the requested
configuration. Capture requires a receiver and buffer setup.

Stream start requires a nonzero receiver capability. The platform validates
that capability against the complete mode and retains its clocks, routing,
capture buffers and ownership before the driver enables packets. Stream stop
disables the MIPI interface and frame transmission, then verifies both control
registers. The receiver capability remains retained across stop and restart.
The same sensor instance refuses a different receiver capability.

Close is accepted only after the sensor is ready with packets disabled.
The platform release callback must prove receiver isolation and drain before
powering down the module and releasing its resources. Sensor register readback
alone does not establish receiver or DMA quiescence. Reopening requires a fresh driver object and platform admission.

A failed callback, changed lease identity, wrong readback, backward clock or
expired deadline enters a terminal fault. The driver retains the sensor and
receiver identities and issues no further callbacks. Recovery must independently
establish isolation before reclaiming resources. A release callback that already
succeeded cannot be undone. An overdue successful release clears the sensor lease and leaves
a terminal fault. Callback contexts and the driver object must remain
reserved while operations or retained faults can reference them.

## Connector routes require module-specific electrical verification

The [board wiring record](board-wiring.md) identifies the V1.2 schematic.
Sheet 13 routes MCSIA to CAM1 and MCSIB to CAM2. Both connectors have four
physical data lanes. The OV5640 profile uses lanes zero and one.
The [SoC pin definitions](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi)
identify PE5 as MCLK1 and PE9 as MCLK2.

| Connector pins | CAM1 | CAM2 |
| --- | --- | --- |
| 2/3, 5/6 | MCSIA data lanes 0/1, negative/positive | MCSIB data lanes 0/1, negative/positive |
| 8/9 | MCSIA clock, negative/positive | MCSIB clock, negative/positive |
| 11/12, 14/15 | MCSIA data lanes 2/3, negative/positive | MCSIB data lanes 2/3, negative/positive |
| 17 | PE6 module control | PE10 module control |
| 18 | PE5, MCLK1 | PE9, MCLK2 |
| 20/21 | TWI11 clock/data | TWI9 clock/data |
| 22 | `VCC_3V3_CSI` | `VCC_3V3_CSI` |
| 1, 4, 7, 10, 13, 16, 19 | Ground | Ground |

The [board device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60i-a733-orangepi-zero3w.dts)
selects IMX219 configurations and marks PE6/PE10 as power-down controls.
It does not establish OV5640 module compatibility. Its disabled alternative
sensor also names different reset pins. Use the schematic and the actual
module's circuit to establish reset/power behavior, I/O voltage, cable orientation
and lane assignment before connection. Schematic sheet 6 connects pin 22
directly to DCDC1. The I2C supply switch DC1SW2 feeds VCC-PE,
including the 2.2 kΩ pull-ups on TWI11 shown on sheet 9. The
[pad supply readings](board-wiring.md#the-40-pin-header-uses-33-v-logic)
put PE at 3.3 V and PK at 1.8 V. These readings cannot establish the
voltage at the camera end of the ribbon.

For a Pi Zero camera adapter, compare the
[22-pin and 15-pin connector assignments](https://www.raspberrypi.com/documentation/accessories/camera.html).
The [board manual](https://drive.google.com/file/d/1R1MC9erKTztd87GvJ_UFE132x6KgPATe/view)
shows CAM1 on printed page 179. In its IMX219 example the 22-pin
contacts face away from the Orange Pi PCB. Check the contact side of each socket
separately. Disconnect all power before handling either end. With the
ribbon detached, check these paths, ground continuity and isolation
between supply and ground. Backing color alone cannot verify the wiring.

| Signal | 22-pin board end | 15-pin camera end |
| --- | --- | --- |
| Module control (CAM_IO0) | 17 | 11 |
| Module clock or LED (CAM_IO1) | 18 | 12 |
| I2C clock | 20 | 13 |
| I2C data | 21 | 14 |
| 3.3 V supply | 22 | 15 |

## CSI, D-PHY and ISP support remain separate implementation requirements

The [A733 datasheet](https://dl.radxa.com/cubie/a7a/docs/hw/datasheet/A733_Datasheet_V0.93.pdf),
version 0.93, section 3.7.1, specifies CSI-2 1.1, D-PHY 1.2 and up to
2 Gbit/s per lane. The three receivers have four, four and two lanes.
The board's two connectors expose the first two lane groups.
The native receiver must configure the two-lane profile explicitly and preserve
ownership of the unused lanes and shared PHY resources.

The pinned [camera platform definitions](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/vin/platform/sun60iw2_vin_cfg.h)
and device tree give the base addresses in the table.

| Function | Register base addresses |
| --- | --- |
| Camera clock controller and top-level routing | `0x05800000`, `0x05800800` |
| CSI receivers | `0x05820000`, `0x05821000`, `0x05822000` |
| Combo-PHY register windows | `0x05810100`, `0x05810200`, `0x05810300` |
| Associated MIPI packet-port windows | `0x05811000`, `0x05811400`, `0x05811800` |
| Camera DMA channels | `0x05830000` through `0x05835000`, stride `0x1000` |
| ISP and scalers | `0x05900000`; `0x05910000` through `0x05910c00`, stride `0x400` |

The [OS camera service](../apps/os/camera.c) owns one connector at a time.
It brings up the VI power domain through the shared power owner and leases
the VI, PLL_VIDEO0, the sensor bus and the connector pins. PLL_VIDEO0 supplies
324 MHz to the CSI and ISP clocks, using 24 MHz × 54 ÷ 4 as selected for this
board. The service gates the module clocks and asserts CSI and VIDEO_IN
reset before configuring the PLL. It releases reset, opens the local camera
clock gates, configures the shared PHY and starts the sensor's 24 MHz MCLK.
It probes the connector's sensor I2C bus and returns the module to power-down
after identifying it. The service leaves board supply control to the platform.

CAM1 uses port and parser 0 with TWI11. CAM2 uses port and parser 1 with
TWI9 on PE14/PE15. The service configures two lanes on virtual channel 0.
It derives D-PHY high-speed settle from the mode's link rate and a target
window of 115 ns + 8 unit intervals, where one unit interval is one data bit
period. OV5640 VGA uses 43 cycles of the CSI clock. The vendor defaults
give deskew codes of 2 for CAM1 and 7 for CAM2. The [CAM1 captures](status/camera-isp.md) use code 2. CAM2 remains unverified.

| Detected sensor | Service output | Internal path after the parser |
| --- | --- | --- |
| OV5640 at `0x3c`, chip ID `0x5640` | Ten NV16 modes. Y and interleaved Cb/Cr planes each have a stride of one byte per pixel. | ISP1 pass-through, VIPP0 scaler at unity, capture DMA0 |
| OV5647 at `0x36`, chip ID `0x5647` | SBGGR10 at 640 × 480, 1296 × 972, 1920 × 1080 and 2592 × 1944. One plane stores 10-bit Bayer samples in little-endian 16-bit words. | ISP1 pass-through, VIPP0 disabled, capture DMA0 |

To request an OV5640 frame interval, set `interval_num` and `interval_den`
in the enumerated mode before calling `camera.ops->start`. Set both fields
to zero for the default. At VGA the sensor scans 30,000 lines per second.
An interval of 1/26 s rounds to 1,154 lines, so `ss_csi_camera_current_mode`
reports 577/15,000 s while streaming. This fraction describes programmed
timing. Use frame completion timestamps to measure delivery. OV5647
accepts only the default interval.

The [OV5647 driver](../drivers/camera/ov5647.c) supplies CSI-2 data type
`0x2b` for RAW10. The service probes both supported power-down polarities
for OV5647. The Raspberry Pi v1.3 module uses an active-high supply enable
on CAM_IO0. The [Pi Zero](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/arch/arm/boot/dts/broadcom/bcm2708-rpi-zero.dts)
sets the camera bus to 100 kHz. Its
[OV5647 overlay](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/arch/arm/boot/dts/overlays/ov5647-overlay.dts)
specifies a 20 ms startup delay and a fixed 25 MHz clock. SunstoneOS
waits 21 ms before probing and drives CAM_IO1 at 24 MHz. The
[Pi Zero firmware](https://github.com/raspberrypi/firmware/blob/master/extra/dt-blob.dts)
assigns CAM_IO1 to the camera LED. Its function depends on the module.

Pass the OV5647 module's clock frequency in Hz to
`ss_csi_camera_open`. Power-down polarity alone cannot identify the clock.
Linux v6.12 accepts only 25 MHz, the clock selected by the capture example
for OV5647. For a sensor wired to the connector clock, selecting 24 MHz
scales the nominal rates by 24/25. This is an unverified extrapolation.
Enumeration and start use nominal intervals. The connector still supplies
24 MHz in both cases. The driver sets manual analogue gain to 2× and
exposes for 1,000 lines or four fewer than the total, whichever is less.
That gives 500 lines at VGA.

To choose exposure for a single OV5647 stream, call
`ss_csi_camera_start_manual(&mode, lines, gain_x16, deadline_us)` in
place of `camera.ops->start`. For example, 500 lines and gain 128
request 8× analogue gain at VGA. The [limits](../include/sunstone_csi_camera.h)
follow the sensor timing and gain register. An invalid request fails
before buffer allocation. An ordinary start restores the defaults.

Use `ss_csi_camera_start_auto(&mode, deadline_us)` for sensor-controlled
exposure and gain on OV5647. Night mode stays off to preserve the nominal
frame interval. The driver programs timing, controls and MIPI in standby,
then enables streaming with the receiver armed.
[OV5647 source record](../drivers/camera/sensor-sources.json)

## Live OV5647 exposure and gain

During capture, call `ss_csi_camera_set_exposure(lines, gain_x16, deadline_us)`
with the manual values above or pass two zeros to enable automatic control.
The camera owner leaves the frame ring and receiver running. A return of
1 means the sensor accepted the request. Frames already in progress can
still reflect the previous settings. Wait for another frame start before
reusing the group. An earlier request returns 0.

Linux v6.12 programs the exposure and gain registers separately.
SunstoneOS uses the same encoding and stages both controls in group 0
as specified in [OV5647 section 6.3](../drivers/camera/sensor-sources.json).
It enters the group, writes the mode and any manual values, ends the
group and launches it. Automatic control requires night mode and freeze
to be off. A failed transfer stops frame delivery. Release any borrowed
frames and stop. Stop closes an unfinished group without launching it.
If closure fails, the owner blocks reuse because standby can retain registers.

Use `ss_csi_camera_get_exposure(&settings, deadline_us)` to read the
mode, whole lines and gain in sixteenths. A frame start during the read
returns 0 and leaves the output untouched. Both calls return −1 on
refusal or failure. These register readings cannot identify the first
frame that used the settings.

## Applications acquire frames from the DMA ring

An application opens a connector with
[`ss_csi_camera_open`](../include/sunstone_csi_camera.h) and uses the
[shared camera API](../include/sunstone_camera.h) to enumerate, start, get,
release and stop frames. Open can succeed without a sensor. Enumeration then
returns no modes. The [capture application](../apps/camera-capture/main.c)
opens CAM1, selects VGA from the detected sensor's inventory and reports up
to eight frames with sequence, geometry, elapsed ticks and a payload
checksum, followed by stop and close results. A one-byte `/input/exposure`
file selects a live OV5647 check. The app takes eight frames at the
defaults, eight at 250 lines and 8× gain, then eight under automatic
control. It reads the controls after each group of eight to match the
[automatic start measurement](status/camera-isp.md). Eight frames do
not guarantee convergence.

The app releases early frames immediately. It meters and reports frames
7–8, 14–16 and 22–24, assuming no drops.
[`ss_csi_raw_mean_milli`](../include/sunstone_csi_camera.h) averages all
ten-bit samples in a borrowed SBGGR10 frame, skipping row padding.
Divide `raw_mean_milli` by 1,000 to get the mean in raw codes (0–1023).
A value of −1 means no measurement. To compare brightness under fixed
lighting without saving pixels, supply only `/input/exposure`. Compare
the first two reported means with the next three under manual control.
The last three show whether brightness continues to change under automatic control.

For the last frame of each group with a valid mean, the app also reports
the minimum and maximum sample, the count at 1023 and the lowest and
highest sums over 80 × 80 tiles. Divide each sum by 6,400 for the tile
mean. A single bright pixel can raise the maximum while leaving every
tile near black. Compare the tile means to detect larger bright regions.

With a one-byte `/input/raw10` file, a successful OV5647 capture
appends the last frame to the 716-byte `CAMERA_E` report. Read
614,400 bytes as little-endian 16-bit samples. The diagnostic reserves
this capacity even when the marker is absent. For continuous input see
[vision-control](../apps/vision-control/README.md#use-cam1).

For a color preview, use a one-byte `/input/xrgb` file instead. The app
appends 320 × 240 pixels to the same report, with four bytes per pixel
in blue, green, red, 255 order. The mode and checksum still describe the
original frame. The raw request takes precedence if both files exist.

Applications can call [`ss_csi_preview`](../include/sunstone_csi_camera.h)
before releasing a borrowed SBGGR10 frame. Each 2 × 2 cell supplies red,
blue and the average of its two green samples. The function scales the
chosen black and white levels to 0 and 255 and clips values outside that
range. The capture app uses the full 0–1023 range. The preview applies
neither white balance nor gamma correction.

To preview or meter a crop without copying pixels, use local copies of
the mode and frame. Start at even column `x` and even row `y` to preserve
BGGR order. Set the mode to the crop’s even width and height. Advance
`plane[0]` by `y * stride[0] + 2 * x` bytes and subtract that offset from
`bytes[0]`. Keep the original stride. The crop must fit inside the source
image. Its last row needs only the visible pixels.

The owner requests four slots (38.5 MiB at 2592 × 1944). If the allocator
reports insufficient space, it requests two. With two slots, DMA drops
frames while the application holds one. The owner maps the ring between
guard pages for the CSI IOMMU master. OV5640
also maps a read-only VIPP parameter page. The owner arms the route, capture
DMA and receiver before enabling sensor packets. DMA0 interrupt 149 handles
frame start, frame completion and errors on CPU0. Frame start advances the
DMA slot. Completion makes the slot readable unless DMA will overwrite it
for lack of a free slot. The handler wakes the application when a frame or
stream error is available. The application gets the completed slot after
cache invalidation and returns it with a token. The pointer is valid until
release or stop.

Stop masks the DMA interrupt, disables the route, stops the sensor and
asserts power-down. For NV16, VIPP must clear both the capture enable
and parameter ready bits.
The service checks the DMA active bit. The [IOMMU owner](iommu.md) scans
for faults during detach and checks the camera fault record before
switching the master to bypass. Only then can the service return memory
to the allocator.
Both stop and failed start retain the buffers and provider leases if the
route fails to disable, DMA remains active, the fault scan fails or reports
a translation fault, or detach fails. A sensor shutdown error alone can
still return backing after detach. Stop and release use owner and driver
time bounds and currently disregard the deadlines supplied by callers.
Close gates the module clocks and releases the pin and clock leases. The VI power owner
keeps the domain on. The physical stop condition, including retirement of
in-flight transactions, remains unqualified.

Live Bayer processing through ISP0 needs an online sensor route, completion
and drain checks for both camera IOMMU masters, statistics and sensor tuning.
The [ISP0 driver](camera-isp0.md) has a memory-input profile that the OS
service does not use.

## Hawkeye full-resolution support remains unresolved

The [Hawkeye documentation](https://docs.arducam.com/Raspberry-Pi-Camera/Native-camera/64MP-Hawkeye/)
identifies a 9,152 × 6,944 full-resolution image. The A733 datasheet gives
3,264 × 4,224 for online ISP operation. Section 3.3.1 gives an offline limit of 5,874 × 4,224. Section 3.7.1 gives
5,664 × 4,248. Both exclude a full Hawkeye frame through the documented ISP path.
Do not infer a valid raw bypass from this discrepancy. Receiver/parser widths,
line stride, DMA addressing, packet sizes and a real sensor mode must all be
established independently. Lower-resolution modes remain candidates. Hawkeye
sensor/actuator programming, firmware terms and physical module compatibility
remain separate work. OwlSight documentation describes a different product.

## OV5640 reference comparison and host checks

A software comparison against the pinned Linux OV5640 driver matched the
65,536-byte modeled sensor image, including the selected color-bar profile.
It covered all size and format combinations and six additional frame
lengths, including the ends of the admitted range. For custom frame lengths
the comparison covers clock and frame timing only. The camera service check
verifies the anti-banding limits at 1,154 and 504 lines in VGA mode. Block
writes preserved the individual register values and their order. The
comparison harness is outside the repository. [Reference comparison evidence](evidence/camera.jsonl)

The in-tree [camera service check](../checks/camera-service.py) models sensor
I2C, the clock gates, the receiver, DMA interrupts and IOMMU-backed frame
memory. It exercises OV5640 VGA, 720p and full resolution, all four OV5647
modes, both module control polarities at VGA, slot ownership under drops and DMA errors. It also checks
that stop cancels a waiting reader and that a delayed release cannot
free a frame in the next stream.
[Board coverage](status/camera-isp.md) distinguishes optical capture from
the built-in sensor pattern.

OV5640 acceptance requires an electrically matched OV5640 module and a
coordinator-owned board test. Start with identity, sensor register readback
and receiver timing on the selected connector. Confirm IRQ delivery and
capture dimensions, plane order and cache visibility on a controlled image.
Using the sensor's color bars requires exposing the driver's test-pattern
option to the capture path and exporting pixel bytes. Then check transport
errors, IOMMU faults and DMA retirement before reusing memory, followed by
repeated stop and restart.
