# Native OV5640 control and camera integration

SunstoneOS supports onboard MIPI CSI-2 (Mobile Industry Processor Interface
Camera Serial Interface 2) cameras through a privileged FreeRTOS camera
service ([`apps/os/camera.c`](../apps/os/camera.c)). A camera connection
splits into two physical paths. A slow I2C (Inter-Integrated Circuit) control
bus configures the image sensor's registers, while high-speed differential
D-PHY lanes stream pixel packets into the A733 System-on-Chip (SoC) receiver
and Direct Memory Access (DMA) engine.

The [OV5640 driver](../drivers/camera/ov5640.c) implements sensor power
sequencing, identity checks, the Linux reference driver's ten output sizes in
three CSI-2 pixel formats, stream start and stop, and bounded shutdown. The OS
service uses this driver for OV5640 sensors and selects a separate
[OV5647 driver](../drivers/camera/ov5647.c) for 10-bit raw Bayer (`RAW10`)
sensors. On physical board port 3-3, [CAM1 captures all four OV5647
sizes](status/camera-isp.md). OV5640 capture and the second connector (CAM2)
currently have host model coverage only and await physical testing.

## Modes follow the reference driver's mode table

Every OV5640 mode uses two CSI-2 data lanes, virtual channel 0 and a 24 MHz
external sensor clock (`XCLK`). Calling `ov5640_mode_get` derives a complete
timing configuration from an output size, a pixel format and an optional frame
length in lines (`vtotal`). Calling `ov5640_select` installs that mode before
open. Without a selection, the driver defaults to 640 × 480 `UYVY`. The
derivation matches the Linux reference driver's geometry and clock
calculations.

- The sensor array crop rectangle, total pixels per line (`htotal`) and
  default vertical blanking lines of each size.
- The starting pixel rate of each size and the serial link clock it requires
  for the format's bits per pixel. When the computed link clock exceeds
  490 MHz, the MIPI divider switches from 2 to 1 and the data lanes run at
  half the computed link rate.
- The internal Phase-Locked Loop (PLL) multiplier (4 through 252, even values
  above 127) and system divider (1 through 16), keeping the PLL at or below
  1 GHz and picking the first output at or above the required rate with the
  smallest excess.
- The sensor timing clock (`pixel_hz`) derived from those dividers, along
  with the 50 Hz and 60 Hz automatic-exposure anti-banding step sizes and
  maximum step counts for the selected frame length.

The driver supports three pixel formats. `UYVY` and `YUYV` are packed 8-bit
YUV 4:2:2 formats (luma `Y` at every pixel, chroma `U`/`V` shared across
horizontal pairs) that use CSI-2 data type `0x1e` and carry 16 bits per pixel.
`SBGGR8` is an 8-bit raw Bayer format whose 2 × 2 color filter tiles start
with a blue and green row followed by a green and red row. It uses CSI-2 data
type `0x2a` and carries 8 bits per pixel. Because raw Bayer halves the bits
per pixel, the reference link clock and nominal frame rate halve on the seven
lower-resolution modes.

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

The clock columns in the table list the YUV 4:2:2 values. In `SBGGR8` mode,
the four lowest sizes use a 24 MHz timing clock and 96 MHz link clock, while
NTSC, PAL and XGA use 48 MHz and 192 MHz. One complete frame takes
`htotal × vtotal` timing-clock periods. Callers can set `vtotal` between the
output height plus 24 blanking lines (`OV5640_MIN_VBLANK`) and 3,375 lines
(`OV5640_MAX_VTOTAL`), matching the reference vertical-blanking control. For
example, VGA (`htotal` = 1,600) with `vtotal` = 2,000 runs at 15 frames/s.
Changing `vtotal` changes how many complete anti-banding steps fit within the
`vtotal − 4` exposure lines while keeping each step's line count fixed.

