# Device services and ownership in the OS image

## Device model

Each OS image chooses which drivers are linked, an owner task serializes
hardware access for each controller, and applications call
[typed C APIs](application-guide.md#the-application-uses-a-service-by-calling-it)
to address a specific port, sensor, disk, or accelerator job. Those five
layers have independent lifetimes.

| Question | Where to look |
| --- | --- |
| Does the image include the service? | [Service rows](../apps/os/os-services.h) select linked drivers. The USB host also uses dedicated board tasks. |
| Did boot allow its task to run? | [Boot settings](os-image.md#choosing-device-support) control display, camera, PCIe, and deinterlacing at boot time. |
| Has the service started? | Core services start during boot. Optional services start on first use, and closing a device leaves service activation in place. |
| Can I use this device now? | Check the class API. A [Camera Serial Interface (CSI) open](../include/sunstone_csi_camera.h) can succeed with `sensor_id = 0` when no sensor answers, so check the sensor and stream separately. |
| Is this the same attachment? | Pass the unit ID returned by `ss_usb_storage_info()` to `ss_usb_storage_read()`. A replacement disk receives a new ID even if it reuses the USB address. `ss_usb_generation()` signals waiters to recheck. |

[Device reports](designs/system-information.md) read published state without
probing hardware. One owner task can serve several ports, while the
[USB host](usb2-host.md) splits Type-C negotiation, port power, and USB2
transfers across dedicated tasks.

When adding a driver, determine which task serializes register access,
which hardware blocks other drivers share, and when callers may safely
reuse buffers. Reuse the generic owner queue (`apps/os/device-owner.c`) for
bounded synchronous calls, assign completion tokens when operations must
overlap, and keep shared arbitration with the shared resource (as in
[Sharing DE_SYS](#sharing-de_sys)). Add a separate task only when hardware
requires independent scheduling or progress.

## The owner pattern

Application tasks and device owners run in
[one Exception Level 1 (EL1) address space](memory-protection.md). Some
owners stay pinned to core 0, while 2D graphics accelerator (G2D), video,
and other movable owners run on the
[elastic Cortex-A55 pool](designs/service-placement.md) with their
interrupts routed to core 0. An [owner](../apps/os/device-owner.c) serves
queued requests in first-in, first-out (FIFO) order. A higher-priority
caller waiting on an owner lends its priority to the owner until the call
returns, while earlier queued requests still complete first.

A synchronous owner call places its request struct on the calling task's
stack, appends the pointer to the owner's queue, and sleeps until the owner
publishes the result and wakes it. For services declaring an execution
bound, the supervisor accounts for requests already ahead in the queue when
certifying the caller's wait. An overdue call remains active until the
owner finishes it. Exceeding the supervision bound neither cancels the
hardware request nor releases the caller's stack arguments, so the calling
task must stay alive until the call returns.

Hardware operations often carry their own internal deadlines. Interrupt-driven
transactions sleep until completion or timeout, whereas reset, ready, and
drain waits without hardware interrupts check status registers at timed
intervals. Some APIs separate submission from completion. For example,
Inter-Integrated Circuit ([I2C](../include/sunstone_i2c.h)) returns once a
transfer starts, and the caller keeps its buffers untouched until
collecting the result.

Open and close paths follow each block's reset, power-domain, clock, and
pin sequence. Several power domains remain powered after close. Whenever
hardware drain or release is uncertain, the driver retains memory leases
and mappings rather than risking active direct memory access (DMA) into
reused RAM. Always inspect the service's status and fault readout before
reusing buffers after an error.

## Services

| Device | Header | Service | Host check | Application |
| --- | --- | --- | --- | --- |
| General-Purpose Analog-to-Digital Converter 0 (GPADC0) | [sunstone_adc.h](../include/sunstone_adc.h) | [apps/os/adc.c](../apps/os/adc.c) | `checks/adc-service.py` | `apps/adc-read` |
| Serial Peripheral Interface (SPI3 on the header) | [sunstone_spi.h](../include/sunstone_spi.h) | [apps/os/spi.c](../apps/os/spi.c) | `checks/spi-service.py` | `apps/spi-loopback` |
| Crypto Engine (hash, HMAC, AES) | [sunstone_ce.h](../include/sunstone_ce.h) | [apps/os/ce.c](../apps/os/ce.c), with [drivers/crypto/a733_ce.c](../drivers/crypto/a733_ce.c) | `checks/ce-app-service.py`, `checks/ce-irq.py`, `checks/a733-ce.py` | `apps/ce-vectors` |
| Fan (PD5, PWM0 channel 5) | [sunstone_pwm.h](../include/sunstone_pwm.h), `SS_PWM_FAN` | [apps/os/hio.c](../apps/os/hio.c), the header PWM class | `checks/hio-service.py` | `apps/fan-pwm` |
| G2D 2D engine | [sunstone_g2d.h](../include/sunstone_g2d.h) | [apps/os/g2d.c](../apps/os/g2d.c) | `checks/os-g2d-operation.py`, `checks/os-g2d-fault-return.py`, `checks/os-g2d-open-wait.py` | `apps/g2d-check` |
| DI301 deinterlacer | [sunstone_deinterlace.h](../include/sunstone_deinterlace.h) | [apps/os/deinterlace.c](../apps/os/deinterlace.c) | `checks/deinterlace-service.py` | `apps/deinterlace-check` |
| Peripheral Component Interconnect Express (PCIe) root port | [sunstone_pcie.h](../include/sunstone_pcie.h) | [apps/os/pcie.c](../apps/os/pcie.c) | `checks/pcie-service.py` | `apps/pcie-check` |
| Non-Volatile Memory Express (NVMe) drive behind PCIe | [sunstone_nvme.h](../include/sunstone_nvme.h) | [apps/os/nvme.c](../apps/os/nvme.c), on the owner of [apps/os/pcie.c](../apps/os/pcie.c) | `checks/pcie-service.py` | `apps/pcie-check` |
| CSI camera (OV5640 or OV5647) | [sunstone_csi_camera.h](../include/sunstone_csi_camera.h), with [sunstone_camera.h](../include/sunstone_camera.h) | [apps/os/camera.c](../apps/os/camera.c), with [OV5640](../drivers/camera/ov5640.c) and [OV5647](../drivers/camera/ov5647.c) drivers | `checks/camera-service.py` | `apps/camera-capture` |
| Display outputs (mini-HDMI) | [sunstone_display_service.h](../include/sunstone_display_service.h) | [apps/os/display.c](../apps/os/display.c), [apps/os/display-power.c](../apps/os/display-power.c) | `checks/display-service.py` | `apps/display-test` |

### GPADC0

GPADC0 provides seven 12-bit analog channels on dedicated pads. On the
Orange Pi Zero 3W, channels 0 through 3 monitor onboard resistor dividers,
channel 4 reaches the display connector, and channels 5 and 6 are
unconnected (originally recorded at `git show 73bc531f8^:docs/adc-application.md`).

`ss_adc_open()` starts continuous scanning and waits for every selected
channel to produce a first sample. `ss_adc_read()` returns the latest codes
immediately. `ss_adc_read_fresh()` clears pending flags and enables the
data-ready interrupt until every requested channel completes a new
conversion, leaving the continuous scan running. Consecutive reads may
return equal values, and channels sample sequentially rather than at the
same instant.

The board's pull-up dividers have at most 10 kΩ resistance with 1%
tolerance, and any parallel pull-down only lowers source impedance, so
`adc-read` passes 10.1 kΩ for unloaded pins. With external analog sensors,
pass the highest source resistance among selected inputs. The A733 manual
requires acquisition time `TACQ > 10 RC` with a 6.4 pF sampling capacitor,
and a scan period exceeding `TACQ + 13 + 3` cycles (keeping the 50 kHz
reset default unless a longer `TACQ` requires a slower rate).

Auto-calibration, reference selection, and sample-rate bypass remain at
their hardware reset values. The 24 MHz clock `GPADC0_24M` is shared with
the thermal sensor (which enables it at boot), so the ADC service leases
that clock shared without modifying it.

The A733 manual (§18.12.5–8) and pinned U-Boot `drivers/adc/sunxi_gpadc.c`
describe the data-ready status bits. Rather than busy-waiting on one
channel like U-Boot, SunstoneOS sleeps on the GPADC0 interrupt (Generic
Interrupt Controller, GIC, SPI 38) with a timeout of one full scan plus
10 ms for scheduling and startup calibration. A timeout closes the
converter and leaves the caller's output buffer unmodified.

### SPI

One SPI controller reaches the 40-pin header, SPI3 on pins PE0 through PE4
using pin function 5 (Orange Pi Zero 3W user manual V1.0 section 3.16.3,
recorded in `struct sunstone_spi_route`).

Opening SPI3 performs six steps.

1. Acquire clock leases for the 24 MHz oscillator and exclusive SPI3.
2. Assert controller reset with the bus gate closed.
3. Program the module clock dividers `M` and `N` computed by `a733_spi_plan`.
4. Release reset and open the bus gate.
5. Run the SPI controller soft reset and configuration (`drivers/spi/a733_spi.c`).
6. Lease the header pins and enable GIC SPI 27 (INTID 59).

Transfers run under interrupts with both transmit and receive FIFO
watermarks set to half of the 64-byte FIFOs. Each interrupt moves up to
32 bytes in each direction and re-enables only the interrupt sources still
needed. When the transfer finishes, the handler masks controller interrupts
and wakes the owner task to complete chip-select release.

At 24 MHz, 32 bytes shift in 10.7 µs, so the interrupt handler must run
within that window to avoid a receive FIFO overrun. Any overrun fails the
transfer cleanly instead of dropping bytes silently. Multi-kilobyte
transfers at peak clock belong on DMA, which this driver does not yet use.
A transfer exceeding the caller's timeout resets the controller and
requires reopening the port.

Pins shared with other header buses belong to whichever class opens first.
I2C2 and I2C3 share PE1 through PE4, and UART6 shares PE0 and PE1.

### Crypto Engine

One core-0 device owner ([apps/os/ce.c](../apps/os/ce.c)), built over pure
CE v5 descriptor builders and clock checks in
[drivers/crypto/a733_ce.c](../drivers/crypto/a733_ce.c), controls the
non-secure Crypto Engine bank (`0x04603000`) on GIC INTID 200. It keeps the
bring-up True Random Number Generator (TRNG) reservoir filled and serves
application hash, Hash-based Message Authentication Code (HMAC), and
Advanced Encryption Standard (AES) requests (`ss_ce_hash()`,
`ss_ce_cipher()`) one hardware task at a time through a shared 4 KiB DMA
page.

On first use, the owner verifies static memory-mapped I/O (MMIO) and DMA
page mappings and the GIC route once, leases `A733_CLOCK_CE` and its
parents (`PLL_PERI0`, `REF`, `OSC`, `FABRIC`, `RC16M`), resets and gates
the block if boot left it enabled, brings CE to 400 MHz (`PLL_PERI0_400M`)
in the vendor six-step order, and sets `CE_REG_LPC` bit 1 (double-entropy
source). Shared Clock Control Unit (CCU) writes (`CCU+0xac0`, `CCU+0xac4`,
`CCU+0x5e4` bit 2) go through `os_owner_update()`, while private CE
registers use `os_owner_rd()` and `os_owner_wr()` without taking the global
register lock.

Application operations chain bounded hardware tasks in software.

- Hashes stream intermediate state in chunks up to 2,048 bytes
  (`A733_CE_HASH_CHUNK`) and append standard padding on the final block.
- HMAC computes inner and outer hashes per RFC 2104, pre-hashing keys
  longer than one block.
- AES processes chunks up to 1,024 bytes (`A733_CE_CIPHER_CHUNK`). Cipher
  Block Chaining (CBC) carries the last ciphertext block across chunks,
  Counter (CTR) mode increments the 128-bit counter, and every call scrubs
  key, initialization vector (IV), and payload lines in the DMA page before
  returning.

Each hardware task has a 50 ms timeout (`A733_CE_TASK_TIMEOUT_US`), and
multi-chunk calls scale their supervision budget with chunk count
(`os_owner_call_for()`). On a fault, the owner resets and gates CE,
releases its clock lease, wipes the DMA page and entropy reservoir, wakes
waiters, and fails subsequent calls with `-1` while the rest of the OS
keeps running. TRNG bytes are withheld from applications because the
hardware entropy source is not yet qualified
([radio-entropy.md](radio-entropy.md)).

### DI301 deinterlacer

The DI301 engine (A733 manual §14.4) converts two fields of an interlaced
NV12 image in RAM into one progressive NV12 frame using either field
weaving (`WEAVE`) or motion-adaptive interpolation (`MOTION`). Supported
dimensions run from 32 × 32 to 2048 × 1280 pixels in multiples of 4, with
fields stored either as alternating rows in one buffer or as two separate
buffers.

DI301 sits in Power Control Kit 600 (PCK600) power domain 1 (`DE_SYS`)
alongside G2D and the display engine. Opening DI301 powers domain 1 via
`os_owner_domain_on()` ([apps/os/device-owner.c](../apps/os/device-owner.c)),
takes a shared use of `DE_SYS` ([Sharing DE_SYS](#sharing-de_sys)), checks
that `PLL_PERI0` 600 MHz is active, and brings the block up in vendor
order (module gate closed and reset asserted, shared `DE_SYS` reset
released, DI reset released, module clock set to `PERI0_600M / 2 = 300 MHz`,
bus gate opened, module gate opened). The completion interrupt (INTID 84)
stays enabled from open to close.

Each job maps its image planes through input-output memory management unit
(IOMMU) master 9 (with inputs mapped read-only), cleans input cache lines,
cleans and invalidates output cache lines, writes the job registers, and
starts the engine. On completion interrupt, the owner verifies that DI301
is idle and the IOMMU reported no fault, invalidates output cache lines
again, and unmaps the planes. Register encodings follow the vendor driver
and match `drivers/deinterlace/a733_deinterlace.c` at 640 × 480 in host
checks, and board WEAVE evidence is recorded in
[deinterlace-native.jsonl](evidence/deinterlace-native.jsonl). `MOTION`
allocates two alternating motion-flag buffers on the first motion job and
releases them at close.

If a job outlives its timeout, the owner pulses DI301 reset. The timeout is
derived from the manual's 4.02 cycles per pixel (500 MHz for 1080p60) at
the programmed 300 MHz clock, multiplied by 10 to allow for unmeasured
memory contention, plus 1 ms for interrupt and wake overhead (the board's
WEAVE run took 0.42 of rated time). If the engine returns to idle after
reset, planes are unmapped and further jobs may run. If it stays busy,
planes remain mapped and subsequent jobs are refused until close resets the
block before detaching IOMMU master 9.

`MOTION` mode ran on the board in runs `1797255642790784268-baf0766c` and
`1797255878073446650-5c806405` (`apps/deinterlace-check`, 640 × 480 moving
bar across a still ramp). Top-field rows pass unchanged, while bottom-field
rows exhibit two behaviors.

- Luma is woven in static regions and interpolated within roughly three
  rows of the moving bar. After a restart with zeroed motion history, every
  bottom-field luma row interpolates, consistent with a detector that
  weaves only pixels confirmed still on a prior pass.
- Chroma is interpolated vertically everywhere, matching the vendor's
  single-frame setting (`dit_mode_chroma` enabled, `motion_blend_chroma_en`
  bit 20 set only for two-frame output in `di301.c`).

The exact temporal phase represented by the moving bar has not yet been
measured.

### Sharing DE_SYS

Display Engine 0 (DE0), DI301, and G2D share power domain 1, critical DE
bus gates (left untouched by services), and one reset bit (`DE_SYS_BGR` bit
16 at CCU `0xa74`). Each engine has its own module clock register (`0xa00`
at 600 MHz from `PLL_DE` for DE, `0xa20` and `0xa40` at 300 MHz from
`PLL_PERI0` for DI and G2D) driven from shared, never-retuned parents, so
consumers never conflict on clock rate.

Because the clock registry treats `DE_SYS` as an exclusive lease,
[apps/os/de-sys.c](../apps/os/de-sys.c) reference-counts the lease behind
one mutex. The first user takes the lease and puts all three blocks into a
known reset state by closing DE, DI, and G2D module and bus gates and
asserting the shared reset. Display and DI301 acquire `DE_SYS` before
powering domain 1, whereas G2D acquires it after domain 1 turns on as its
first CCU write. Each block releases the shared reset during its own
bring-up and never re-asserts it while active. A joining user writes
nothing. When the last user closes its gates and releases `DE_SYS`, the
helper re-asserts the shared reset. A faulted service holds its reference
until close succeeds. `checks/de-sys-users.py` tests concurrent acquire and
release across host threads.

### PCIe

Root port PCIE0 drives one PCIe lane on the COMB1 physical layer (PHY) to
the board's 16-pin flexible printed circuit (FPC) connector (schematic V1.2
sheet 16). Opening PCIe performs four steps.

1. Read back `DC1SW2` from the power management integrated circuit (PMIC)
   and refuse unless it is enabled at 3.3 V. Drive `PERST#` (PD22) and slot
   power enable (PD23) low, then enable slot power. Hold PHY and controller
   in reset with clocks gated, then bring them up in vendor order using the
   internal 100 MHz reference (`drivers/pci/a733_pcie_phy_table.c`).
2. Configure the root complex for one lane, bus 1 behind the port, a 96 MiB
   memory window at `0x22000000`, and a target link speed of 8 GT/s.
3. Release `PERST#` 100 ms after both slot power-on and PHY phase-locked
   loop (PLL) lock (PCIe `T_PVPERL`), start link training, and trigger one
   speed change once the link comes up.
4. Wait 100 ms after link-up and read endpoint identity, retrying
   configuration-request retry status responses up to 1 s after `PERST#`
   release (PCIe Base Specification §6.6.1).

If no link trains within 1 s after `PERST#` release, `ss_pcie_open()`
cleans up and returns `0` (an empty connector and a non-training card look
identical). If cleanup fails to reset or release leases, the owner reports
an error and retains remaining leases until reboot.

Because PCIe startup status bits have no completion interrupts, each wait
polls at doubling intervals starting at 100 µs (finishing within twice the
actual hardware time). Two internal timeouts have no datasheet bound.

- **PHY PLL lock** measured 0.3 to 0.75 ms on the board (run
  `1797256041174670136-b2d50fa6`), matching microsecond startup timers
  prescaled from 26 MHz (`556 µs`). The driver uses a 10 ms bound and
  records `ss_pcie_info().pll_lock_us` on every open.
- **Internal Address Translation Unit (iATU) enable** uses the vendor's
  20 × 1 ms bound.

PCIe verifies without modifying shared resources left enabled by boot (the
24 MHz reference, `PLL_PERI0` 400 and 600 MHz outputs, SERDES AHB and MBUS
gates, power domain 7 with PCK bus clock, and `CM_PCIE0`). It adopts the
shared SERDES clock and reset at 100 MHz, configuring them under an
exclusive lease after a FEL boot where nothing has initialized them.

The driver writes no PMIC rail, checking supplies and driving only the
carrier power-enable pin.

- **VCC-PD.** Schematic V1.2 sheet 6 powers `VCC-PD` (driving `PERST#` and
  `PCIE_PWREN_H`) from `SWOUT2` (`DC1SW2`). `GPIO_POW_VAL` (`0x02000048`
  bits 7:6) confirms 3.3 V before every board run
  ([header logic level](board-wiring.md#the-40-pin-header-uses-33-v-logic)).
  Open requires `DC1SW2` enabled at 3.3 V and holds a shared lease
  alongside microSD (schematic sheet 2's summary table and the vendor DTS
  `pcie1v8` label do not describe this bank).
- **PHY supplies.** COMB1 PHY pins run on `VDD-SYS` (`DCDC2`).
- **Slot power.** The connector's 5 V pins are unswitched, and pin 13
  (`PCIE_PWREN_H`, PD23) is driven high at open and low after `PERST#` at
  close, assuming carrier ramp fits inside the 100 ms `T_PVPERL` delay.

### NVMe

The NVMe driver runs on the PCIe owner task. `ss_nvme_open(namespace_id)`
brings up PCIE0, confirms PCI class `01 08 02`, places Base Address
Register 0 (`BAR0`) inside the 96 MiB window, and initializes the
controller per NVMe Base Specification 2.0 §3.5.1.

1. Enable PCI memory decoding and verify the command register before
   reading controller capabilities. Disable the controller, program the
   admin queues, enable bus mastering and verify the grant, then enable the
   controller.
2. Identify the controller and requested namespace (rejecting namespaces
   formatted with per-block metadata).
3. Create one I/O submission and completion queue pair.

While NVMe is open, `ss_pcie_open()` is refused, and `ss_pcie_close()` also
closes the drive.

Command completions arrive through legacy PCI `INTx`, latched by the root
port's SII interrupt (INTID 184). Only controller ready and shutdown bits
poll at doubling intervals.

- **Ready.** `CAP.TO` bounds disable, and `max(CAP.TO, CRTO.CRWMT)` bounds
  enable on NVMe 2.0 or later (up to 255 units of 500 ms, or 127.5 s). A
  drive advertising a longer ready wait is refused before enabling bus
  mastering or allocating queues.
- **Shutdown.** Bounded by `RTD3E`, or 1 s when the drive reports 0
  (§3.6).

Queue and buffer sizing reflect single-command serialized execution.

- **Queues.** Because the owner serves one request at a time, each queue
  has two entries (the specification minimum), requiring `CAP.MQES >= 1`.
- **Transfer size.** One command transfers at most `MDTS` pages and at most
  513 pages (Physical Region Page `PRP1` plus one 512-entry PRP list page,
  without chaining). Larger `ss_nvme_read()` or `ss_nvme_write()` calls
  split into multiple commands and report consecutive completed blocks in
  `*completed_blocks`.
- **Memory.** Queues, identify buffer, PRP list, and the single-command
  bounce buffer use non-cacheable RAM below 4 GiB from the OS ledger.
  PCIE0 has no IOMMU or inbound address translation, so the drive accesses
  CPU physical addresses directly.

The service applies Open Compute Project (OCP) Datacenter NVMe SSD v2.5
§4.7 queue-depth-1 timeouts of 10 s for admin commands (`CTO-1`) and 8 s
for I/O commands (`CTO-3`). A timed-out drive is shut down and put into
PCIe reset. Consumer drives not built to OCP bounds can legitimately exceed
those limits.

`ss_nvme_close()` follows NVMe Base §3.5.3.

1. Delete the I/O submission queue, then the I/O completion queue.
2. Perform normal controller shutdown to flush volatile write cache
   (bounded by `RTD3E` or 1 s).
3. Disable bus mastering and mask the interrupt.
4. Assert `PERST#` and disable slot power.
5. Release DMA buffers only after PCIe close succeeds, retaining them for
   the rest of the boot if port teardown fails.

By default, `apps/pcie-check` reports link and endpoint identity without
enabling bus mastering. Supplying `/input/nvme-read` requests a read-only
transfer of up to eight blocks from namespace 1 and reports their FNV-1a
digest.

### CSI camera

The board exposes two MIPI CSI-2 camera connectors. Connector 0 uses CSI
port 0 and TWI11, and connector 1 uses CSI port 1 and TWI9. Both route two
data lanes, a 24 MHz sensor clock, and a power-down (`PWDN`) pin, with no
hardware reset pin ([drivers/board/orangepi_zero3w.c](../drivers/board/orangepi_zero3w.c)).

`ss_csi_camera_open()` probes the connector's I2C bus and returns the
shared `sunstone_camera.h` operations (enumerate, start, acquire, release,
stop). Only one connector may be open at a time. An unanswered probe
address or unknown chip ID lets discovery continue, returning success with
`sensor_id = 0` when no supported sensor answers (a later start then
reports a bus fault). A timeout or transfer error after a sensor
acknowledges its address stops discovery, returning `-1` with the fault
recorded in `ss_csi_camera_info()`. USB webcams use the separate
`ss_usb_camera_*` API ([sunstone_csi_camera.h](../include/sunstone_csi_camera.h),
[sunstone_app.h](../include/sunstone_app.h)).

Both CSI connectors traverse the combo PHY, packet port, parser, ISP1
pass-through, and capture DMA0. OV5640 streams YUV422 through VIPP0 at
1:1 scale into two-plane NV16 (one byte per pixel for luma and interleaved
Cb/Cr, stride equal to width). OV5647 streams RAW10 with VIPP0 bypassed
into single-plane BGGR Bayer up to 2592 × 1944 (low 10 bits of each
little-endian 16-bit word, stride `2 * width`). Supply the module's
[OV5647 oscillator frequency](camera.md) in Hz at open for nominal frame
timing. Live ISP0 demosaicing and auto-exposure metering remain open.
[checks/camera-service.c](../checks/camera-service.c) exercises both
sensors in host models.

Opening a CSI connector performs nine steps.

1. Power on the VI power domain (PCK600 domain 0) through the power-domain
   owner (domain 0 remains on once powered).
2. Acquire exclusive clock leases for VI, `PLL_VIDEO0`, and the connector's
   I2C bus, and open VI bus master gates if boot left them closed.
3. Gate module clocks and assert CSI and `VIDEO_IN` resets.
4. Set `PLL_VIDEO0` 4X output to 324 MHz (using `N = 54`, `P0 = 4`, VCO
   1,296 MHz, verifying three consecutive `LOCK` reads 3 µs apart and
   waiting 20 µs before un-gating, with up to 100 reads before failing and
   disabling the PLL). Close turns `PLL_VIDEO0` off.
5. Lease the ten CSI pins, sensor clock pin, `PWDN` (driven to power-down),
   and I2C pins.
6. Release resets and clock CSI and ISP from `PLL_VIDEO0` 4X at 324 MHz.
7. Enable the pipeline's internal clock gates in the CSIC CCU (`0x05800000`).
   Because CSIC CCU gates reset to 0 and gated blocks ignore writes (seen
   in board run `1797258089982367490-ac76fdea`), the service waits 100 µs
   after module clocks and enables gating, POST0, combo clock, active
   parser, ISP clock and bridge bits (including two manual-reserved vendor
   bits not read back), VIPP0, and BK0 (DMA0), leaving unused parsers and
   POST1 closed. Close clears them in reverse order before asserting resets.
8. Configure and calibrate the shared analog D-PHY.
9. Initialize the sensor I2C controller with its interrupt and start the
   24 MHz sensor clock.

Starting capture performs four steps.

1. Acquire four application-readable frame slots (or two under memory
   pressure) and map them on the camera IOMMU master, plus a parameter page
   for NV16.
2. Power on the sensor, verify chip ID, and program the requested mode.
3. Configure the format pipeline and DMA0, enable the DMA interrupt
   (INTID 149), then configure the CSI receiver and enable its packet port
   last.
4. Enable sensor streaming.

The DMA interrupt manages the ring buffer. Frame start latches the queued
slot address and programs the next free slot, while frame done publishes
the completed slot. If the application holds every other slot, DMA reuses
its active slot and increments the dropped-frame counter. Held frames stay
valid until release or stop. One reader may wait in `next` against an
absolute deadline. A concurrent `next` fails, and `stop` wakes any waiter
with an error even if another task immediately restarts capture. Finish
reading held frames before calling `stop`. Frame sequence numbers restart
at 1, and release tokens from earlier streams are rejected.

Stopping capture disables DMA, the format pipeline, and the receiver while
the sensor still streams (letting VIPP0 reach a clean frame boundary for
NV16), stops the sensor, asserts `PWDN`, checks DMA idle, and detaches the
IOMMU master before releasing frame memory. If DMA idle or IOMMU detach
fails, frame memory stays reserved. [CAM1](status/camera-isp.md) captures
and switches modes on hardware, while fault-path DMA retirement remains to
be qualified physically.

The D-PHY settle count takes the midpoint of the specification window
(`115 ns + 8 UI`, giving 43 CSI clock cycles for 640 × 480 OV5640), and
deskew codes use the vendor defaults (2 on port 0, 7 on port 1). The
connector's 3.3 V supply (`VCC_3V3_CSI`) has no controllable regulator in
the board device tree, so the driver neither checks nor switches it.

### Display outputs

The display service enumerates all three board display connectors
(`display_ports` in [drivers/board/orangepi_zero3w.c](../drivers/board/orangepi_zero3w.c))
and drives mini-HDMI through Display Engine display 1, Timing Controller
TCON TV0, the HDMI controller, and the HDMI PHY.

- Each bring-up leases `DCDC2` and `CLDO2` and verifies `CLDO2`
  (`VCC18-HDMI`, 1.8 V PHY I/O supply) is enabled at exactly 1.8 V (the
  only 100 mV step matching the nominal rail). First bring-up powers PCK
  domain 10 (`VO1`) through the power-domain owner before touching any VO1
  register, leaving domain 10 on thereafter.
- While scanout is off, `ss_display_outputs()` and `ss_display_modes()`
  bring VO1 out of reset, sample HDMI hot-plug detect (HPD), read Extended
  Display Identification Data (EDID) over Display Data Channel (DDC) at
  51.5 kHz (about 38 bit times per byte before polling), and return VO1 to
  reset.
- During active scanout, outputs, modes, and show calls sample HPD. While
  HPD stays high, mode queries reuse the cached EDID. A low sample clears
  modes and triggers shutdown, after which callers must set a mode again on
  reconnect. Brief disconnects between samples can go unobserved.
- Bring-up initializes VO1 top and TCON TV0 first, routes TCON TV0's clock
  to HDMI, and only then releases HDMI controller resets and clocks (the
  U-Boot `__sunxi_hdmi_init_resource` order). Accessing HDMI before routing
  that clock stalls the bus until watchdog reset (board run
  `1797258793203367683-e443d16a`), whereas routing it first allows register
  reads (run `1797259092521154405-97b538b4`).
- Supported HDMI modes are 720p at 50 or 60 Hz and 1080p at 24, 25, 30, 50,
  or 60 Hz matching the Consumer Technology Association (CTA) table and the
  sink's maximum Transition-Minimized Differential Signaling (TMDS) clock.
  With the board's 26 MHz oscillator, vendor PLL dividers yield 73.9375 MHz
  and 147.875 MHz for nominal 74.25 and 148.5 MHz clocks, reported in
  `ss_display_info().pixel_hz`.
- `ss_display_set_mode()` brings up `DE_SYS`, domain 1, and DE at 600 MHz,
  programs HDMI, PHY, and TCON TV0, starts TV0, waits 50 ms, verifies PHY
  lock, link state, and zero underflow, and clears AV mute while leaving
  the pixel layer disabled (black output until the first frame).
- `ss_display_show()` flips frames via the Display Engine Register Command
  Queue (RCQ). It writes layer attributes, stride, and address to a command
  page, cleans cached frame memory, maps the extent on IOMMU master 8 (up
  to four distinct allocations cached per mode set), and submits the RCQ
  to latch at the next vertical blank. TCON TV0's field interrupt (GIC SPI
  57, INTID 89) counts vertical blanks and wakes the owner during flips or
  layer disable. If shutdown waits on HDMI audio, the DMA task signals
  completion even if video fields stop. Any flip timeout or layer mismatch
  blocks further flips. Keep submitted frames immutable through successful
  `ss_display_off()`.
- `ss_display_off()` disables an active connected layer through RCQ, waits
  for frame end (skipping if unplugged or unresolved), mutes HDMI, stops
  TV0, PHY, and DE, waits one frame period, verifies DE reset, and detaches
  IOMMU master 8 before releasing mapped allocations (leaving domain 1 on).
  If shutdown fails, `ss_display_off()` returns `-1`. Check
  `ss_display_info()` for the fault and retry shutdown before reusing
  submitted frames.

If `CLDO2` is out of range or domain 10 is refused, HDMI reports
`SS_DISPLAY_UNAVAILABLE`. For the LCD (MIPI DSI) and `TYPEC24`
(DisplayPort) connectors, `ss_display_info().fault_detail` reports the
specific `enum ss_display_blocker` reason. No LCD panel is selected, so LCD
remains unavailable even when configured timings pass DSI checks. `TYPEC24`
reports disconnected only when Type-C publishes a fresh low HPD signal, and
a high signal still requires shared PHY ownership, link training, and a
pixel source (the default USB profile skips DisplayPort probing). Host
checks cover 720p60 and 1080p60 scanout, and hardware register access is
verified, while visible sink output, flip timing, and scanout teardown
still require physical board evidence. See
[Display status](status/display-g2d.md#display-outputs).
