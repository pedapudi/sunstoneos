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
| DI301 deinterlacer | [sunstone_deinterlace.h](../include/sunstone_deinterlace.h) | [apps/os/deinterlace.c](../apps/os/deinterlace.c) | `checks/deinterlace-service.py` | `apps/deinterlace-check` |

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

### DI301 deinterlacer

The DI301 (A733 manual 14.4) reads the two fields of an interlaced NV12 picture from memory and writes one progressive
NV12 frame. A run either weaves the fields (WEAVE) or interpolates where the picture moves (MOTION). The service accepts
pictures from 32 by 32 to 2048 by 1280 pixels in multiples of 4. Fields may be the alternate rows of one frame or two
separate buffers.

The engine lies in PCK600 power domain 1 (DE_SYS), as the G2D does. An open asks the power-domain owner for that
domain through the helper in [apps/os/device-owner.c](../apps/os/device-owner.c) (`os_owner_domain_on`), which takes
the same rail, PCK600 and row steps as the G2D service. It then leases DE_SYS exclusively, checks that PERI0's 600 MHz
output runs, and brings the block up in the vendor's order: module gate closed and reset asserted, the shared DE_SYS
reset released, the DI reset released, the module clock set to PERI0_600M / 2 = 300 MHz (the device tree's rate), the
bus gate, the module gate. The finish interrupt (INTID 84) is enabled from the open to the close.

A run maps the job's planes for IOMMU master 9 (inputs read-only), cleans the inputs from the CPU caches and cleans and
drops the output's lines, writes every register of the job, and starts the engine. The finish interrupt wakes the
owner, which checks the engine idle and the IOMMU clean, drops the output's lines again and unmaps the planes. The
register values are derived from the fields of the vendor's register description and the values its configuration
code writes. The host check compares them with the words that `drivers/deinterlace/a733_deinterlace.c` generated at
640 x 480; the WEAVE program from that generator ran on the board ([deinterlace-native.md](deinterlace-native.md)).
MOTION keeps two motion-flag buffers, read and written in turn from run to run; they are taken at the first MOTION run
and returned at the close.

A run that outlives its bound (the manual's 4.02 cycles a pixel at 300 MHz, times a chosen 10, plus a chosen 1 ms)
pulses the engine's own reset. If the engine then reads idle, its planes are unmapped and the next run may go ahead;
if it stays busy, its planes stay mapped and every run is refused until the close, which resets the block before it
detaches the master.

DE_SYS is one exclusive clock lease. The G2D service holds it from its first open to the next boot, so in one boot an
application can use the deinterlacer or the G2D, not both. MOTION has not run on the board, and which instant its
output shows is not yet measured.