For VGA `UYVY`, the 192 MHz double-data-rate link clock transfers 384 Mbit/s
per data lane. Dividing the 48 MHz timing clock by 1,600 clocks per line and
1,000 lines per frame produces 30.00 frames/s. Each active line carries
1,280 image bytes (640 pixels × 2 bytes), so one tightly packed frame occupies
614,400 bytes before any receiver stride or page alignment padding. No
physical OV5640 clock or frame rate has been measured on this board.

The OV5640 runs automatic exposure, gain and white balance internally, with
50 Hz anti-flicker selected at initialization. Calling `ov5640_init` selects
normal optical output (`color_bars = 0`) or the sensor's built-in color-bar
test pattern (`color_bars = 1`), which writes `0x84` to register `0x503d` as
in the Linux driver. The OS camera service always requests normal `UYVY`
output at the application's chosen size and currently omits runtime exposure,
autofocus, orientation, JPEG, RGB, `SBGGR8` and color-bar controls for OV5640.

The reference sensor driver is
[Linux `drivers/media/i2c/ov5640.c`](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/media/i2c/ov5640.c),
SHA-256 `cdebbcd75dd5212d26a4d762144e07fbcdb9355fe9d73fb6b7883f9d76845783`.
The adapted code and unchanged register tables retain its GPL-2.0-or-later
license and original copyright notices. The older parallel-bus board driver
uses a different programming model and is excluded as a MIPI reference.

## Platform admission precedes sensor I/O

One privileged owner task serializes all calls to the
[OV5640 driver API](../include/ov5640.h). The owner initializes fresh zeroed
`struct ov5640` storage once, calls `ov5640_open` with an absolute microsecond
deadline, and calls `ov5640_poll` until the driver reports done (`1`) or
enters a fault (`-1`). Each poll executes at most one I2C or platform
callback plus pre- and post-call clock reads, so the owner can bound work per
step and sleep during inter-step delays. Masked read-modify-write register
updates take separate read and write polls.

A platform binding may provide an optional `write_block` callback. When
present, the driver groups up to 40 consecutive plain register entries
(`OV5640_BLOCK_BYTES`) into a single I2C write transaction using the sensor's
internal address auto-increment. Masked entries, entries followed by a delay
and the test-pattern register always use single-byte writes. Every register
receives the same value in the same order, reducing configuration from 308
single writes to 125 transactions. The OS camera service supplies `write_block`,
though OV5640 auto-increment remains unverified on physical hardware.

Before sensor I/O begins, the platform `acquire` callback reserves the sensor,
I2C bus, pins, clocks and power resources, publishing a nonzero lease token
before making any hardware change that would require cleanup. A successful
`acquire` guarantees a stable 24 MHz `XCLK`, valid module supply rails,
power-down (`PWDN`) asserted, and active-low reset (`RESETB`) asserted when
`RESETB` has its own control line. Modules that combine power and reset
require matching electrical timing from their adapter. Matching a connector
pinout or supply voltage alone cannot guarantee safe startup.

After admission, the driver waits at least 5 ms, deasserts `PWDN`, waits at
least 1 ms, deasserts `RESETB`, and waits at least 20 ms before reading the
chip identity. Calling `ov5640_pwdn_only` before open selects modules that tie
`RESETB` to a pull-up with no separate reset GPIO (the Orange Pi Zero 3W board
profile). That sequence omits the `RESETB` toggle while keeping both the 1 ms
and 20 ms waits, matching Linux when no reset GPIO is configured.

The driver then checks that registers `0x300a` and `0x300b` read `0x5640`.
OV5640 Serial Camera Control Bus (SCCB, compatible with I2C) transactions use
7-bit address `0x3c`, a 16-bit big-endian register address and one data byte.
(The 7-bit address excludes the bus read/write bit shifted into the low bit of
an 8-bit address byte.) A register read sends the two address bytes, issues a
repeated start and reads one data byte.

