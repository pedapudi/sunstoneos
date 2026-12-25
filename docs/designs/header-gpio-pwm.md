# Header GPIO and PWM classes

Applications address header pins by physical pin number through [`include/sunstone_gpio.h`](../../include/sunstone_gpio.h) and [`include/sunstone_pwm.h`](../../include/sunstone_pwm.h), using the routing table in [`drivers/board/orangepi_zero3w.c`](../../drivers/board/orangepi_zero3w.c).

## Interface and ownership

- **Supported pins.** GPIO can lease any [3.3 V header signal pin](../board-wiring.md#the-40-pin-header-uses-33-v-logic) except UART0 console pins 8 and 10, plus off-header fan pad PD5 (`SS_PWM_FAN`). Close any bus or audio service holding a pad before opening it as GPIO. Banks B, E, and L still await physical GPIO tests.
- **Interrupts and PWM.** On the header, only PD0–PD4 (pins 22, 32, 36, 33, and 37) support edge interrupts (mux 14) and PWM0 channels 0–4 (mux 7).
- **Single owner.** One core-0 owner task (`os-hio` in `apps/os/hio.c`) serializes all calls (`apps/os/device-owner.h`), returning `1` on success or `-1` on refusal. It leases pins through [`drivers/pinctrl/a733_pins.c`](../../drivers/pinctrl/a733_pins.c) and restores every pin to its inherited state at close. Pull changes must go through `a733_pins_set_pull_banked` so release verification succeeds.
- **Timed output.** Set the safe inactive level at open. `ss_gpio_write_until` writes the active level and returns while the owner schedules automatic restoration of the opening level at expiry or close. Ordinary writes cancel expiry, and renewals replace it. Because expiry is a software deadline subject to scheduling and lock contention, add external hardware protection wherever late release could cause damage. Long pad-watch and PWM-capture diagnostics are refused while any timed output is active.
- **Edge interrupts.** Opening the first edge pin enables non-secure GPIOD interrupt ID 105. `ss_gpio_count` returns serviced edge count, latest interrupt-entry timestamp in 24 MHz ticks, and dropped event count. Physical pulses occurring faster than ISR service can coalesce into one pending bit. Setting `events = 0` tracks counts without allocating a ring buffer. Nonzero `events` queues timestamps and levels while space remains, counting overflow drops without losing the edge tally. The ISR advances a shared generation counter and wakes every task blocked in `ss_pin_wait`, which then rechecks its own pins. Multi-task waits pass host checks and await physical timing.
- **PWM.** `ss_pwm_open` rounds period and duty to the 24 MHz clock (prescale 1–256, 1–65,535 steps, 83 ns to 699 ms), holds the shared PWM0 clock lease while any channel is open, configures the channel before switching the pad to mux 7, and enables output last. `ss_pwm_set` updates period and duty live, and `ss_pwm_info` returns rounded timings and register readbacks.

## Qualification

Unloaded board runs of `apps/pin-rt` on port 3-1 (`1796807477880961785-f10ea54f` and `1796807823782480705-ab818f58` in [buses-rtc.jsonl](../evidence/buses-rtc.jsonl)) established register-level PWM and pull-driven GPIO behavior.

- **PWM0 registers (header pin 33, PD3, channel 3).** Eight waveforms spanning 10 µs to 40 ms period and 10% to 90% duty read back exact `PER`, `PCR`, `PPR`, and `PCGR` values and restored the pad on close.
- **PWM0 internal capture caveat.** In mux 7, the GPIO `DATA` register does not reflect pad toggles. Enabling the channel's capture counter (`PCNTR`) latched the low interval accurately plus 3 ticks (for example, 48,003 ticks or 30.001875 ms for a 40 ms period with 10 ms high at divider 15), confirming signal reach into capture logic, while multi-edge capture modes disturbed or shared the channel output counter. Actual pad period and duty still require an external instrument or second pad.
- **GPIO levels.** Outputs read back written 1/0 sequences, and open inputs followed pull-up and pull-down switches within 100 µs.
- **Edge interrupts.** Because mux 14 is input-only, the unloaded test toggled internal pull-up and pull-down 1,000 times, delivering all 1,000 edges with zero loss both idle and with CPU load tasks on every core. Handler-stamp to task-wake latency was 7.6 µs median (7.8 µs p99) idle (excluding the first eight samples affected by an earlier diagnostic delay in the test harness) and 7.8 µs median (8.2 µs p99, 8.3 µs max) under all-core load. Pull-call to handler latency (108 µs p50) was dominated by pin-manager locking and pad charging. Separate timed waits from 20 µs to 30 ms woke from `WFI` within 2.8 to 4.1 µs late regardless of sleep duration while core 0 kept its tick.

## Limits

- Pull-driven edges do not qualify external-signal latency, hardware debounce, or PD-bank electrical thresholds.
- Header pads use 3.3 V logic and require an external level translator for 5 V peripherals.
- Pad watching and `ss_pwm_capture` poll inside `os-hio` up to the caller's timeout (PWM0 has GIC interrupt ID 67, though capture currently polls to keep the 16-bit counter wrap bound tight against unmeasured capture-interrupt latency).
