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
| PCIe root port and the device behind it | [sunstone_pcie.h](../include/sunstone_pcie.h) | [apps/os/pcie.c](../apps/os/pcie.c) | `checks/pcie-service.py` | `apps/pcie-check` |
| NVMe drive behind the PCIe port | [sunstone_nvme.h](../include/sunstone_nvme.h) | [apps/os/nvme.c](../apps/os/nvme.c), on the owner of [apps/os/pcie.c](../apps/os/pcie.c) | `checks/pcie-service.py` | `apps/pcie-check` |
| CSI camera (OV5640 on a camera connector) | [sunstone_csi_camera.h](../include/sunstone_csi_camera.h), with [sunstone_camera.h](../include/sunstone_camera.h) | [apps/os/camera.c](../apps/os/camera.c), with [drivers/camera/ov5640.c](../drivers/camera/ov5640.c) | `checks/camera-service.py` | `apps/camera-capture` |
| Display outputs (mini-HDMI) | [sunstone_display_service.h](../include/sunstone_display_service.h) | [apps/os/display.c](../apps/os/display.c), [apps/os/display-power.c](../apps/os/display-power.c) | `checks/display-service.py` | `apps/display-test` |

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
the same rail, PCK600 and row steps as the G2D service. It then takes a use of DE_SYS (see
[Sharing DE_SYS](#sharing-de_sys)), checks that PERI0's 600 MHz output runs, and brings the block up in the vendor's order: module gate closed and reset asserted, the shared DE_SYS
reset released, the DI reset released, the module clock set to PERI0_600M / 2 = 300 MHz (the device tree's rate), the
bus gate, the module gate. The finish interrupt (INTID 84) is enabled from the open to the close.

A run maps the job's planes for IOMMU master 9 (inputs read-only), cleans the inputs from the CPU caches and cleans and
drops the output's lines, writes every register of the job, and starts the engine. The finish interrupt wakes the
owner, which checks the engine idle and the IOMMU clean, drops the output's lines again and unmaps the planes. The
register values are derived from the fields of the vendor's register description and the values its configuration
code writes. The host check compares them with the words that `drivers/deinterlace/a733_deinterlace.c` generated at
640 x 480; the WEAVE program from that generator ran on the board ([evidence record](evidence/deinterlace-native.jsonl)).
MOTION keeps two motion-flag buffers, read and written in turn from run to run; they are taken at the first MOTION run
and returned at the close.

A run that outlives its bound pulses the engine's own reset. The bound is the manual's rate (4.02 cycles a pixel,
derived from its 500 MHz for 1080p60) at the programmed 300 MHz, times 10, plus 1 ms. The board's one WEAVE run took
0.42 of the rated time. The factor 10 covers memory contention, which no source states and no run has measured, so it
is a choice: about 80% confidence that no load this OS produces reaches it. The 1 ms covers the interrupt's delivery
and the owner's wake. If the engine then reads idle, its planes are unmapped and the next run may go ahead;
if it stays busy, its planes stay mapped and every run is refused until the close, which resets the block before it
detaches the master.

MOTION has not run on the board, and which instant its output shows is not yet measured.

### Sharing DE_SYS

DE_SYS holds DE0, the DI and the G2D, and the HDMI display, the deinterlacer and the G2D services use it at once. What
the three blocks share is power domain 1, the DE bus gates (critical, written by no service) and one reset, DE_SYS_BGR
bit 16 (CCU 0xa74, the register's only field). DE_SYS has no rate of its own: each block's module clock is its own word
(DE 0xa00 at 600 MHz from PLL_DE; DI 0xa20 and G2D 0xa40 at 300 MHz from PERI0), which only its service writes, from
parents leased shared and never retuned. The users therefore never need to agree on a rate.

The clock registry's DE_SYS scope is exclusive, so the users hold it together through
[apps/os/de-sys.c](../apps/os/de-sys.c): the first use takes the lease for all of them and the last returns it. One
mutex serialises the uses; its holder's work is bounded by the registry's own retries, so a waiter has no bound of its
own. The first use brings the subsystem to reset from whatever boot or a failure left: it closes the DE's, the DI's
and the G2D's module and bus gates and asserts the shared reset. The display and the deinterlacer take their use
before they ask for domain 1, so that assertion precedes the domain's power, as the DE images did; the G2D takes its
use after its row's ON answer, as its first CCU write. Each service then releases the shared reset in its own
bring-up and never asserts it; a service that joins writes nothing. The last use's return asserts the reset, after
that service has closed its own gates, as the vendor asserts it for its last consumer. A service that faulted keeps
its use until its close succeeds. `checks/de-sys-users.py` races the gets and puts in host threads.

### PCIe

The root port PCIE0 drives one lane on the COMB1 PHY to the board's sixteen-pin FPC connector (schematic v1.2
sheet 16). An open does the following:

1. It drives PERST# (PD22) low, puts the PHY and the controller in reset with their clocks gated, and brings them up
   in the vendor kernel's order. The PHY sequence uses the internal 100 MHz reference
   (`drivers/pci/a733_pcie_phy_table.c`).
2. It sets up the root complex: one lane, bus 1 below the port, the 96 MiB memory window at `0x22000000`, and a
   target speed of 8 GT/s (`max-link-speed` in the vendor device tree).
3. It releases PERST# 100 ms after the PHY's PLL locks, enables link training, and directs one speed change once the
   link is up.
4. It waits 100 ms after training, then reads the device's identity. A device that answers "not ready" is asked again
   until 1 s after PERST# release. Both times are from the PCIe Base Specification, section 6.6.1.

If the link is not up 1 s after PERST# release, nothing is attached: the open puts the port back in reset and returns
0. A board with nothing on the connector therefore fails the open cleanly, and the boot never depends on the port.

None of these waits has an interrupt to end it, so each checks its condition at doubling intervals from 100 µs.
Each wait therefore ends within twice the time its condition took. The PLL lock and the iATU enable have no specified
time; the 20 ms bound on each is a guess, and `ss_pcie_info().pll_lock_us` records the lock time on every open.

The port checks, and never writes, what it runs on but does not own: the 24 MHz reference, PLL_PERI0 with its 400
and 600 MHz outputs, the SERDES AHB and MBUS gates, power domain 7 with its PCK bus clock, and `CM_PCIE0` (power on,
autonomous control off). Boot leaves all of these on, as the USB2 host also requires. The SERDES clock and reset are
common to every SERDES user. The port adopts them at 100 MHz. After a FEL boot, where nothing has set them, it sets
them under an exclusive lease, as the USB2 host does.

The service writes no rail. The PHY's supplies are DCDC2 (0.8 V) and CLDO5 (1.8 V), which the vendor device tree
marks boot-on and always-on, and BLDO1 (1.8 V), which also powers the PL pins of the PMIC's own bus. The connector's
5 V pins are unswitched. Its power-enable pin, PCIE_PWREN_H on PD23, is not driven, so a carrier that waits for that
pin stays unpowered.

### NVMe

The NVMe service runs on the PCIe port's owner task, because the drive is the port's device. `ss_nvme_open` brings
the port up and checks that the device is an NVMe controller (class 01 08 02). It places BAR0 in the port's memory
window and starts the controller as NVMe Base 2.0 section 3.5.1 describes:

1. It disables the controller and enables it with the admin queues.
2. It identifies the controller and the namespace.
3. It creates one I/O queue pair.

While the drive is open, `ss_pcie_open` refuses. `ss_pcie_close` also closes the drive.

Each command's completion wakes the owner through the drive's INTx. The root port latches the Assert_INTA message
in its SII status, and the SII interrupt (INTID 184) notifies the owner. Only the controller's ready and shutdown
status have no interrupt. Those waits check at doubling intervals, bounded by CAP.TO and RTD3E.

The sizes come from the controller and from how the owner works:

- **Queues.** The owner serves one call at a time and runs one command at a time. A queue of two entries is the
  smallest the specification allows, and it holds that one command. CAP.MQES must allow two entries.
- **Transfer size.** A command moves at most MDTS pages. A longer read or write runs as several commands. Where
  MDTS sets no limit, the service chooses 2 MiB, the most that PRP1 and one PRP list page address.
- **Memory.** The queues, the identify page, the PRP list and a bounce buffer of one command's size are
  non-cacheable memory below 4 GiB, from the OS allocator. The port has no IOMMU and no inbound translation, so the
  drive uses the CPU's physical addresses.

There is no specified bound on a command. The service uses 30 s, the Linux driver's default I/O timeout. A drive
that misses it is treated as hung: the service shuts it down and puts the port in reset.

The close follows NVMe Base 3.5.3:

1. It deletes the I/O submission queue, then its completion queue.
2. It shuts the controller down normally, which commits the drive's volatile write cache. The shutdown wait is
   RTD3E, or at least 5 s (the Linux default).
3. It turns bus mastering off and stops the interrupt.
4. It asserts PERST#.
5. It returns the memory. Only now can the drive no longer write to it.

A namespace whose format carries metadata is refused.

`apps/pcie-check` reads the first eight blocks of namespace 1 and reports their FNV-1a digest. It never writes to
the drive.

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

### Display outputs

The service lists the board's display connectors (`display_ports` in
[drivers/board/orangepi_zero3w.c](../drivers/board/orangepi_zero3w.c)) and drives the mini-HDMI one. HDMI goes from
the display engine's display 1 through TCON TV0 to the HDMI controller and its PHY. The register sequences are the ones
the HDMI and display-engine drivers in `drivers/display` implement, written as straight-line owner code.

- Listing the outputs or reading the modes brings the VO1 blocks up from reset. It then reads the hot-plug line, and for
  the modes the sink's EDID over DDC, and puts the blocks back in reset. A DDC byte read sleeps for its transfer time
  (about 38 bits at 51.5 kHz) before it checks the done bit.
- The modes are the EDID's timings that the service can drive, on an HDMI sink. That is 720p60 only, the one mode the
  standalone HDMI images ran. Its PHY PLL settings are the vendor's table rows for the board's 26 MHz oscillator, which
  give 73.9375 MHz rather than the nominal 74.25 MHz (`ss_display_info().pixel_hz`). Every other mode needs a new PLL
  clock point.
- Setting a mode brings up the display engine first: a use of DE_SYS, PCK domain 1 through the power-domain
  owner, the DE resets and its 600 MHz clock. Then it programs the controller, the PHY and TCON TV0, starts TV0, waits
  the vendor's 50 ms and checks the PHY lock, the link and TV0's underflow flags before it clears the AV mute. The
  layer stays disabled, so the output shows black until the first frame.
- A show is a page flip through the display engine's register command queue. The service writes the layer's
  attributes, pitch and address to a command page, cleans the frame from the CPU caches unless the memory is uncached,
  maps the frame's extent for the DE (IOMMU master 8), and submits the queue while the DE scans a frame. The DE loads
  the queue at the end of that frame. TCON TV0's field interrupt (GIC SPI 57) wakes the owner at each vertical blank,
  where it checks the queue's finish bit; the show returns once it is set.
- Off mutes the controller, stops TV0 and the PHY, stops the DE, waits one frame for its fetches to end, detaches the
  IOMMU master and holds every block in reset with its leases returned. Domain 1 stays on, as it does for G2D.

The VO1 power domain (PCK domain 10) has no OS owner yet: the service reads its status and reports the output
UNAVAILABLE while it is off. The display shares DE_SYS with the G2D and the deinterlacer
([Sharing DE_SYS](#sharing-de_sys)). DSI (no panel is fitted) and DisplayPort (Type-C alternate mode) report UNAVAILABLE.