During configuration, the driver keeps frame transmission disabled while the
reference initialization table exits software standby, honors the table's
300 ms settle delay, writes the selected mode, places the MIPI lanes in the
D-PHY `LP11` (low-power idle) state and waits at least 500 µs. Readback
verifies clock dividers, image dimensions, pixel format, virtual channel,
packet-disable bits and test-pattern selection. Reaching `OV5640_READY` proves
only that the sensor registers match the requested configuration. Capturing
frames still requires an armed CSI receiver and DMA memory.

Starting a stream via `ov5640_start` requires a nonzero receiver capability
token. The platform `receiver` callback must verify that the receiver clocks,
routing, capture buffers and ownership match the selected mode before the
driver enables MIPI packets. Calling `ov5640_stop` disables the MIPI output
and frame transmission, then reads both control registers back to confirm.
The receiver token stays attached across stop and restart, and the same
`struct ov5640` instance rejects any different receiver token.

Calling `ov5640_close` succeeds only from `OV5640_READY` with packets
disabled. The platform `release` callback must confirm receiver isolation and
DMA drain before cutting module power and releasing resources, because sensor
register readback alone cannot prove that in-flight DMA writes have finished.
Reopening the sensor requires fresh zeroed driver storage and a new admission.

Any failed callback, changed lease token, readback mismatch, non-monotonic
clock read or expired deadline moves the driver to `OV5640_FAULT`. That state
is terminal. The driver retains its sensor and receiver tokens and invokes no
further callbacks, so callers must keep the driver struct and callback
contexts alive until independent recovery isolates hardware. An already
completed `release` callback cannot be undone, so an overdue release clears
the lease while leaving the driver faulted.

## Connector routes require module-specific electrical verification

