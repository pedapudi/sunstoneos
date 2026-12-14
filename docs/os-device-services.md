# Device services for the devices the standalone images drove

Some devices were driven only by standalone test images that ran under a board session. The OS now owns each of them
from reset and runs a service for it. Applications call these services directly, as they call every other service
([application guide](application-guide.md)). Each service is an optional row of `OS_SERVICE_ROWS`
([apps/os/os-services.h](../apps/os/os-services.h)). It starts on the application's first call, and each device has one
public header, `include/sunstone_<device>.h`.

## The owner pattern

Applications run at EL0, where device registers are not mapped. Every device service therefore has one owner task. The
owner runs at EL1 on the service core (core 0), where the services' interrupts are routed. The task is created at
boot and touches no hardware until the first call.

An application call does the following, implemented in
[apps/os/device-owner.c](../apps/os/device-owner.c):

1. It puts an operation and its arguments on the owner's queue and notifies the owner.
2. It sleeps in the OS wait until the operation has run.
3. It returns the operation's result.

Several application tasks may call one device; their calls run one at a time, in arrival order. A call that waits for
the hardware, such as a transfer or a first conversion, sleeps on the device's interrupt with a precise-timer bound.
There is no polling and no tick wait.

Each open brings the device up from whatever state it is in. It asserts the block's reset with the gate closed,
releases the reset, opens the gate and then initialises the block. This follows the A733 manual's sequence for the
block, or the vendor source's behaviour where the manual is silent. A close stops the device and holds it in reset,
then returns its clock and pin leases.

## Services

| Device | Header | Service | Host check | Application |
| --- | --- | --- | --- | --- |
| GPADC0 | [sunstone_adc.h](../include/sunstone_adc.h) | [apps/os/adc.c](../apps/os/adc.c) | `checks/adc-service.py` | `apps/adc-read` |
| SPI (SPI3 on the header) | [sunstone_spi.h](../include/sunstone_spi.h) | [apps/os/spi.c](../apps/os/spi.c) | `checks/spi-service.py` | `apps/spi-loopback` |
| Crypto Engine (hash, HMAC, AES) | [sunstone_ce.h](../include/sunstone_ce.h) | [apps/os/ce-app.c](../apps/os/ce-app.c), in the owner of [apps/os/ce.c](../apps/os/ce.c) | `checks/ce-app-service.py` | `apps/ce-vectors` |
| Fan (PD5, PWM0 channel 5) | [sunstone_pwm.h](../include/sunstone_pwm.h), `SS_PWM_FAN` | [apps/os/hio.c](../apps/os/hio.c), the header PWM class | `checks/hio-service.py` | `apps/fan-pwm` |
| CSI camera (OV5640 on a camera connector) | [sunstone_csi_camera.h](../include/sunstone_csi_camera.h), with [sunstone_camera.h](../include/sunstone_camera.h) | [apps/os/camera.c](../apps/os/camera.c), with [drivers/camera/ov5640.c](../drivers/camera/ov5640.c) | `checks/camera-service.py` | `apps/camera-capture` |

### GPADC0

GPADC0 has seven 12-bit channels on dedicated analog pads. On this board, channels 0 to 3 observe the selection
dividers, channel 4 reaches the display connector, and channels 5 and 6 are not connected
(recorded by the retired standalone GPADC page, `git show 73bc531f8^:docs/adc-application.md`).

An open does the following:

1. It brings the converter up in continuous mode on the channels it was given.
2. It enables the data interrupt until every selected channel has converted once.
3. It returns.

After the open, a read copies the data registers, and the converter raises no further interrupts.

The acquisition time is derived from the source resistance that the application passes. The manual requires it to be
more than 10 RC, with a 6.4 pF sampling capacitor. The sample period is the reset default (50 kHz) unless the
acquisition time needs a longer one. The manual requires the period to exceed TACQ + 13 + 3 cycles.

Auto-calibration, the reference selector and the sample-rate bypass all keep their reset values. These are the values
the old standalone driver required.

The 24 MHz clock GPADC0_24M is shared with the thermal sensor, which gates it on at boot. The service leases that
clock shared and never writes it.

The bound on the first conversions after enable (10 ms) is not derived, because the manual gives no calibration time.
`ss_adc_info().first_conversion_us` records what each open took, so the first board run can replace the bound with a
measured value.

### SPI

The board routes one SPI controller to the 40-pin header: SPI3, on PE0 to PE4 with function 5. The board manual V1.0
(section 3.16.3) gives the header positions, and the route is recorded in the board description as
`struct sunstone_spi_route`.

An open does the following:

1. It takes the clock lease: the 24 MHz oscillator, and the exclusive SPI3 lease.
2. It holds the controller in reset with its bus gate closed.
3. It writes the module clock word, using M and N from `a733_spi_plan`.
4. It releases the reset and opens the gate.
5. It runs the SPI engine's soft reset and configuration (`drivers/spi/a733_spi.c`).
6. It leases the pins and enables the interrupt (GIC SPI 27).

A transfer runs on the controller's interrupt. Both FIFO triggers sit at half of the 64-byte FIFOs. Each interrupt
steps the engine, which moves up to 32 bytes each way. The handler then re-enables only the sources that the transfer
still needs. When the engine leaves its active state, the handler masks the controller and wakes the owner, which
completes the chip-select hold.

At 24 MHz, 32 bytes take 10.7 us, so the handler must run within that time of its interrupt or the receive FIFO
overruns. An overrun is reported as a failed transfer, not lost data. Transfers longer than a few kilobytes at the top
rate belong on DMA, which this service does not use yet.

