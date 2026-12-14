# Buses, pins, RTC and watchdog

**Status: implemented.**

Native internal buses, GPIO, UART, SPI, PWM, ADC and RTC paths have software evidence. The exposed I2C controllers (TWI0 to TWI3 and S_TWI2) have a native class service with clock, reset, pin, interrupt and deadline bindings and host evidence; the board scan of all five controllers with nothing attached passes.

**Software evidence:** host (engine and clock words); linked OS image and host admission for the scan image.

**Board-qualified scope:** An empty-bus scan of TWI0-3 and S_TWI2 at 96 to 100 kHz and 385 to 400 kHz (open, 128 address probes, close, lines high). Inherited PMIC reads, RTC RC-mode progression, crystal selection, calendar set, alarm and retention,
watchdog reset, retained breadcrumbs and returning FEL execution have physical
records. The Wi-Fi station synchronizes the POSIX wall clock with a declared
LAN peer. The first correction steps UTC and subsequent corrections slew.
These results do not qualify every exposed bus or reset scenario.

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| Shared PMIC provider, DCDC1 read | qualified on the board | register observation only | `buses-rtc-pmic-dcdc1-read` |
| Exposed I2C controllers (TWI0-3, S_TWI2) | qualified on the board (empty bus) | 128 of 128 address NACKs on each of ten scans; 107 us per probe at 100 kHz | [design](../designs/header-i2c.md), [class interface](../../include/sunstone_i2c.h) |
| GPIO, mux, pull, drive, interrupt, debounce | host-tested | bank-qualified ownership | [pins](../pins.md) |
| UART (nine controllers; UART2 IRQ and DMA applications) | host-tested | | [UART](../uart.md) |
| Serial class, internal loopback (UART2, S_UART0) | qualified on the board | byte-exact to 1 MiB; 99.8 to 100% of the line rate to 750 kbaud; divisor 1 takes 7.375 us a frame, not 6.667 us; interrupt-to-reader wake 8.1 to 8.6 us idle, 9.3 us maximum with load on every core | [Serial class](../designs/serial-class.md#rate-throughput-and-wake-latency) |
| Serial class, header pins (UART2 on PB0 and PB1) and the other ports | host-tested; no peer wired | | [Serial class](../designs/serial-class.md) |
| SPI0-4 and S_SPI FIFO paths; SPI3 DMA command-response | host-tested | 4096-byte response; 65.792 ms of clocks at 500 kHz | [SPI](../spi.md), [native SPI DMA](../designs/spi-native-dma.md) |
| Header GPIO (PD0 to PD4, header 22, 32, 33, 36, 37): output, input, pull, edge interrupt | qualified on the board (nothing attached) | 1000 of 1000 pull-driven edges; handler stamp to application wake 7.92 µs p99 and 8.04 µs maximum under load | [design](../designs/header-gpio-pwm.md) |
| Header PWM0 channels 0 to 4 on the same pads: output | qualified at register level; the pad's period and duty not independently measured | exact ticks for eight waveforms from 10 µs to 40 ms; the channel captured a 30.001875 ms low interval | [design](../designs/header-gpio-pwm.md) |
| PWM (fan, LED) and GPADC0-3 | host-tested | LRADC electrically blocked | [PWM](../pwm.md), [ADC](../adc-application.md) |
| RTC RC-mode progression | qualified on the board | 1 s in about 1.1 s | `buses-rtc-rtc-rc-progression` |
| RTC calendar, crystal initialization, non-waking alarms | host-tested | | [RTC](../rtc-application.md) |
| RTC crystal selection at OS start, calendar set, alarm and retention | qualified on the board (read after the alarm unrun) | the OS selects the 32.768 kHz crystal when healthy (at OS start since the card gate's boot-loop bound, not yet run on the board at start); RTC second 0.99993 s of counter time (-72 ppm; RC was 1.19 s); alarm at target + 1 RTC s | [design](../designs/rtc-rc-alarm.md) |
| POSIX wall clock synchronized over Wi-Fi | qualified with a declared peer | one UTC step and bounded slew | [Wall clock design](../designs/wall-clock.md), [board evidence](../evidence/buses-rtc.jsonl) |
| Watchdog expiry, retained breadcrumbs, FEL recovery | qualified on the board | | `buses-rtc-watchdog-fel-return`; [watchdog](../watchdog.md) |
| LEDs, buttons, infrared, Ethernet, debug | open | | [board wiring](../board-wiring.md) |

## Open work

1. Qualify the exposed I2C controllers electrically with an attached peripheral: rise time, bank voltage, clock stretching and the 400 kHz margin. The empty-bus scan (see the evidence table) establishes the binding only.
2. Attribute the 72 ppm error of the RTC second on the crystal (crystal, load capacitors or the counter reference) with an independent timebase, and qualify calibration, wake and calendar retention across power removal. The OS selects the crystal at OS start when it is healthy and stays on the RC otherwise.
3. Qualify UART, SPI and PWM electrically: wiring, timing, IRQs, DMA visibility and waveform.
4. Qualify ADC values, accuracy, IRQs and recovery; resolve the LRADC electrical block.
5. Audit the remaining board functions (LEDs, buttons, infrared, Ethernet and debug) against the wiring record.

The sections below hold each area's scope.

## Pins


**Board-qualified scope:** None.

Bank-qualified GPIO, mux, pull, drive, interrupt and debounce ownership is implemented. Header electrical behavior, IRQs and unresolved mappings are unqualified. See [pins](../pins.md).

## I2C

**Board-qualified scope:** The shared PMIC provider initializes, reads DCDC1,
reaps the request, releases the client lease and restores inherited bus and pins
(record `buses-rtc-pmic-dcdc1-read` in [buses-rtc.jsonl](../evidence/buses-rtc.jsonl)).
[pmic-supply-observation.jsonl](../evidence/pmic-supply-observation.jsonl) records second-board read-only selectors.
These are register observations rather than analog voltage measurements.

Header TWI0-3 and S_TWI2 are bound by `apps/os/i2c.c` and `drivers/i2c/a733_i2c_bus.c`: an application opens a controller with `ss_i2c_open`, and the OS holds an exclusive clock scope and the two pins of each open controller, programs the rate from the live parent clock, and completes each transfer from the controller interrupt. See [the design](../designs/header-i2c.md) for the vendor sequence, the routes and the board scan prediction, and [the controller inventory](../../drivers/i2c/README.md) for the wiring evidence.

## UART


**Board-qualified scope:** The public serial service on UART2 and S_UART0 in the controller's internal loop: open and close, the rates the 24 MHz reference reaches, byte-exact transfers to 1 MiB, interrupt-driven refill and receive, and the interrupt-to-application wake latency. The pad, header wiring, flow control and DMA are not covered.

Native FIFO, IRQ and platform support covers nine controllers; UART2 has finite IRQ and DMA applications. Serial wiring, electrical timing and DMA visibility are unqualified. UART1 conflicts with Bluetooth. See [UART](../uart.md).

## PWM and ADC


**Board-qualified scope:** The header GPIO and PWM classes on PD0 to PD4 with nothing attached ([design](../designs/header-gpio-pwm.md)): output, input, pull, edge interrupt, and PWM0 channel registers at 8 waveforms. The fan and LED application and the ADC remain unqualified.

Fan and LED PWM, and GPADC0-3 divider observations with threshold windows, are implemented. Physical waveform, fan-off current, LED output, ADC value and accuracy, and recovery are unqualified. LRADC is electrically blocked: V1.2 R23 pulls toward the nominal 1.8 V AVCC while the converter range is 0-1.35 V. See [PWM](../pwm.md), [ADC](../adc-application.md) and [LRADC sources](../../apps/adc/lradc-sources.json).

## SPI


**Board-qualified scope:** None.

SPI0-4 and S_SPI master FIFO paths and selected DMA are implemented; the SPI3 command-response DMA application is host-tested ([design](../designs/spi-native-dma.md)). The controllers have no internal loopback (manual 18.8.8: no MOSI-to-MISO bit; the FIFO test bits do not exercise the shifter), so a transfer cannot be qualified without wiring MOSI to MISO or attaching a peer. Peer wiring, IRQ, DMA and cache behavior, and recovery are unqualified. SPI4 activation refuses its unproven package mapping, and the manual supplies no SPI4 DMA request. See [SPI](../spi.md) and [platform](../spi-platform.md).

## RTC and watchdog

**Board-qualified scope:** Read-only inherited-RC observations show one second
of RTC progression in about 1.1 seconds (record `buses-rtc-rtc-rc-progression` in
[buses-rtc.jsonl](../evidence/buses-rtc.jsonl)). Watchdog expiry, retained
fault breadcrumbs and FEL recovery have evidence in the record
`buses-rtc-watchdog-fel-return` of the same file.

Calendar setting, cold crystal initialization, non-waking alarms and a serialized two-client service are implemented. Returning RTC images need the current watchdog, breadcrumb and runner integration. See [RTC](../rtc-application.md), [alarm qualification](../../apps/rtc/qualification.md) and [watchdog](../watchdog.md).

The POSIX wall clock uses system counter time and a UTC correction from the
network task. A board run with a declared peer verified the initial UTC step,
subsequent slew, and an uncertainty estimate derived from the measured
round trip, clock precision and the peer's distance from UTC.
[Wall clock design](../designs/wall-clock.md), [board evidence](../evidence/buses-rtc.jsonl)

## Remaining functions

**Board-qualified scope:** None.

Audit fitted LEDs, buttons, infrared, Ethernet, debug and other blocks against [board wiring](../board-wiring.md). Distinguish usable routes from unconnected SoC interfaces and optional population before claiming support.

## Evidence

Board results are records in [`docs/evidence/buses-rtc.jsonl`](../evidence/buses-rtc.jsonl); add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-buses-rtc-20261101.md).

<!-- evidence-table:begin -->
31 records in `docs/evidence/buses-rtc.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
