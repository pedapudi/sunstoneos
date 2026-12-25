# Buses, pins, RTC and watchdog

SunstoneOS provides OS device classes for GPIO, I2C, serial UART, SPI, PWM, GPADC, and RTC. Board evidence below applies only to the cited routes, fixtures, and records. Host models cover additional modes and fault paths.

## Pins

The [pin manager](../pins.md) arbitrates mux, pull, drive, and external-interrupt leases across banks B–M. The OS header service ([`apps/os/hio.c`](../../apps/os/hio.c), [header GPIO and PWM design](../designs/header-gpio-pwm.md)) exposes GPIO input and output on all [3.3 V header signal pins](../board-wiring.md#the-40-pin-header-uses-33-v-logic) except the UART0 console pair (pins 8 and 10), plus off-header fan pad PD5 at position 0. Only PD0–PD4 support header interrupts and PWM. GPIO and PWM exclude each other via pin leases, and interrupt leases in a bank share one debounce setting.

On board 3-1, the unloaded header fixture verified PD-bank output latch readback, pull-driven inputs, and 1,000 pull-driven edge interrupts with zero loss both idle and under full-core CPU load (interrupt-handler stamp to task wake 7.92 µs p99 under load, record `1796957113931353532-2e415d12`). Banks B, E, and L, external signals, drive under load, input thresholds, and hardware debounce remain open.

## I2C

The [I2C class](../../include/sunstone_i2c.h) ([`apps/os/i2c.c`](../../apps/os/i2c.c), [header I2C design](../designs/header-i2c.md)) opens the five header buses (`TWI0`–`TWI3` and `S_TWI2`), leasing controller, parent clock, and pins, deriving bus rates from live parent clocks, and advancing one in-flight transfer per bus via interrupts. Callers keep message buffers valid until collection. After timeout, arbitration loss, bus error, or unexpected status, both resubmission and close wait until the bus reads idle. `TWI1` shares PB7/PB8 with I2S0, and `TWI2`/`TWI3` share PE1–PE4 with SPI3.

The [host model](../../checks/i2c-bus.py) verifies repeated register reads, late interrupts, and post-timeout STOP pending behavior. Empty-bus scans on board 3-3 passed open, address NACK, interrupt progression, and close on all five buses at 100 kHz and 400 kHz (record `1794482394892578429-4199afcd`). Addressed transfers, rise times, clock stretching, and 400 kHz margins need a 3.3 V peripheral and scope capture. Separately, the PMIC provider demonstrated a DCDC1 register read and bus/pin restoration ([PMIC record](../evidence/buses-rtc.jsonl)), and board 3-3 recorded read-only rail selector snapshots ([supply observations](../evidence/pmic-supply-observation.jsonl)).

## UART

The [serial class](../designs/serial-class.md) exposes UART2–UART6 and S_UART0–S_UART1. Normal header mode routes UART2 (PB0/PB1, pins 11/13) and UART6 (PE0/PE1, pins 24/23, shared with SPI3). The other five public ports open in loopback only. UART0 is reserved for the console, and UART1 is reserved for Bluetooth (excluding its alternate PE12/PE13 header route). See [A733 UART controller](../uart.md) for driver details.

Internal loopback on UART2 and S_UART0 verified byte-exact transfers, interrupt-driven FIFO service, and reader wakes under load ([serial measurements](../designs/serial-class.md#rate-throughput-and-wake-latency)). On board 3-3, a UART2 reader received 128 bytes within the 16.355 ms budget after a separate task submitted the 115,200-baud burst (record `1797990347041713989-2bd2b66f`). Host models verify multi-task wakeups. A 3.3 V serial peer and scope capture are required to qualify external header data, divisor-1 bit timing, external flow control, and UART DMA. Onboard Bluetooth H4 over UART1 has board evidence at 3.125 Mbaud ([radio status](radio.md)).

## PWM and ADC

The [PWM class](../../include/sunstone_pwm.h) ([header GPIO and PWM design](../designs/header-gpio-pwm.md)) drives PWM0 channels 0–4 on PD0–PD4 and channel 5 on fan pad PD5. The header fixture verified PD3 registers and low-time capture, and the fan fixture verified register programming and close on board 3-3 (record `1797255293010768161-13f43c27`). Electrical period/duty, fan switching, off-current, and thermal fan control remain open ([fan circuit and status LED](../pwm.md)). PL7 status LED and PJ25 display PWM have no OS PWM owner.

The [GPADC class](../../include/sunstone_adc.h) ([GPADC service](../os-device-services.md#gpadc0)) opens channel masks on GPADC0, sharing its 24 MHz clock with the thermal service. Both boards passed open, immediate 12-bit reads, and close on channels 0–4, and board 3-3 passed interrupt-driven fresh reads (records `1797456317623920466-26911734` and `1797456318355087858-8c8a1058`). Channels 0–3 read board-selection dividers, channel 4 reaches the display connector, and channels 5–6 are unrouted ([analog wiring](../board-wiring.md#pwm-outputs-and-analog-inputs-have-specific-board-uses)). Host checks cover stale flags, split interrupts, timeouts, and reset/gate rollback on failed open. Accuracy, reference calibration, and fault recovery remain open. LRADC0 stays unused because no key ladder is fitted and R23 pulls it toward 1.8 V AVCC, above the 1.35 V manual limit.

## SPI

The [SPI driver](../../drivers/spi/a733_spi.c) implements master FIFO and DMA paths across SPI0–SPI4 and S_SPI ([SPI controller and routes](../spi.md)). The [OS SPI class](../../include/sunstone_spi.h) binds header SPI3 (PE0–PE4) using interrupt-driven FIFO service, verifying interrupt masking and reset before releasing pin and clock leases on timeout or partial open (retaining leases on failed cleanup). Host checks cover late interrupts and cleanup faults.

On board 3-3, the SPI3 fixture passed FIFO completion and close with MISO unconnected (record `1797254642717007998-087979c9`). Because the controller lacks internal loopback, byte-exact full-duplex checks need a jumper between pins 19 and 21, and chip-select timing and command-response transfers need an external peer. OS DMA integration and cache synchronization remain open. The [MCP2515 CAN driver](../can.md#connect-an-mcp2515) layers over SPI3 and an optional GPIO interrupt and is host-modeled only.

## RTC and watchdog

The [RTC class](../../include/sunstone_rtc.h) ([RTC design](../designs/rtc-rc-alarm.md)) owns the calendar and one active alarm. Startup selects the 32.768 kHz crystal when healthy and otherwise keeps the internal RC oscillator. Calendar set, alarm delivery, post-alarm reads, retention across supervised ROM return, crystal-mode alarms on board 3-1, shared two-task alarm wakeups (`1797996425710240710-3e04142a`), and continuous RC-to-crystal switching on board 3-3 (`1794487178456460888-f92f1914`) have board evidence (see also crystal alarm `1797468135672965182-d5485065`). Cold-start RC-to-crystal selection, independent rate calibration, backup-power retention, and wake remain open.

The POSIX wall clock applies network-derived offset and bounded slew over the 24 MHz system counter, verified against a Wi-Fi LAN peer ([wall clock design](../designs/wall-clock.md), record `1796950023770873135-b66a9862`).

Host-armed WDT0 expiry, retained RTC breadcrumbs, and return to FEL are verified for the recorded reset path ([watchdog mechanism](../watchdog.md)). Reuse after a watchdog reset requires DRAM restoration or training plus independent PMIC rail checks. Unattended recovery from arbitrary peripheral stalls remains open.

## Remaining functions

Schematic V1.2 sheet 5 shows power/run LEDs, the `PWRON` test point, reset net, and the dedicated `BOOT` FEL test pad. The [halt supervisor](../../apps/os/cpu-return.c) leases PL7 for status blinking if it is in reset state (visible blinking unverified). Bank PF JTAG shares microSD pins and requires storage coordination. Wired Ethernet in the board manual uses a USB adapter. Any onboard Ethernet or infrared function requires schematic/population confirmation first ([board wiring](../board-wiring.md)).

## Evidence

Board results live in [`docs/evidence/buses-rtc.jsonl`](../evidence/buses-rtc.jsonl). View summaries with `tools/evidence.py table buses-rtc` and record new runs with `tools/evidence.py add`.
