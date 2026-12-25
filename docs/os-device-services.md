# Device services and ownership in the OS image

## Device model

The image selects services. An owner controls access to hardware. Applications
use [typed calls](application-guide.md#the-application-uses-a-service-by-calling-it)
to work with a particular port, sensor, disk or job. These identities have
different lifetimes.

| Question | Where to look |
| --- | --- |
| Does the image include the service? | [Service rows](../apps/os/os-services.h) select linked drivers. The USB host also has board tasks. |
| Did boot allow its task to run? | [Boot settings](os-image.md#choosing-device-support) control display, camera, PCIe and deinterlacing. |
| Has the service started? | Core services start at boot. An optional service starts on first use. Closing a device leaves that activation in place. |
| Can I use this device now? | Check the class API. A [CSI open](../include/sunstone_csi_camera.h) can succeed with `sensor_id=0`. Check the sensor and stream separately. |
| Is this the same attachment? | Keep the ID from `ss_usb_storage_info` for `ss_usb_storage_read`. A replacement disk gets a new ID even if it reuses the address. `ss_usb_generation` tells waiters to check again. |

[Device reports](designs/system-information.md) read published state without
probing hardware. A task may serve several ports. The [USB host](usb2-host.md)
uses separate tasks for Type-C, port power and transfers.

When adding a driver, identify who serializes access, which resources other
drivers share and when callers can reuse buffers. Reuse the owner queue for
bounded calls. Give independent work a completion token when it must overlap.
Keep shared arbitration with the resource, as for the [display engine reset](#sharing-de_sys).
Add a task only when the work needs independent scheduling or progress.

## The owner pattern

Application tasks and owners share [one EL1 address space](memory-protection.md).
Some owners stay on core 0. G2D, video and other movable owners run in the
[elastic A55 pool](designs/service-placement.md) with interrupts on core 0.
An [owner](../apps/os/device-owner.c) serializes register operations in queue
order. A waiting caller can lend the owner its priority. Earlier requests
still go first.

A synchronous owner call places a request on the calling task's stack and
queues its address with the owner. The caller sleeps until the owner
publishes the result and wakes it. For services that declare an execution
bound, the supervisor accounts for queued work when it checks the caller's
wait. An overdue call remains outstanding until completion. Its supervision
bound neither cancels the request nor releases its arguments.

A device transaction can have a separate deadline. An interrupt-driven
transaction sleeps until its completion condition or that deadline.
Controllers also have reset, ready and drain conditions that owners may
check at timed intervals when hardware provides no completion interrupt.
Other service APIs split submission and completion. For example, I2C
returns once a transfer starts and the caller keeps the message buffers
until it collects the result. [I2C interface](../include/sunstone_i2c.h).

Open and close sequences follow each device's reset, power, clock and pin
requirements. Some power domains stay on after close. A device whose drain
or release is uncertain may retain leases or mappings. Consult each
service's result and diagnostic interface before reusing its buffers.
The caller must stay alive until the synchronous owner call returns.

## Services

| Device | Header | Service | Host check | Application |
| --- | --- | --- | --- | --- |
| GPADC0 | [sunstone_adc.h](../include/sunstone_adc.h) | [apps/os/adc.c](../apps/os/adc.c) | `checks/adc-service.py` | `apps/adc-read` |
| SPI (SPI3 on the header) | [sunstone_spi.h](../include/sunstone_spi.h) | [apps/os/spi.c](../apps/os/spi.c) | `checks/spi-service.py` | `apps/spi-loopback` |
| Crypto Engine (hash, HMAC, AES) | [sunstone_ce.h](../include/sunstone_ce.h) | [apps/os/ce.c](../apps/os/ce.c), with [drivers/crypto/a733_ce.c](../drivers/crypto/a733_ce.c) | `checks/ce-app-service.py`, `checks/ce-irq.py`, `checks/a733-ce.py` | `apps/ce-vectors` |
| Fan (PD5, PWM0 channel 5) | [sunstone_pwm.h](../include/sunstone_pwm.h), `SS_PWM_FAN` | [apps/os/hio.c](../apps/os/hio.c), the header PWM class | `checks/hio-service.py` | `apps/fan-pwm` |
| G2D 2D engine | [sunstone_g2d.h](../include/sunstone_g2d.h) | [apps/os/g2d.c](../apps/os/g2d.c) | `checks/os-g2d-operation.py`, `checks/os-g2d-fault-return.py`, `checks/os-g2d-open-wait.py` | `apps/g2d-check` |
| DI301 deinterlacer | [sunstone_deinterlace.h](../include/sunstone_deinterlace.h) | [apps/os/deinterlace.c](../apps/os/deinterlace.c) | `checks/deinterlace-service.py` | `apps/deinterlace-check` |
| PCIe root port and the device behind it | [sunstone_pcie.h](../include/sunstone_pcie.h) | [apps/os/pcie.c](../apps/os/pcie.c) | `checks/pcie-service.py` | `apps/pcie-check` |
| NVMe drive behind the PCIe port | [sunstone_nvme.h](../include/sunstone_nvme.h) | [apps/os/nvme.c](../apps/os/nvme.c), on the owner of [apps/os/pcie.c](../apps/os/pcie.c) | `checks/pcie-service.py` | `apps/pcie-check` |
| CSI camera (OV5640 or OV5647) | [sunstone_csi_camera.h](../include/sunstone_csi_camera.h), with [sunstone_camera.h](../include/sunstone_camera.h) | [apps/os/camera.c](../apps/os/camera.c), with [OV5640](../drivers/camera/ov5640.c) and [OV5647](../drivers/camera/ov5647.c) drivers | `checks/camera-service.py` | `apps/camera-capture` |
| Display outputs (mini-HDMI) | [sunstone_display_service.h](../include/sunstone_display_service.h) | [apps/os/display.c](../apps/os/display.c), [apps/os/display-power.c](../apps/os/display-power.c) | `checks/display-service.py` | `apps/display-test` |

### GPADC0

GPADC0 has seven 12-bit channels on dedicated analog pads. On this board, channels 0 to 3 observe the selection
dividers, channel 4 reaches the display connector, and channels 5 and 6 are not connected
(recorded by the retired standalone GPADC page, `git show 73bc531f8^:docs/adc-application.md`).

`ss_adc_open` starts continuous conversion and waits for every selected channel to produce a result.
`ss_adc_read` copies the latest codes immediately. Use `ss_adc_read_fresh` to wait for a new conversion
on each requested channel. A fresh read discards pending flags and arms the data interrupt only until
the requested channels have reported. It leaves the scan running. The readings can be equal across
calls, and channels are sampled at different times.

The board’s divider pull-ups are at most 10 kΩ with 1% tolerance. A parallel pull-down
can only lower the source resistance, so `adc-read` uses 10.1 kΩ for the unloaded board.
For an external sensor, pass the largest source resistance across the selected inputs. The manual requires it to be
more than 10 RC, with a 6.4 pF sampling capacitor. The sample period is the reset default (50 kHz) unless the
acquisition time needs a longer one. The manual requires the period to exceed TACQ + 13 + 3 cycles.

Auto-calibration, the reference selector and the sample-rate bypass all keep their reset values. These are the values
the old standalone driver required.

The 24 MHz clock GPADC0_24M is shared with the thermal sensor, which gates it on at boot. The service leases that
clock shared and never writes it.

The A733 manual (§18.12.5–8) and the pinned U-Boot `drivers/adc/sunxi_gpadc.c` describe
the data-ready flags. U-Boot delays and checks one channel. The OS waits for interrupts with
a deadline of one full scan plus 10 ms for scheduling and any startup calibration. Timeout
closes the converter and leaves the caller’s buffer untouched.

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

One straight-line device owner on core 0 ([apps/os/ce.c](../apps/os/ce.c), with pure CE v5 descriptor builders and
parent-clock checks in [drivers/crypto/a733_ce.c](../drivers/crypto/a733_ce.c)) drives the non-secure CE bank
(`0x04603000`) through GIC INTID 200. It keeps the OS bring-up TRNG entropy reservoir filled and serves application
hashes, HMACs and AES calls (`ss_ce_hash`, `ss_ce_cipher`) one hardware task at a time over its shared 4 KiB DMA page.

On first use the owner checks static MMIO and DMA-page mappings and the GIC route once, leases the CE clock and parents
(`A733_CLOCK_CE`, `PLL_PERI0`, `REF`, `OSC`, `FABRIC`, `RC16M`), cycles reset and gates if boot left CE enabled, brings
CE up to 400 MHz (`PLL_PERI0_400M`) in the vendor six-step order, and sets `CE_REG_LPC` bit 1 (double-entropy source).
Shared CCU writes (`CCU+0xac0`, `CCU+0xac4`, `CCU+0x5e4` bit 2) go through `os_owner_update`; private CE registers use
plain `os_owner_rd`/`os_owner_wr` without the global register lock.

Application calls split into hardware tasks chained in software:

- Hashes carry intermediate state across compressions of at most 2048 bytes (`A733_CE_HASH_CHUNK`) and append the
  method's padding before the final compression.
- HMAC computes inner and outer hashes over the block-sized key (RFC 2104), pre-hashing keys longer than one block.
- AES runs tasks of at most 1024 bytes (`A733_CE_CIPHER_CHUNK`). CBC continues from the last ciphertext block, CTR
  advances the 128-bit counter across chunks, and DMA key, IV and data lines are scrubbed after every call.

Each task is bounded by `A733_CE_TASK_TIMEOUT_US` (50 ms) and each application call scales its watchdog budget with chunk
count (`os_owner_call_for`). A fault resets and gates the CE block, releases the clock lease, wipes the DMA page and
reservoir, wakes waiting consumers, and fails later calls with `-1` while the rest of the board runs on.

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

MOTION first ran on the board in runs 1797255642790784268-baf0766c and 1797255878073446650-5c806405
(`apps/deinterlace-check`, 640 x 480, a bar moving across a still ramp). The rows of the top field pass unchanged.
In the bottom field's rows:

- Luma is woven where the picture is still, and interpolated from the rows around it within about three rows of the
  moving bar. On a restart (zero motion history) every luma row of the bottom field is interpolated; this fits a
  detector that weaves a pixel only once it has been still in an earlier run, which no source states.
- Chroma is interpolated vertically everywhere, even where nothing moves. That is what the vendor programs for
  one-frame output: `dit_mode_chroma` is set, but `motion_blend_chroma_en` (bit 20) is set only for two-frame output
  (di301.c, the DIT setting), and its film-mode path never weaves chroma ("for safety").

Which instant the moving bar shows is not yet measured.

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

1. It reads back DC1SW2 (see the supply note below) and refuses unless it is enabled at 3.3 V. It drives PERST# (PD22) and
   the slot power enable (PD23) low, then turns slot power on. It puts the PHY and the controller in reset with their
   clocks gated, and brings them up in the vendor kernel's order. The PHY sequence uses the internal 100 MHz reference
   (`drivers/pci/a733_pcie_phy_table.c`).
2. It sets up the root complex: one lane, bus 1 below the port, the 96 MiB memory window at `0x22000000`, and a
   target speed of 8 GT/s (`max-link-speed` in the vendor device tree).
3. It releases PERST# 100 ms after both slot power-on and the PHY's PLL lock (PCIe CEM T_PVPERL), enables link training, and directs one speed change once the
   link is up.
4. It waits 100 ms after training, then reads the device's identity. A device that answers "not ready" is asked again
   until 1 s after PERST# release. Both times are from the PCIe Base Specification, section 6.6.1.

If the link stays down for 1 s after PERST# release, the open returns 0 after successful cleanup.
An empty connector and a device that fails to train can give the same result. If a reset or lease release
fails, the owner reports failure and retains its remaining leases until reboot.

None of these waits has an interrupt to end it, so each checks its condition at doubling intervals from 100 µs.
Each wait therefore ends within twice the time its condition took. Two waits have no published bound:

- **PLL lock.** The board measured the lock at 0.3 to 0.75 ms (run 1797256041174670136-b2d50fa6). That fits the
  table's start-up timers counting microseconds, with SSM_BIAS (0x1a) the one-microsecond prescaler of the 26 MHz
  reference: 556 µs. It rules out the earlier estimate of about 23 µs, which read every timer as reference counts. The
  bound is 10 ms, a choice about 13 times the measured upper end; the spread across boards and runs is unmeasured.
  `ss_pcie_info().pll_lock_us` records the lock time on every open.
- **iATU enable.** The bound is the vendor's own, 20 × 1 ms.

The port checks, and never writes, what it runs on but does not own: the 24 MHz reference, PLL_PERI0 with its 400
and 600 MHz outputs, the SERDES AHB and MBUS gates, power domain 7 with its PCK bus clock, and `CM_PCIE0` (power on,
autonomous control off). Boot leaves all of these on, as the USB2 host also requires. The SERDES clock and reset are
common to every SERDES user. The port adopts them at 100 MHz. After a FEL boot, where nothing has set them, it sets
them under an exclusive lease, as the USB2 host does.

The service writes no rail. It reads back the one supply it depends on, and drives the carrier's power enable:

- **VCC-PD.** PERST# and PCIE_PWREN_H are driven from the PD bank. Schematic v1.2 sheet 6 connects VCC-PD, with
  VCC-IO, VCC-PE and VCC-PL, to SWOUT2, the PMIC's SW2 output switched from DCDC1, which the PMIC reads back as DC1SW2.
  The SoC's bank detector (`GPIO_POW_VAL`, `0x02000048` bits 7:6) reports the PD bank at 3.3 V before every recorded
  board run ([header logic level](board-wiring.md#the-40-pin-header-uses-33-v-logic)). The open requires DC1SW2
  enabled at 3.3 V and holds it under a shared lease while the port is open; the microSD platform holds the same
  output shared. The power-sequence summary on sheet 2, which lists VCC-PD under BLDO2, and the vendor device tree's
  `pcie1v8` name for BLDO1 (`sun60i-a733-orangepi-zero3w.dts` line 1798) do not describe this bank's supply.
- **PHY supplies.** The COMB1 PHY's pins are on VDD-SYS (DCDC2), which the whole system runs on.
- **Slot power.** The connector's 5 V pins are unswitched. Its pin 13, PCIE_PWREN_H, comes from PD23 (sheets 9 and
  16), and the port drives it high as the slot power enable. It goes low after PERST# at close. The carrier's ramp
  after the enable is unknown, and is assumed to fit inside the 100 ms before PERST# rises.

### NVMe

The NVMe service runs on the PCIe port's owner task, because the drive is the port's device. `ss_nvme_open` brings
the port up and checks that the device is an NVMe controller (class 01 08 02). It places BAR0 in the port's memory
window and starts the controller as NVMe Base 2.0 section 3.5.1 describes:

1. It enables memory decoding and checks the PCI command register before reading the controller
   capabilities. It disables the controller and programs the admin queues. Only then does it enable
   bus mastering and check the grant before starting the controller.
2. It identifies the controller and the namespace.
3. It creates one I/O queue pair.

While the drive is open, `ss_pcie_open` refuses. `ss_pcie_close` also closes the drive.

Each command's completion wakes the owner through the drive's INTx. The root port latches the Assert_INTA message
in its SII status, and the SII interrupt (INTID 184) notifies the owner. Only the controller's ready and shutdown
status have no interrupt. Those waits check at doubling intervals:

- **Ready.** CAP.TO bounds disable. For enable the service takes the larger of CAP.TO and
  CRTO.CRWMT on revision 2.0 or later (NVMe Base 2.0e Figures 38 and 64). It allows up to 255 units
  of 500 ms per transition, the maximum covered by the owner's ready budget. A drive reporting
  a longer wait is refused before the driver requests bus mastering or allocates queues.
- **Shutdown.** The wait is RTD3E, or 1 s when the drive reports 0 (section 3.6).

The sizes come from the controller and from how the owner works:

- **Queues.** The owner serves one call at a time and runs one command at a time. A queue of two entries is the
  smallest the specification allows, and it holds that one command. CAP.MQES must allow two entries.
- **Transfer size.** A command moves at most MDTS pages. A longer read or write runs as several commands. The
  service does not chain PRP lists, so a command also moves at most what PRP1 and one list page address: 513 pages.
  That second limit applies only to a controller whose MDTS is 0 (no limit) or above 9.
- **Memory.** The queues, the identify page, the PRP list and a bounce buffer of one command's size are
  non-cacheable memory below 4 GiB, from the OS allocator. The port has no IOMMU and no inbound translation, so the
  drive uses the CPU's physical addresses.

The NVMe Base Specification gives the host no command timeout. The OCP Datacenter NVMe SSD Specification v2.5,
section 4.7, bounds a command at queue depth 1, which is how this service runs every command:

- an admin command, 10 s (CTO-1);
- an I/O command, 8 s (CTO-3).

A drive that misses its bound is treated as hung: the service shuts it down and puts the port in reset. A client
drive that was not built to the OCP specification may legitimately take longer than these bounds.

The close follows NVMe Base 3.5.3:

1. It deletes the I/O submission queue, then its completion queue.
2. It shuts the controller down normally, which commits the drive's volatile write cache. The wait is RTD3E, or 1 s
   when the drive reports 0 (NVMe Base 2.0e section 3.6).
3. It turns bus mastering off and stops the interrupt.
4. It asserts PERST# and turns slot power off.
5. It returns the DMA buffers only if the port closes successfully. A failed
   port close leaves them reserved for the rest of the boot.

A namespace whose format carries metadata is refused.

By default, `apps/pcie-check` reports the link and endpoint identity without enabling endpoint bus mastering.
Supply a regular file named `nvme-read` under `/input` to request a read of up to eight blocks from namespace 1.
The probe reports their FNV-1a digest and never writes to the drive. A requested read fails if the device is
absent, disappears on reopen or fails to supply the data.

### CSI camera

The board has two MIPI CSI-2 camera connectors. Connector 0 uses CSI port 0
and TWI11. Connector 1 uses port 1 and TWI9. Both provide two data lanes, a
24 MHz sensor clock and a power-down (PWDN) line. The connectors have no
sensor reset line. [Board description](../drivers/board/orangepi_zero3w.c).

`ss_csi_camera_open` identifies the chip on the connector's sensor bus and
returns the shared camera operations to enumerate, start, acquire, release and
stop. One connector is open at a time. An unanswered initial address or
an unknown chip ID lets discovery continue. If no supported sensor
responds, open succeeds with sensor ID zero and start reports a sensor
bus fault. A timeout or a failed transfer after the sensor acknowledges
its address stops discovery. Open returns `-1` and
`ss_csi_camera_info` reports the first bus fault. The native
USB webcam uses its own `ss_usb_camera_*` entry points.
[CSI interface](../include/sunstone_csi_camera.h),
[USB application API](../include/sunstone_app.h).

Both CSI routes use the port's PHY, packet port, parser, ISP1 pass-through
and capture DMA0. The OV5640 sends YUV422 through VIPP0 at unity and delivers
NV16. The luminance and interleaved Cb/Cr planes each use one byte per
pixel and a stride of one frame width. The OV5647 sends RAW10 and delivers
BGGR Bayer frames up to 2592 × 1944 with VIPP0 disabled. At open, supply
the [OV5647 clock](camera.md) in Hz for nominal frame timing. Each pixel occupies the low
10 bits of a little-endian 16-bit word in one plane with a stride of twice
the width in bytes. Live ISP0 demosaic and sensor tuning remain open.
The host fixture exercises both sensors and formats.
[Camera service check](../checks/camera-service.c).

An open does the following:

1. It asks the power-domain owner to turn the VI power domain (PCK600 domain 0) on through the camera's row, as
   the deinterlacer does for domain 1. The owner keeps domain 0 on once it is on.
2. It takes the clock lease: VI, PLL_VIDEO0 and the connector's I2C controller, all exclusive. No other service
   leases PLL_VIDEO0, so the camera may retune it. It then opens the VI bus master gates if boot left them shut.
3. It gates the module clocks and asserts the CSI and VIDEO_IN resets, whatever state boot left.
4. It brings PLL_VIDEO0 to 324 MHz on its 4X output, unless it already runs there.
5. It leases the pins: the ten CSI lane pins, the sensor clock pin, PWDN as an output driven to power-down, and the
   I2C pair.
6. It releases the resets and runs the CSI and ISP clocks from PLL_VIDEO0 4X, undivided (324 MHz, the board device
   tree's rate).
7. It opens the path's clocks in the camera's own clock controller, CSIC CCU.
8. It sets up and calibrates the shared analog PHY.
9. It brings up the I2C controller with its interrupt, then starts the 24 MHz sensor clock.

The CSIC CCU at `0x05800000` sits behind the module clocks and gates each camera block separately: the combo PHY with
its packet ports, each parser, the ISP, POST0 with VIPP0, and capture DMA0. Its enables reset to 0, and a block whose
enable is closed ignores writes. A board run showed this before the service opened them (run
1797258089982367490-ac76fdea): the domain, PLL and module clocks came up, but the first write to the analog PHY's TOP
word read back 0. The vendor VIN driver opens these enables at pipeline power-on, 100 µs after the module clocks and
before it touches any block (`vin.c`, `vin_md_set_power`, `vin_ccu_clk_gating_en` and `vin_subdev_ccu_en`). The service
follows that order for its route: the gating registers in effect, POST0, the combo clock, the port's parser, the ISP
clock and bridge bits the vendor sets for this board's kernel configuration and for ISP device 4, then VIPP0 and BK0
(DMA0). It reads back each enable, and a close clears them in reverse order before it asserts the resets. The vendor
also enables the other two parsers and POST1; the route uses none of them, so the service leaves them closed. Two of the
ISP bits the vendor sets are reserved in the manual; the service sets them too but does not read them back. The comment
above `ccu_open` in `apps/os/camera.c` gives the derivation. The host check models the gating, so a service without
these enables fails there as it did on the board.

A start does the following:

1. It acquires four application-readable frame slots, or two if space is
   scarce, and maps them for the camera's IOMMU master. The NV16 route also uses a parameter page.
2. It powers the sensor, checks its identity and configures its mode.
3. It programs the format-specific route and DMA0, enables the DMA interrupt,
   then programs the receiver and enables its packet port last.
4. It turns the sensor's stream on.

The DMA interrupt runs the frame ring. Each frame start latches the slot address
programmed before it, and the handler programs a free slot for the following frame. At frame done the slot is ready
for the application. When the application holds every other slot, the DMA rewrites the slot it has and that frame is
counted as dropped. A held frame remains valid until release or stop. The CSI
implementation has one waiting reader per stream. `next` can wait for a
frame until its absolute timer deadline, in addition to waiting for its
queued owner calls. Release and stop use service-internal bounds.
A second `next` fails while a reader waits. Stop wakes the reader and its
pending `next` fails even if another task has already restarted capture.
Finish reading held frames before stop. Frame numbers restart at one,
and the driver rejects release tokens from earlier streams.

A stop disables DMA, the active path and the receiver while the sensor still
streams. For NV16 this lets VIPP0's capture-off reach a frame boundary. The
service then stops the sensor and asserts PWDN. It checks DMA idle and
detaches the IOMMU master before permitting frame memory to return to the
allocator. A failed idle check or detach retains the frame memory. [CAM1](status/camera-isp.md)
captures and switches modes on the board. Independent confirmation of
DMA retirement after a fault remains open.

The receiver's settle count is derived from the D-PHY specification rather than measured. The PHY ignores the data
lanes for a settle window that the specification bounds at 85 ns + 6 UI to 145 ns + 10 UI; the vendor driver counts that
window in CSI top-clock cycles. The service takes the middle of the window, 115 ns + 8 UI, at the mode's link rate:
43 cycles for the 640 × 480 OV5640 mode. The deskew codes are the vendor
source's defaults, 2 on port 0 and 7 on port 1. Both defaults need a board run.

The 324 MHz comes from the board device tree, which gives the CSI top and ISP clocks 324000000 Hz and parents both on
PLL_VIDEO0's 4X output. With the 24 MHz reference, the 4X output is 24 MHz × N ÷ P0, and the vendor clock driver keeps
the PLL's VCO (24 MHz × N) between 1272 and 2520 MHz. N = 54 with P0 = 4 (VCO 1296 MHz) and N = 81 with P0 = 6
(VCO 1944 MHz) meet both. The service uses the first, on which the retired standalone camera image ran the board. The PLL
comes up in the manual's order: outputs gated, factors, enable, lock enable, then three LOCK reads in a row 3 µs apart
and 20 µs before the output opens. The manual gives no lock time. The wait allows the vendor kernel's 100 reads, a
few hundred microseconds; if the lock never comes, the open fails and the PLL is turned off again. A close turns the
PLL off.

The service itself writes no rail or power-domain register. If the owner refuses the domain, the open fails and
`ss_csi_camera_info` gives the stage. The connector's 3.3 V supply (`VCC_3V3_CSI`) has no regulator in
the board device tree, and the service neither checks nor switches it.

### Display outputs

The service lists the board's display connectors (`display_ports` in
[drivers/board/orangepi_zero3w.c](../drivers/board/orangepi_zero3w.c)) and drives the mini-HDMI one. HDMI goes from
the display engine's display 1 through TCON TV0 to the HDMI controller and its PHY. The register sequences are the ones
the HDMI and display-engine drivers in `drivers/display` implement, written as straight-line owner code.

- Each bring-up first leases DCDC2 and CLDO2 and reads CLDO2 (VCC18-HDMI, the PHY's 1.8 V IO supply) from the PMIC:
  it must be enabled at 1.8 V. The datasheet leaves its minimum and maximum TBD, and CLDO2 steps by 100 mV, so 1.8 V is
  the only code within any tighter tolerance. The first bring-up then turns PCK domain 10 (VO1) on through the
  service's row on the power-domain owner, before any VO1 register; the domain stays on, as domain 1 does for G2D.
- With scanout off, listing outputs and reading modes bring the VO1 blocks up
  from reset, sample the hot-plug line and return the blocks to reset. Reading
  modes also reads the sink's EDID over DDC. Each byte takes about 38 bit times
  at 51.5 kHz before the first completion check.
- During scanout, listing outputs, reading modes and submitting frames sample
  the hot-plug line. While it stays high, mode queries reuse the EDID from
  mode setup. A low sample clears the saved modes and triggers shutdown.
  After reconnecting, set a mode again to validate the new sink's EDID.
  A disconnect between samples can go undetected.
- The bring-up opens the VO1 top and TCON TV0 first. The top then routes TCON TV0's clock to the HDMI controller, and
  only after that does the bring-up release the controller's resets and open its clocks. This is the vendor's order
  (u-boot `__sunxi_hdmi_init_resource`). Without the routing, the controller's first register access stalls the bus
  until the watchdog resets the board (run 1797258793203367683-e443d16a). With it, the controller answers (run
  1797259092521154405-97b538b4).
- The service accepts HDMI sinks advertising 720p at 50 or 60 Hz or 1080p at
  24, 25, 30, 50 or 60 Hz. Each timing must match the CTA table and fit the
  sink's reported maximum TMDS clock. With the board's 26 MHz oscillator,
  the vendor PLL settings produce 73.9375 and 147.875 MHz for the nominal
  74.25 and 148.5 MHz clocks. `ss_display_info().pixel_hz` reports the
  calculated rate.
- Setting a mode brings up the display engine first: a use of DE_SYS, PCK domain 1 through the power-domain
  owner, the DE resets and its 600 MHz clock. Then it programs the controller, the PHY and TCON TV0, starts TV0, waits
  the vendor's 50 ms and checks the PHY lock, the link and TV0's underflow flags before it clears the AV mute. The
  layer stays disabled, so the output shows black until the first frame.
- A show is a page flip through the display engine's register command queue. The service writes the layer's
  attributes, pitch and address to a command page, cleans the frame from the CPU caches unless the memory is uncached,
  maps the frame's extent for the DE (IOMMU master 8), and submits the queue while the DE scans a frame. The DE loads
  the queue at the end of that frame. TCON TV0's field interrupt (GIC SPI 57) counts vertical blanks.
  It wakes the owner only during a flip or layer disable. The owner checks the finish bit and layer settings.
  If shutdown is waiting for HDMI audio, the DMA task signals the sampler's return even when fields stop.
  A timeout or layer mismatch blocks subsequent flips. Keep every submitted
  frame immutable through successful shutdown.
- Off disables a connected output's active layer through the same queue
  and waits for a later DE frame end. An unresolved flip or unplug skips
  this step. If timing stops, the owner records the timeout and continues
  shutdown. It mutes the controller, stops TV0 and the PHY, stops the DE
  and waits one frame interval. It verifies the DE reset and detaches the IOMMU master
  before releasing the mapped allocations. Domain 1 stays on, as it does for
  G2D. If shutdown fails, `ss_display_off` returns -1. Check `ss_display_info`
  for the first fault and retry off before reusing submitted frames.

If CLDO2 is out of range or the domain-10 row is refused, the output reports UNAVAILABLE. The display shares DE_SYS
with the G2D and the deinterlacer ([Sharing DE_SYS](#sharing-de_sys)). For LCD and TYPEC24,
`ss_display_info.fault_detail` identifies the missing prerequisite from
`enum ss_display_blocker`. No LCD panel is selected. With a board-selected
panel, `ss_display_modes` lists timings that pass the DSI clock, packet
and LCD controller checks. LCD stays unavailable until the OS can sequence
the panel and supply pixels. TYPEC24 reports disconnected only when the
Type-C provider publishes a fresh low hot-plug signal. A high signal still
requires ownership of the shared PHY, link training and a pixel source.
The default USB profile skips the query. The host fixture covers 720p60 and 1080p60
scanout. The board run that reached the HDMI controller establishes
register access. Visible sink output, flip timing and scanout retirement
still need board evidence. [Display status](status/display-g2d.md#display-outputs).