A transfer that outlives the caller's timeout resets the controller, and the port must then be opened again.

Pins that another class also routes go to whichever class opens first: I2C2 and I2C3 use PE1 to PE4, and UART6 uses
PE0 and PE1.

### Crypto Engine

The Crypto Engine already had an OS owner, `apps/os/ce.c`, which brings the engine up and keeps the OS entropy
reservoir filled from its random number generator. Applications' hashes, HMACs and AES calls go to the same owner
rather than to a second one, because the engine runs one task at a time and every task shares its descriptor page and
its completion interrupt (INTID 200).

The owner admits the engine with the random number generator and the hash and AES units together
(`A733_CE_TRNG_SHA256_AES128`). The clock admission in `drivers/crypto/a733_ce_clock.c` accepts any admitted profile,
and holds RC16M only when the profile includes the random number generator.

The owner serves an application's call when no refill is in flight. The call is split into engine tasks, and the
service chains them in software, as the engine's own hash stream (`drivers/crypto/a733_ce_hash.c`) does:

- A hash carries its state from one compression of at most 2048 bytes to the next, and adds the method's padding
  before the last compression.
- HMAC is an inner and an outer hash over the block-sized key (RFC 2104). A key longer than the block is replaced by its
  hash first.
- AES runs tasks of at most 1024 bytes. CBC continues from the last ciphertext block, and CTR continues from the counter
  advanced by the blocks already done. The engine's key, IV and data lines are cleared after every AES task.

Each task has the bound that the reservoir's refills have (`A733_CE_PROBE_STEP_LIMIT_US`, 2 s). A task that fails or
outlives its bound leaves the engine retained, as before, and both the reservoir and the applications' calls are then
out of service until the next boot.

The random number generator's bytes are not offered to applications: they are unqualified
([radio-entropy.md](radio-entropy.md)).

### CSI camera

The board has two MIPI CSI-2 camera connectors. Connector 0 uses CSI port 0 and its sensor bus is TWI11. Connector 1
uses port 1 and TWI9. Both are wired for an OV5640 module with two data lanes, a 24 MHz sensor clock and a power-down
(PWDN) line; neither connector has a sensor reset line (`drivers/board/orangepi_zero3w.c`).

`ss_csi_camera_open` returns the shared camera contract of `include/sunstone_camera.h`, so an application drives a
CSI camera with the same operations as a USB camera: enumerate, start, next, release and stop. One connector is open
at a time.

The frame path runs from the sensor through the port's PHY, packet port and parser, the ISP in bypass and the VIPP0
scaler at unity to capture DMA0. Frames reach memory as NV16: a luminance plane and an interleaved Cb/Cr plane, each
width × height bytes with a stride of width. The sensor sends YUV 4:2:2, so ISP0 processing is not on this path. Raw
Bayer capture through ISP0 is a separate step that the service does not offer yet.

An open does the following:

1. It checks, without writing, that the VI power domain (PCK600 domain 0) is on, that PLL_VIDEO0 runs at the board's
   324 MHz on its 4X output, and that the VI bus gates are open.
2. It takes the clock lease: VI and the connector's I2C controller exclusive, PLL_VIDEO0 shared.
3. It gates the module clocks and asserts the CSI and VIDEO_IN resets, whatever state boot left.
4. It leases the pins: the ten CSI lane pins, the sensor clock pin, PWDN as an output driven to power-down, and the
   I2C pair.
5. It releases the resets and runs the CSI and ISP clocks from PLL_VIDEO0 4X, undivided (324 MHz, the board device
   tree's rate).
6. It sets up and calibrates the shared analog PHY ([camera-platform.md](camera-platform.md)).
7. It brings up the I2C controller with its interrupt, then starts the 24 MHz sensor clock.

A start does the following:

1. It takes four frame slots and a parameter page from the allocator, as memory the application can read, and maps
   them for the camera's IOMMU master.
2. It powers the sensor up, checks its identity and configures it for the mode through the OV5640 driver.
3. It programs VIPP0 and DMA0, enables the DMA interrupt, then programs the receiver and enables its packet port last.
4. It turns the sensor's stream on.

From then on the DMA interrupt runs the frame ring, and nothing polls. Each frame start latches the slot address
programmed before it, and the handler programs a free slot for the following frame. At frame done the slot is ready
for the application. When the application holds every other slot, the DMA rewrites the slot it has and that frame is
counted as dropped; a held frame is never overwritten.

A stop disables the DMA, VIPP0 and the receiver while the sensor still streams, so that VIPP0's capture-off reaches a
frame boundary. It then stops the sensor, asserts PWDN, confirms the DMA is idle, and detaches the IOMMU master before
the memory returns to the allocator.

The receiver's settle count is derived from the D-PHY specification rather than measured. The PHY ignores the data
lanes for a settle window that the specification bounds at 85 ns + 6 UI to 145 ns + 10 UI; the vendor driver counts that
window in CSI top-clock cycles. The service takes the middle of the window, 115 ns + 8 UI, at the mode's link rate:
43 cycles for 640 × 480. The deskew codes are the vendor source's defaults, 2 on port 0 and 7 on port 1. Both need a
board run to confirm them.

The service writes no rail, power domain or PLL. If PLL_VIDEO0 is not running at 324 MHz, or the VI domain is off, the
open fails and `ss_csi_camera_info` names the check. The connector's 3.3 V supply (`VCC_3V3_CSI`) has no regulator in
the board device tree, and the service neither checks nor switches it.