The [board wiring record](board-wiring.md) documents the Orange Pi Zero 3W
V1.2 schematic. Sheet 13 routes `MCSIA` to `CAM1` and `MCSIB` to `CAM2`. Each
22-pin connector wires four physical CSI-2 data lanes, though both current
sensor profiles use only lanes 0 and 1. The
[SoC pin definitions](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi)
map `PE5` to `MCLK1` and `PE9` to `MCLK2`.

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
configures IMX219 sensors and assigns `PE6` and `PE10` as power-down pins,
which does not prove compatibility with an arbitrary OV5640 module. Before
attaching any camera module, inspect both the board schematic and the module
circuit to verify reset polarity, I/O voltage, ribbon orientation and lane
mapping. On schematic sheet 6, pin 22 connects directly to `DCDC1`, and switch
`DC1SW2` supplies `VCC-PE` including the 2.2 kΩ pull-ups on `TWI11` (sheet 9).
[Pad supply readings](board-wiring.md#the-40-pin-header-uses-33-v-logic) show
bank PE at 3.3 V and bank PK at 1.8 V, which still leaves the voltage
regulation on the camera module side to be verified per module.

When adapting a 15-pin Raspberry Pi camera to the 22-pin board socket, verify
the [22-pin and 15-pin connector assignments](https://www.raspberrypi.com/documentation/accessories/camera.html).
The [board manual](https://drive.google.com/file/d/1R1MC9erKTztd87GvJ_UFE132x6KgPATe/view)
shows `CAM1` on printed page 179 with the 22-pin ribbon contacts facing away
from the printed circuit board (PCB). Always disconnect power before inserting
or removing a ribbon, check the contact side of both sockets independently,
and verify continuity on the signals below plus isolation between supply and
ground while the ribbon is detached. Ribbon backing color varies across
vendors and is unreliable.

| Signal | 22-pin board end | 15-pin camera end |
| --- | --- | --- |
| Module control (CAM_IO0) | 17 | 11 |
| Module clock or LED (CAM_IO1) | 18 | 12 |
| I2C clock | 20 | 13 |
| I2C data | 21 | 14 |
| 3.3 V supply | 22 | 15 |

## CSI, D-PHY and ISP support remain separate implementation requirements

The [A733 datasheet](https://dl.radxa.com/cubie/a7a/docs/hw/datasheet/A733_Datasheet_V0.93.pdf)
(version 0.93, section 3.7.1) specifies CSI-2 1.1, D-PHY 1.2 and up to
2 Gbit/s per lane across three receivers with four, four and two lanes. The
board exposes the first two receivers on `CAM1` and `CAM2`. Because SunstoneOS
runs two-lane sensor modes, the service explicitly configures lanes 0 and 1
while keeping ownership of the unused lanes and shared analog PHY registers.

The pinned [camera platform definitions](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/vin/platform/sun60iw2_vin_cfg.h)
and device tree place the camera blocks at these physical base addresses.

| Function | Register base addresses |
| --- | --- |
| Camera clock controller (`CSIC_CCU`) and top-level routing | `0x05800000`, `0x05800800` |
| CSI receivers (parsers 0 to 2) | `0x05820000`, `0x05821000`, `0x05822000` |
| Combo-PHY register windows | `0x05810100`, `0x05810200`, `0x05810300` |
| MIPI packet-port windows | `0x05811000`, `0x05811400`, `0x05811800` |
| Camera DMA channels | `0x05830000` through `0x05835000`, stride `0x1000` |
| ISP and Video Input Post-Processor (VIPP) scalers | `0x05900000`, and `0x05910000` through `0x05910c00` (stride `0x400`) |

The [OS camera service](../apps/os/camera.c) owns one connector at a time. At
open, it powers on the Video Input (`VI`) power domain (PCK600 domain 0)
through the shared power-domain owner and acquires leases for `VI`,
`PLL_VIDEO0`, the connector's Two-Wire Interface (`TWI`, Allwinner's I2C
controller) and the connector pins. `PLL_VIDEO0` supplies 324 MHz to both the
CSI and ISP module clocks using `24 MHz × 54 ÷ 4` (`N = 54`, `P0 = 4`),
matching the board device tree. The service gates the module clocks and holds
`CSI` and `VIDEO_IN` in reset while programming `PLL_VIDEO0`, releases the
resets, opens the local `CSIC_CCU` block gates, calibrates the shared analog
PHY and enables the 24 MHz sensor clock (`MCLK1` or `MCLK2`). It then probes
the connector's I2C bus to identify the attached sensor and returns the sensor
to power-down until streaming starts. Board power rails remain under platform
control.

`CAM1` (connector 0) uses PHY port 0, parser 0 and `TWI11` at 400 kHz. `CAM2`
(connector 1) uses PHY port 1, parser 1 and `TWI9` (pins `PE14`/`PE15`) at
100 kHz. Both run two data lanes on virtual channel 0. After high-speed entry,
the D-PHY receiver ignores lane transitions for a settle window (`THS-SETTLE`)
between `85 ns + 6 UI` and `145 ns + 10 UI`, where one unit interval (`UI`) is
one data-bit period (half a link clock period). The service targets the
midpoint, `115 ns + 8 UI`, measured in 324 MHz CSI clock cycles (43 cycles for
OV5640 VGA). Deskew codes follow the vendor defaults of 2 on `CAM1` (verified
on board 3-3) and 7 on `CAM2` (unverified on hardware).

| Detected sensor | Service output | Internal path after the parser |
| --- | --- | --- |
| OV5640 at `0x3c`, chip ID `0x5640` | Ten `NV16` modes (two planes, `Y` and interleaved `Cb`/`Cr`, each with stride equal to width) | ISP1 pass-through, VIPP0 scaler at unity, capture DMA0 |
| OV5647 at `0x36`, chip ID `0x5647` | `SBGGR10` at 640 × 480, 1296 × 972, 1920 × 1080 and 2592 × 1944 (one plane of little-endian 16-bit words holding 10-bit Bayer samples, stride `2 × width`) | ISP1 pass-through, VIPP0 disabled, capture DMA0 |

To request a custom OV5640 frame interval, set `interval_num` and
`interval_den` in the `struct sunstone_camera_mode` returned by enumeration
before calling `camera.ops->start`. Leaving both zero selects the default
frame length. At VGA, the OV5640 scans 30,000 lines per second. Requesting
`1/26` s rounds to 1,154 lines (ties round up), so `ss_csi_camera_current_mode`
reports `577/15000` s while streaming. This fraction is the programmed sensor
period. Use each frame's `completed_us` timestamp to measure actual delivery
intervals. OV5647 accepts only its default interval.

The [OV5647 driver](../drivers/camera/ov5647.c) transmits `RAW10` using CSI-2
data type `0x2b`. During open, the service probes both `PWDN` polarities for
OV5647. A bare sensor uses active-high power-down, and Raspberry Pi Camera
v1.3 modules wire `CAM_IO0` as an active-high power-regulator enable.
The [Pi Zero device tree](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/arch/arm/boot/dts/broadcom/bcm2708-rpi-zero.dts)
runs its camera I2C bus at 100 kHz, and its
[OV5647 overlay](https://github.com/raspberrypi/linux/blob/rpi-6.12.y/arch/arm/boot/dts/overlays/ov5647-overlay.dts)
waits 20 ms at startup for a fixed 25 MHz onboard crystal. SunstoneOS waits
21 ms before probing and drives `CAM_IO1` at 24 MHz. On Raspberry Pi modules,
[firmware configuration](https://github.com/raspberrypi/firmware/blob/master/extra/dt-blob.dts)
routes `CAM_IO1` to the module LED, so its effect depends on the attached PCB.

Pass the module's input clock in Hz as the second argument to
`ss_csi_camera_open`. The driver cannot infer this frequency from the
power-down pin or chip ID. The connector output stays at 24 MHz even if
the module has its own oscillator. Passing `25000000` selects Linux v6.12
timing. Passing `24000000` selects 30 Hz timing at 1080p and scales the
nominal pixel and link rates by `24/25` at other resolutions.

At 24 MHz the [1080p profile](../drivers/camera/sensor-sources.json)
uses the Raspberry Pi driver's 1080p multiplier and MIPI timing.
Its 84 MHz pixel clock gives 30 frames/s at 2,500 clocks per line and
1,120 lines per frame. The two lanes each carry 420 Mbit/s, the same
rate as full resolution at that input clock. The receiver waits 43 cycles
at 324 MHz (132.7 ns), within the 99.3–168.8 ns settle window.

By default, `ov5647_init` sets manual analogue gain to 2× (`gain_x16 =
32`) and integration time to `min(1000, vtotal − 4)` lines (500 lines at VGA,
where vertical total size `VTS` is 504).

To start one OV5647 stream with custom manual exposure and gain, call
`ss_csi_camera_start_manual(&mode, lines, gain_x16, deadline_us)` in place of
`camera.ops->start`. Valid `lines` span 4 through `VTS − 4` (500, 1431, 1100
and 1964 for VGA, 1296 × 972, 1080p and 2592 × 1944 at 25 MHz), keeping the
sensor's 4-line vertical blanking margin. At 24 MHz the 1080p limit rises
to 1116 lines. Valid `gain_x16` spans 16 (1×) through 1023
(63.94×) in sixteenths of unity gain, matching the 10-bit gain register. For
example, `lines = 500` and `gain_x16 = 128` select 500 lines and 8× gain at
VGA. Invalid ranges fail with `-1` before buffer allocation, and a subsequent
ordinary `camera.ops->start` restores the defaults.

Calling `ss_csi_camera_start_auto(&mode, deadline_us)` starts an OV5647 stream
with sensor-controlled automatic exposure and gain. Night mode stays disabled
so the sensor maintains its nominal frame interval. Both start paths program
timing, exposure and MIPI framing in standby before enabling streaming with
the receiver armed. See [OV5647 source record](../drivers/camera/sensor-sources.json).

## Live OV5647 exposure and gain

While an OV5647 stream is running, call
`ss_csi_camera_set_exposure(lines, gain_x16, deadline_us)` with manual values
in the ranges above, or pass `(0, 0)` to enable automatic exposure and gain.
The camera owner updates the sensor without stopping the DMA ring or receiver.
A return value of `1` confirms that the sensor accepted the group launch.
Frames already in flight can still use the previous settings. Because the
sensor latches group 0 at vertical synchronization (`VSYNC`), callers must
wait for at least one frame start before submitting another update. Calling
earlier returns `0` without touching the sensor.

Linux v6.12 writes exposure and gain registers independently. SunstoneOS uses
the same register encoding (`0x3500`–`0x3502` in sixteenths of a line and
`0x350a`–`0x350b` for gain) and stages both inside group 0 per
[OV5647 section 6.3](../drivers/camera/sensor-sources.json). It opens group 0
(`0x3208 = 0x00`), writes mode (`0x3503`) and any manual exposure and gain
bytes, closes the group (`0x3208 = 0x10`) and launches it (`0x3208 = 0xa0`).
Grouping prevents a frame from mixing a new exposure time with an old gain.
Automatic mode also verifies that night mode and freeze are cleared in
register `0x3a00`. If an I2C transfer fails mid-update, the owner stops frame
delivery and wakes any waiting reader. The application must release borrowed
frames and call `stop`, which closes an unfinished group without launching it.
If closing that group fails, the owner retains the device in a faulted state
because `PWDN` can preserve sensor registers across restarts.

Call `ss_csi_camera_get_exposure(&settings, deadline_us)` to read the current
sensor registers (`lines`, `gain_x16` and `automatic`). If a `VSYNC` occurs
during the read, the call returns `0` without modifying `settings` so the
caller can retry on a consistent frame. Both live-control calls return `-1` on
invalid arguments, wrong state or bus fault. Register readback reflects the
sensor's current register values and cannot tag which buffered frame first
used them.

## Applications acquire frames from the DMA ring

Applications open a connector with
[`ss_csi_camera_open`](../include/sunstone_csi_camera.h) and operate it
through the [shared camera contract](../include/sunstone_camera.h)
(`enumerate`, `start`, `next`, `release` and `stop`), the same interface used
by USB Video Class (UVC) cameras. Open succeeds even when no sensor responds
on I2C (`sensor_id = 0`), in which case enumeration returns zero modes. For CSI,
`start` and `next` use absolute microsecond deadlines from the monotonic counter
(`ss_counter_ticks() / 24` in applications, matching `sunstone_deadline_now_us`).

```c
struct sunstone_camera cam;
struct sunstone_camera_mode mode = {0};
if (ss_csi_camera_open(0, 25000000u, &cam) == 1) {
    struct sunstone_camera_mode m;
    for (unsigned i = 0; cam.ops->enumerate(cam.context, i, &m) == 1; ++i) {
        if (m.width == 640 && m.height == 480) mode = m;
    }
    uint64_t now = ss_counter_ticks() / 24u;
    if (mode.width && cam.ops->start(cam.context, &mode, now + 2000000u) == 1) {
        struct sunstone_camera_frame f;
        now = ss_counter_ticks() / 24u;
        if (cam.ops->next(cam.context, &f, now + 1000000u) == 1) {
            /* Read f.plane[0] (and f.plane[1] for NV16) before release. */
            cam.ops->release(cam.context, f.token, now + 1000000u);
        }
        cam.ops->stop(cam.context, ss_counter_ticks() / 24u + 2000000u);
    }
    ss_csi_camera_close();
}
```

The [capture application](../apps/camera-capture/main.c) opens `CAM1`, selects
640 × 480 from the enumerated modes, captures up to eight frames, computes an
FNV-1a checksum over the active plane bytes, releases each frame, and writes a
`CAMERA_E` report containing status codes, frame timings and
`struct ss_csi_camera_info`. Supplying a one-byte `/input/exposure` file runs
a 24-frame live OV5647 control sequence on board hardware. It captures eight
frames at the defaults, eight at 250 lines and 8× gain, and eight under
automatic control, reading back registers after frames 8, 16 and 24 to align
with the [automatic-start measurement](status/camera-isp.md). Eight frames do
not guarantee that automatic exposure has settled.

In that exposure mode, the application releases earlier frames immediately and
records frames 7–8, 14–16 and 22–24 when no frames drop.
[`ss_csi_raw_mean_milli`](../include/sunstone_csi_camera.h) averages all
10-bit samples in a borrowed `SBGGR10` frame while skipping row padding.
Divide `raw_mean_milli` by 1,000 for the mean in raw 10-bit codes (0–1023). A
return of `-1` indicates an invalid layout or unmetered frame. For the final
metered frame of each eight-frame group, the app also records the minimum and
maximum sample, the count of saturated pixels at 1023, and the darkest and
brightest sums over 80 × 80 pixel tiles. Dividing a tile sum by 6,400 yields
the tile mean, separating a single hot pixel from a broadly lit region.

Supplying a one-byte `/input/raw10` file appends the last 614,400-byte VGA
`SBGGR10` frame (little-endian 16-bit samples) to the 716-byte `CAMERA_E`
report. Supplying a one-byte `/input/xrgb` file instead appends a 320 × 240
linear preview (four bytes per pixel in blue, green, red, 255 order) while
keeping the original frame's mode and checksum. If both files are present,
`/input/raw10` takes precedence. For continuous live inference, see
[vision-control](../apps/vision-control/README.md#use-cam1).

Applications can convert any borrowed `SBGGR10` frame in place using
[`ss_csi_preview`](../include/sunstone_csi_camera.h) before calling `release`.
Each 2 × 2 Bayer cell maps to one output pixel using its blue sample, red
sample and the average of its two green samples, linearly mapped from caller
`black` and `white` raw levels to 0–255 with clipping. The capture app passes
`0` and `1023`. This helper performs no white balance or gamma correction.

For inference, `ss_csi_rgb8_planar` writes contiguous red, green and blue
planes directly into a separate input tensor. Choose a block size of 2 or 4
that divides both dimensions. Each square block yields one output pixel.
The helper averages each color's sites and truncates the ten-bit mean to
eight bits. [CAM1 inference](../apps/vision-control/README.md#use-cam1)
uses both sizes.

To convert or meter a sub-rectangle without copying pixels, adjust local
copies of the mode and frame structs. Choose an even starting column `x` and
even starting row `y` so the Bayer cell order remains `BGGR`, set the mode's
width and height to the crop's even dimensions, advance `plane[0]` by
`y * stride[0] + 2 * x` bytes, subtract that byte offset from `bytes[0]`, and
keep the original `stride[0]`. The crop must stay inside the source bounds,
and the last row needs only its visible pixels (`2 * width` bytes).

During `start`, the camera owner allocates four page-aligned frame slots from
OS device memory (38.5 MiB at 2592 × 1944, where each 10,080,256-byte slot
holds two bytes per pixel). If memory is tight (`SS_MEMORY_NO_SPACE`), it
falls back to two slots. Four slots let DMA write one slot and queue the next
while one completed slot waits and the application holds another. With two
slots, holding a frame leaves no free buffer for the following `VSYNC`, so DMA
overwrites a slot and increments `dropped`. Check `info.slots` after start.

The owner maps the ring through the Input-Output Memory Management Unit
(IOMMU) for master 1 (`A733_IOMMU_CSI_MASTER`) with one unmapped 4 KiB guard
page before and after the slots so a DMA overrun raises a translation fault
before reaching adjacent memory. For OV5640, it also maps a read-only 4 KiB
VIPP0 unity-parameter page immediately after the slots. After cleaning and
invalidating the ring cache lines, the owner arms routing, capture DMA0,
interrupt 149 (`vinc00`, routed to CPU0) and the receiver, then enables sensor
packets. In the interrupt handler (`os_camera_irq`), `VSYNC` latches the
previously programmed slot as active and programs a free slot for the next
frame. Frame-done marks the completed slot ready and wakes any waiting reader.
When `next()` returns a slot, the owner invalidates its CPU cache lines so the
application reads fresh DMA bytes. The returned pointers remain valid until
`release()` or `stop()`.

Calling `stop` masks interrupt 149, disables the route while the sensor still
streams, stops the sensor, asserts `PWDN` and checks the DMA active status
(`CAP_STA`). For an interrupted frame or DMA error, it clears the previous
capture completion before disabling the channel. The receiver stays on
for up to one frame period while the owner checks for a fresh final write
(`CD_PD`). Missing completion keeps the buffers and mappings reserved.
Before switching master 1 back to bypass and returning buffers to
the allocator, the [IOMMU owner](iommu.md) scans for pending or prior
translation faults under its lock. Both `stop` and a failed `start` retain
the frame buffers and provider leases if route disable fails, DMA stays
active, the fault scan reports an error or detach fails. A sensor shutdown
error alone still allows memory release after a clean IOMMU detach, unless an
OV5647 live exposure group remained unclosed. Stop and release enforce
internal owner and driver bounds and ignore caller deadlines. Calling
`ss_csi_camera_close` stops any active stream, gates module clocks, turns off
`PLL_VIDEO0` and releases pin and clock leases while leaving the `VI` power
domain enabled. Physical DMA drain and transaction retirement during stop
remain unqualified on hardware.

Live Bayer processing through ISP0 requires an online sensor-to-ISP0 route,
completion and drain proofs for both camera IOMMU masters, statistics
readback and sensor tuning. The separate [ISP0 driver](camera-isp0.md)
implements memory-to-memory replay only and is unlinked from OS images.

## Hawkeye full-resolution support remains unresolved

The [Hawkeye documentation](https://docs.arducam.com/Raspberry-Pi-Camera/Native-camera/64MP-Hawkeye/)
specifies a 9,152 × 6,944 full-resolution image. The A733 datasheet caps
online ISP processing at 3,264 × 4,224, while giving offline limits of
5,874 × 4,224 (section 3.3.1) and 5,664 × 4,248 (section 3.7.1). Both offline
figures exclude full-resolution Hawkeye frames through the documented ISP
path. A raw bypass path cannot be assumed from that datasheet discrepancy.
Supporting any Hawkeye mode requires independently verifying receiver widths,
line stride, DMA addressing, packet sizes, sensor and actuator programming,
firmware license terms and module electrical compatibility. Lower-resolution
modes remain candidates. OwlSight documentation describes a separate product.

## OV5640 reference comparison and host checks

An offline comparison against the pinned Linux OV5640 driver matched the full
65,536-byte modeled sensor register image, including the color-bar profile,
across all 30 size-and-format pairs and six custom frame lengths spanning the
admitted vertical-blanking range. Custom frame lengths were checked for clock
and timing registers, and the in-tree service check verifies anti-banding
limits at 1,154 and 504 lines in VGA mode. Block writes produced the same
register values and ordering as single writes. The comparison harness lives
outside the repository. See [reference comparison evidence](evidence/camera.jsonl).

The in-tree [camera service check](../checks/camera-service.py) runs on the
host and models sensor I2C, clock gates, the CSI receiver, DMA interrupts and
IOMMU-backed frame memory. It exercises OV5640 VGA, 720p and full resolution,
all four OV5647 sizes, both `PWDN` polarities at VGA, slot drops, DMA errors,
cancellation of a blocked reader on `stop`, and rejection of stale release
tokens from a previous stream. [Board coverage](status/camera-isp.md)
distinguishes optical captures from the sensor's built-in color-bar test
pattern.

Physical OV5640 qualification requires an electrically verified OV5640 module
and a coordinator-owned board run. Qualification should verify chip identity,
register readback and receiver timing on the target connector, then confirm
interrupt delivery, plane geometry and cache visibility on a known image
(exposing the color-bar option and pixel export as needed), and finally check
transport errors, IOMMU fault retention, DMA retirement and repeated stop and
restart.
