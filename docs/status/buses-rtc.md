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
at both steps. The separate LRADC input awaits an
overrange assessment. R23 pulls it toward nominal 1.8 V AVCC, above the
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
claim a usable board function. The LRADC input has no confirmed key
ladder. [Board wiring](../board-wiring.md)

## Evidence

Board results are records in [`docs/evidence/buses-rtc.jsonl`](../evidence/buses-rtc.jsonl); add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
40 records in `docs/evidence/buses-rtc.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `buses-rtc-pmic-dcdc1-read` | 2026-10-18 |  | `` | returned | passed |  |
| `buses-rtc-rtc-rc-progression` | 2026-10-18 |  | `` | returned | passed | rtc_second_duration 1.1 s |
| `buses-rtc-watchdog-fel-return` | 2026-10-31 |  | `` | watchdog-reset | passed |  |
| `1794478857548541189-7cb7b581` | 2026-11-12 | 3-3 | `693b6d5a51bf` | watchdog-reset | inconclusive | run_total 20.654 s |
| `1794482316080920295-1fa0e7b5` | 2026-11-12 | 3-3 | `3d5cda73c6ec` | returned | passed | run_total 22.727 s |
| `1794482360148455232-b0b0b849` | 2026-11-12 | 3-3 | `6af5ee3fa083` | returned | passed | run_total 22.802 s |
| `1794482394892578429-4199afcd` | 2026-11-12 | 3-3 | `576462699622` | host-error | passed | run_total 23.166 s, rate_100k_main 96153 Hz, rate_400k_main 384615 Hz, probe_100k_main 107 us, probe_400k_main 40 us, scan_100k 15.6 ms, scan_400k 7.1 ms, interrupts_per_scan 256 |
| `1794482702632861790-8e32fccf` | 2026-11-12 | 3-3 | `e9110e0c556f` | returned | failed | run_total 27.101 s, alarm_wait 4 s, alarm_latency 0.22 ms |
| `1794482776569788451-05dabdc7` | 2026-11-12 | 3-3 | `427f6502a73c` | returned | failed | run_total 27.822 s, alarm_wait 4.68 s, calendar_advance 59 s, rtc_second_estimate 1.19 s, alarm_latency 0.22 ms |
| `1794482905793724594-35d381b3` | 2026-11-12 | 3-3 | `f5a808858a42` | returned | passed | run_total 26.909 s, alarm_wait 3.67 s, alarm_latency 0.226 ms |
| `1794487178456460888-f92f1914` | 2026-11-12 | 3-3 | `9dff890459aa` | returned | failed | run_total 44.792 s, rc_second 1.1875 s, crystal_second 0.999928 s, crystal_error -72.4 ppm, switch_calendar_jump 0 s |
| `1796804968466678591-418cf6d4` | 2026-12-09 | 3-1 | `dee6eb3f5004` | returned | failed | run_total 34.435 s, uart2_soak_rate 135125 B/s, uart2_rx_wake_p50 92.58 us, uart2_rx_wake_max 100.17 us |
| `1796805081994131372-29560633` | 2026-12-09 | 3-1 | `81eac5a3a239` | returned | passed | run_total 34.643 s |
| `1796805258901720360-eba5d582` | 2026-12-09 | 3-1 | `6df802d0a47b` | returned | failed | run_total 37.451 s, s_uart0_soak_rate 135593 B/s, s_uart0_rx_wake_p50 32.83 us, s_uart0_rx_wake_max 37 us |
| `1796805378551468256-85f00d09` | 2026-12-09 | 3-3 | `7f749885c7f3` | returned | passed | run_total 37.466 s, frame_time_divisor1 7.374 us, uart2_soak_rate 135125 B/s, uart2_rx_wake_p50 92.58 us, uart2_rx_wake_p99 99.29 us, uart2_rx_wake_max 99.75 us, uart2_tx_wake_min 8.71 us, s_uart0_soak_rate 135593 B/s, s_uart0_rx_wake_p50 32.83 us, uart2_1500000_timeout_wake_p50 85.46 us |
| `1796805950899471683-85fab299` | 2026-12-09 | 3-1 | `7ecc332e3311` | watchdog-reset | failed | run_total 30.504 s |
| `1796806043729336990-adbbcb96` | 2026-12-09 | 3-1 | `269babb55850` | returned | passed | run_total 41.843 s, uart2_idle_trigger_wake_p50 8.08 us, uart2_load2_trigger_wake_max 9.38 us |
| `1796806127183691550-b6749b07` | 2026-12-09 | 3-1 | `d629e4209ac7` | returned | passed | run_total 38.762 s, frame_time_divisor1 7.374 us, uart2_idle_trigger_wake_p50 8.08 us, uart2_idle_trigger_wake_p99 8.42 us, uart2_idle_trigger_wake_max 8.58 us, s_uart0_idle_trigger_wake_p50 8.21 us, s_uart0_idle_trigger_wake_max 8.58 us, uart2_load1_trigger_wake_p50 8.38 us, uart2_load1_trigger_wake_p99 8.79 us, uart2_load1_trigger_wake_max 8.92 us, uart2_load2_trigger_wake_p50 8.71 us, uart2_load2_trigger_wake_p99 9.17 us, uart2_load2_trigger_wake_max 9.29 us, uart2_idle_timeout_wake_max 8.46 us, uart2_load2_timeout_wake_max 8.71 us, uart2_idle_timeout_to_data_read_p50 88.33 us, s_uart0_idle_timeout_to_data_read_p50 32.42 us |
| `1796806835119608642-2f609175` | 2026-12-09 | 3-1 | `a7aad61125e6` | watchdog-reset | failed | run_total 19.91 s |
| `1796806947966957848-c9e88e07` | 2026-12-09 | 3-1 | `ff322d509e13` | watchdog-reset | failed | run_total 41.462 s |
| `1796807077028900681-9c73ce19` | 2026-12-09 | 3-1 | `d6267887d0d3` | returned | failed | run_total 21.723 s, edge_wake_p50_idle 7.58 us, edge_wake_max_load 8.62 us, pull_to_stamp_p50 107.58 us |
| `1796807216498342256-bdfc39fb` | 2026-12-09 | 3-1 | `205dbe989660` | returned | failed | run_total 26.336 s |
| `1796807319441711745-6c236cd3` | 2026-12-09 | 3-1 | `d90e644e643b` | returned | failed | run_total 20.049 s |
| `1796807411982707926-64c38393` | 2026-12-09 | 3-1 | `a33d59b1e009` | returned | failed | run_total 19.271 s |
| `1796807477880961785-f10ea54f` | 2026-12-09 | 3-1 | `d1de15643874` | returned | passed | run_total 18.808 s, edge_wake_p50_idle 7.58 us, edge_wake_p99_idle 7.79 us, edge_wake_max_idle 71.79 us, edge_wake_p50_load 7.83 us, edge_wake_p99_load 8.17 us, edge_wake_max_load 8.33 us, pull_to_stamp_p50_idle 108.75 us, pull_to_stamp_p99_idle 109.83 us, pwm_capture_low_offset 3 ticks |
| `1796807823782480705-ab818f58` | 2026-12-09 | 3-1 | `fe39ae50f535` | returned | passed | run_total 28.379 s, edge_wake_p50_idle_excluding_diagnostic 7.58 us, edge_wake_max_idle_excluding_diagnostic 7.79 us, timed_wait_lateness_20us_sleep 3.67 us, timed_wait_lateness_30ms_sleep 4.08 us |
| `1796938570291938419-c527b382` | 2026-12-10 | 3-1 | `a765f90400fb` | returned | inconclusive | run_total 73.422 s, host_requests 0, observed_samples 0, observed_utc_steps 0, dhcp_ack_after_discover 1715 ms, dns_responses 1, before_read_separation 1833 ns, peer_bind_after_runner_start 60.79 s |
| `1796939418896882719-fd1d47e7` | 2026-12-10 | 3-1 | `a765f90400fb` | returned | failed | run_total 43.749 s, peer_bind_before_runner_start 4.177 s, host_requests 8, accepted_samples 8, utc_steps 1, utc_step 1.79694e+09 s, stratum 5, first_rtt 13.6308 ms, median_rtt 10.1116 ms, max_rtt 194.549 ms, first_read_after_peer_transmit 6.84124 ms, subsequent_slew 500 ppm, first_reported_utc_bound 1073.06 ms |
| `1796950023770873135-b66a9862` | 2026-12-11 | 3-1 | `cae05110f0fd` | returned | passed | run_total 44.415 s, peer_bind_before_runner_start 5.841 s, host_requests 8, accepted_samples 8, utc_steps 1, stratum 5, first_rtt 24.2663 ms, median_rtt 7.13836 ms, max_rtt 50.5758 ms, first_offset_uncertainty 12.1351 ms, first_utc_uncertainty 83.5768 ms, peer_root_distance 71.4416 ms, first_uncertainty_growth 5 ns, first_clock_read_from_peer_transmit 12.1589 ms, observed_slew 500 ppm |
| `1796956658196005835-e137f2e7` | 2026-12-11 | 3-1 | `0b5d5fbb541b` | watchdog-reset | failed | run_total 22.308 s |
| `1796957113931353532-2e415d12` | 2026-12-11 | 3-1 | `3cbaed2f99b1` | returned | passed | run_total 25.561 s, pwm_low_count 48003 ticks, pwm_low_time 30.0019 ms, edge_events_idle 1000, edge_events_loaded 1000, edges_lost 0, edge_handler_wake_p99_idle 7.08 µs, edge_handler_wake_p99_loaded 7.92 µs |
| `1797254642717007998-087979c9` | 2026-12-14 | 3-3 | `74dbdd69aefc` | returned | passed | run_total 34.572 s, transfers 4, mismatch_16 15 bytes, mismatch_4096 4080 bytes |
| `1797255293010768161-13f43c27` | 2026-12-14 | 3-3 | `3fcc53c929cc` | returned | failed | run_total 34.377 s, period 600 ticks, half_active 300 ticks, full_active 600 ticks, output_length 104 bytes |
| `1797456317623920466-26911734` | 2026-12-16 | 3-1 | `663985acd642` | returned | passed | run_total 328.202 s, first_conversion 593 µs, channel_mask 31, reads 2 |
| `1797456318355087858-8c8a1058` | 2026-12-16 | 3-3 | `663985acd642` | returned | passed | run_total 46.573 s, first_conversion 583 µs, channel_mask 31, reads 2 |
| `1797468052492113956-bbecec81` | 2026-12-17 | 3-3 | `43f58bbfee91` | returned | passed | run_total 47.145 s, configurations 4 |
| `1797468135672965182-d5485065` | 2026-12-17 | 3-1 | `76a42220b7de` | returned | failed | run_total 75.43 s, alarm_wait 3.0624 s, alarm_interrupts 1, service_fault 0 |
| `1797988418746404818-fe19df69` | 2026-12-23 | 3-3 | `be4227c7e2ab` | returned | passed | run_total 18.19 s, first_conversion 1230 µs, channel_mask 31, latest_read 2556 ticks, fresh_read 3437 ticks |
| `1797990347041713989-2bd2b66f` | 2026-12-23 | 3-3 | `6c87493e1c60` | returned | passed | run_total 18.181 s, configurations 4, trigger_bytes 128, mismatches 0, rx_trigger_irqs 1 |
| `1797996425710240710-3e04142a` | 2026-12-23 | 3-1 | `d156bd140875` | returned | passed | run_total 23.445 s, final_irqs 1, final_wait 3.99936 s, irq_to_done 122.75 µs, main_after_done 16.042 µs, worker_after_done 7 µs |
<!-- evidence-table:end -->
