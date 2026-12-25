# Buses, pins, RTC and watchdog

The OS exposes GPIO, I2C, serial, SPI, PWM, GPADC and RTC classes. The
board evidence below covers the exercised routes and fixtures. Controller
models cover additional modes and failure cases.

## Pins

The [pin manager](../pins.md) arbitrates mux, pull, drive and interrupt
ownership across banks B–M. The header GPIO class in [hio.c](../../apps/os/hio.c)
offers input and output on all [header signal pins](../board-wiring.md#the-40-pin-header-uses-33-v-logic)
except the console pair. Only PD0–PD4 support header interrupts and PWM.
Banks B, E and L await physical GPIO tests. The board description
also names the off-header fan pad PD5 at position zero. GPIO and PWM exclude
each other through the pin lease. GPIO interrupt leases share their bank's
debounce setting.

On port 3-1 the unloaded header fixture verified GPIO output latch readback,
input pull levels and pull-driven edge interrupts. In each run, all 1,000
edges arrived, including with CPU load on every core. In record
`1796957113931353532-2e415d12`, the interrupt-handler stamp to application wake
was 7.92 µs at p99 under load. An external signal is needed to qualify input
thresholds, drive under load and edge timing with hardware debounce.
[Header GPIO and PWM design](../designs/header-gpio-pwm.md)

## I2C

The [I2C class](../../include/sunstone_i2c.h) opens the five header routes,
TWI0–TWI3 and S_TWI2. [The OS owner](../../apps/os/i2c.c) leases the
controller, its parent clock and both pads, derives the rate from the live
parent and advances transfers on controller interrupts. One request per
controller can be in flight. The caller keeps its message buffers through
result collection. After a timeout, lost arbitration, bus error or unexpected
status, the service refuses another transfer until the bus reads idle.
Close also requires an idle bus before releasing resources. TWI1 shares
PB7/PB8 with I2S0, and TWI2 and TWI3 share PE1–PE4 with SPI3.
[Header I2C design](../designs/header-i2c.md)

The [host model](../../checks/i2c-bus.py) checks repeated register reads,
late interrupts and resubmission while STOP is pending after a timeout.
Empty-bus scans on port 3-3 demonstrated open, address NACK, interrupt
progress and close on all five controllers at standard and fast settings.
A 3.3 V peripheral and electrical capture are needed to verify addressed
transfers, rise times, clock stretching and the fast-mode margin. [Board record `1794482394892578429-4199afcd`](../evidence/buses-rtc.jsonl)

The shared PMIC provider separately demonstrated a DCDC1 register read,
request collection and restoration of the inherited bus and pin state.
The second board also has read-only selector observations.
[PMIC read record](../evidence/buses-rtc.jsonl),
[second-board observations](../evidence/pmic-supply-observation.jsonl)

## UART

The [serial class](../designs/serial-class.md) exposes UART2–UART6 and
S_UART0–S_UART1. Normal mode routes UART2 to PB0/PB1 at header positions
11/13 and UART6 to PE0/PE1 at positions 24/23. The other five public ports
support only loopback. UART0 is reserved for the console. UART1 is reserved for Bluetooth
and shares its controller with the alternative PE12/PE13 header route.
UART6 and SPI3 share PE0/PE1. [Controller and platform support](../uart.md)

The host model wakes both tasks waiting on serial traffic and leaves other
waits alone. On 3-3 a UART2 reader received 128 bytes within the 16.355 ms
budget after a separate task started the 115200-baud burst.
[Cross-task loopback record](../evidence/buses-rtc.jsonl) `1797990347041713989-2bd2b66f`.

Internal loopback
on UART2 and S_UART0 demonstrated byte-exact streams, interrupt-driven FIFO
service and reader wake under load. Loopback leaves the pad mux untouched.
A 3.3 V serial peer and a scope or logic analyzer are needed to qualify
header data and determine the divisor-one bit timing. External flow control and UART DMA
remain open. The separate UART1 H4 binding uses the onboard radio module and
has board evidence at the OS default of 3.125 Mbaud.
[Serial measurements](../designs/serial-class.md#rate-throughput-and-wake-latency),
[radio qualification](radio.md)

## PWM and ADC

The [PWM class](../../include/sunstone_pwm.h) drives PWM0 channels 0–4 on
PD0–PD4 and channel 5 on the PD5 fan switch. The header fixture checked
PD3 waveform registers and captured the low interval through its channel
input. The fan fixture demonstrated register programming and close on port
3-3. Pad period and duty, fan switching and off-current need an electrical
measurement with a suitable load. No thermal policy drives the fan. PL7 status LED and PJ25 display PWM have no OS PWM owner.
[Header GPIO and PWM design](../designs/header-gpio-pwm.md),
[fan record `1797255293010768161-13f43c27`](../evidence/buses-rtc.jsonl),
[fan circuit and status LED](../pwm.md)

The [GPADC class](../../include/sunstone_adc.h) opens channel masks on GPADC0
and shares its 24 MHz clock with the thermal service. The first-conversion
interrupt completes open once each selected channel has sampled. Applications can copy the latest
12-bit codes or wait for a new conversion on each requested channel.
The host model covers stale flags, split interrupts and timeout cleanup.
Both boards completed open, immediate reads and close on channels 0–4.
Port 3-3 also completed a fresh read. Channels 0–3 are the board selection inputs.
Channel 4 reaches the display connector, and channels 5–6 have no board
route. Accuracy, independent reference measurement and fault recovery
remain open. On a failed gate enable the owner reasserts reset and verifies
the gate before releasing the shared clock lease. Host checks cover failure
at both steps. The OS leaves the separate LRADC input unused.
The schematic shows no key ladder. R23 pulls LRADC0 toward nominal 1.8 V AVCC, above the
manual's 1.35 V input range.
[GPADC service](../os-device-services.md#gpadc0),
[ADC records `1797456317623920466-26911734` and `1797456318355087858-8c8a1058`](../evidence/buses-rtc.jsonl),
[analog wiring](../board-wiring.md#pwm-outputs-and-analog-inputs-have-specific-board-uses)

## SPI

The [SPI driver](../../drivers/spi/a733_spi.c) implements master FIFO paths
for SPI0–4 and S_SPI, with DMA for controllers with known request lines.
The [OS SPI class](../../include/sunstone_spi.h) binds only SPI3, the header
route on PE0–PE4. It uses the controller interrupt for FIFO progress and
completion. The owner finishes chip-select hold and returns the result.
On timeout or partial open, the owner verifies interrupt masking and reset
before releasing pins and clock. Failed cleanup retains both leases and blocks
reuse. Host checks cover late interrupts and failed recovery. Physical fault
injection remains open. SPI0 has potential storage and boot
ownership. SPI4 lacks proven package pins and a documented DMA request.

The SPI3 fixture demonstrated FIFO completion and close on port 3-3 with
MISO unconnected. The controller has no internal loopback. A jumper between
pins 19 and 21 can qualify byte-exact full-duplex transfer.
A peer is needed for chip-select timing and command-response operation.
The OS FIFO service leaves DMA integration and cache visibility open.
[SPI controller and routes](../spi.md),
[SPI3 record `1797254642717007998-087979c9`](../evidence/buses-rtc.jsonl)

The [MCP2515 driver](../can.md#connect-an-mcp2515) uses SPI3 and an optional
GPIO interrupt. A register model covers the driver. External CAN traffic
needs an attached controller and transceiver.

## RTC and watchdog

The [RTC class](../../include/sunstone_rtc.h) owns the calendar and one
active alarm at a time. OS startup attempts to select a healthy 32.768 kHz
crystal and otherwise keeps the RC source. The owner masks and acknowledges
the alarm, waits for the interrupt line to drop and restores the saved alarm
registers before publishing completion. Calendar set, alarm delivery,
post-alarm reads and retention across a supervised return to ROM have
physical evidence. A crystal-mode alarm also passed on port 3-1 with the
crystal already selected. Both the main task and a worker observed the
same alarm after the owner restored the registers
([two subscribers](../evidence/buses-rtc.jsonl), `1797996425710240710-3e04142a`).
The explicit RC-to-crystal switch kept the
calendar continuous on port 3-3. An independent timebase is needed to
attribute the measured RTC rate error.
Cold-start crystal selection, backup-powered retention, wake and calibration
remain open. [RTC design](../designs/rtc-rc-alarm.md),
[crystal alarm record `1797468135672965182-d5485065`](../evidence/buses-rtc.jsonl)

The POSIX wall clock uses the system counter with a correction from the
network task. A declared Wi-Fi LAN peer demonstrated the first UTC step,
bounded slew and a reported uncertainty based on the measured round trip
and the peer's distance from UTC. [Wall clock design](../designs/wall-clock.md),
[board record `1796950023770873135-b66a9862`](../evidence/buses-rtc.jsonl)

Host-armed WDT0 expiry, retained RTC breadcrumbs and return to FEL are
demonstrated for the recorded reset path. The supervisor renews WDT0 and
the always-on backstop. Reuse after watchdog reset requires DRAM restoration
or training and independent rail readback. Unattended recovery from other
peripheral stalls remains open.
[Watchdog mechanism](../watchdog.md),
[reset evidence](../evidence/buses-rtc.jsonl)

## Remaining functions

The V1.2 schematic shows the power and run LEDs, the PWRON test point and
reset net on sheet 5. BOOT is a dedicated ROM FEL input on a test pad.
The [halt supervisor](../../apps/os/cpu-return.c) can lease PL7 as a status
LED if the pin is in its reset state. Visible flashing remains unverified.
The PF JTAG alternative shares pins with microSD, so any debug fixture
must account for storage ownership. The board manual's wired Ethernet
test uses a USB adapter. An onboard Ethernet or infrared route still needs
a documented connector and population check before controller work can
claim a usable board function. [Board wiring](../board-wiring.md)

## Evidence

Board results are records in [`docs/evidence/buses-rtc.jsonl`](../evidence/buses-rtc.jsonl); add one with `tools/evidence.py add`.
