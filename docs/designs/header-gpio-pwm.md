# Header GPIO and PWM classes

Applications name a physical header position at open through
`include/sunstone_gpio.h` or `include/sunstone_pwm.h`. The
[board description](../../drivers/board/orangepi_zero3w.c) lists each pad.

## Interface and ownership

- **Input and output.** GPIO can lease any [3.3 V signal pin](../board-wiring.md#the-40-pin-header-uses-33-v-logic)
  except console pins 8 and 10. Close the bus or audio service using a pad before
  opening it as GPIO. Banks B, E and L still need physical GPIO tests.
- **Interrupts and PWM.** Only PD0 through PD4 at header positions 22, 32, 36,
  33 and 37 offer these modes on the header. Function 7 selects PWM0 channels
  0 through 4 respectively.
- **One owner.** The OS owner task (`os-hio`, core 0) runs every register operation: the pin lease and configuration through the pin manager (`drivers/pinctrl/a733_pins.c`), the PWM0 clock lease and the channel registers. A call sleeps until the owner has run it (1 done, -1 refused); calls from several tasks are served in order (`apps/os/device-owner.h`). A pin is held from open to close and goes back in the state it inherited.
- **GPIO.** An input, an output, or an edge-interrupt input (function 14) with a pull, a drive strength and, for the output, the first level. The pad's level is read through its data register. A change of pull goes through `a733_pins_set_pull_banked`, which keeps the manager's record of the pin in step: a pull written behind the manager makes the release fail verification and the manager retains the pin.
- **Timed output.** Set the inactive level at open. `ss_gpio_write_until` returns
  after the write. The pin owner restores the opening level on expiry or close.
  A successful ordinary write cancels expiry. A renewal replaces it.
  This is a software deadline. Scheduling and pin contention can delay it.
  Use independent protection where a late transition could cause harm.
  The owner refuses long watch and PWM capture diagnostics during a timed output.
- **Edge interrupt.** Opening the first edge pin enables the non-secure GPIOD interrupt (INTID 105).
  `ss_gpio_count` returns the number of serviced edges, the latest interrupt entry time in 24 MHz ticks
  and the number of dropped records. Each pending bit counts once. Physical edges can coalesce before
  the handler runs, so the maximum usable pulse rate still needs measurement. With `events = 0` the pin
  needs no ring. Otherwise the handler queues timestamp and level while space remains. A full ring drops
  the record and still counts the edge. The handler then advances one shared count and wakes every task
  in `ss_pin_wait`. Each task rechecks the pins it needs. The host model covers simultaneous waits by
  the main task and a worker. Physical timing for that case remains open.
- **PWM.** `ss_pwm_open` rounds the period and active time to the 24 MHz tick with a prescale of 1 to 256 and 1 to 65535 steps (83 ns to 699 ms), takes the PWM0 clock lease (the controller as a whole, while any channel is open) and releases the gate and reset to the state they had when the last channel closes. The channel is programmed with its clock gate open, the pad takes function 7 with the channel disabled, then the channel starts. `ss_pwm_set` changes the period and active time in place. `ss_pwm_info` reports what was programmed and the registers as read back.

## Qualification

`apps/pin-rt` ran on the board with nothing attached (record `1796807477880961785-f10ea54f` in [buses-rtc.jsonl](../evidence/buses-rtc.jsonl), with the runs that led to it).

- **PWM output, register level: qualified.** Eight waveforms on header 33 (PD3, channel 3), with periods from 10 µs to 40 ms and duties from 10 to 90 percent: PER, PCR, PPR and PCGR read back exactly as written, and the programmed period and active time equal the request to the tick. The pad is returned to its inherited state at close.
- **The pad was not observed independently.**
  - The data register does not follow the pad in function 7: a back-to-back watch of 600 µs to 60 ms saw no edge in any of the eight waveforms.
  - The channel's capture input latched the low time: the rising edge after a falling edge, with the falling edge restarting the counter, read the programmed low time plus three counts. For the 40 ms period and 10 ms active time, the divider of 15 gave 48,003 counts, or 30.001875 ms of low time. [Board evidence](../evidence/buses-rtc.jsonl)
  - The other latches did not behave. With both edges enabled to restart the counter the falling-edge latch read 3; with one restart edge it read 3 again and the rising-to-rising latch read the low time, which cannot be the period; with no restart edge, the latch flags re-set at once with stale values and the counter register read 0 to 3 at every latch. The capture counter is the channel's own counter (the manual says the channel's PCNTR starts to work when capture is enabled), and the capture disturbs or shares what generates the output.
  - So the low-time latch is supporting evidence that the waveform reaches the capture's input at the programmed low time, but the period and duty at the pad have not been measured; that needs an external instrument or a second pad.
- **GPIO: qualified.** An output reads back the 1, 0, 1, 0 written. An input with nothing attached reads 1 with the pull-up and 0 with the pull-down, and the pad follows a pull switch within the 100 us after it. The pad data register's level under function 7 is not the pad.
- **Edge interrupt: qualified.** The pad's own output cannot drive its edge interrupt: function 14 is an input function. With nothing attached the pull resistor is the only source, so each edge is made by switching the pull between up and down. 1000 toggles gave 1000 events at the right level, none lost, idle and with a load task on every core. From the application's call to the edge takes 88 us at p50: the call is 20 us, of which the pin manager's lock, checks and write are 11 us, and the rest is the pull resistor charging the pad. The handler stamp to application wake is 7.6 us at p50 and 7.8 us at p99 in the idle run, and 7.8 us and 8.2 us (8.3 us at the maximum) with a load task on every core. The idle run's first eight samples (indices 0 to 7) read 71 to 72 us, and the other 992 read 7.6 us at p50, 7.75 us at p99 and 7.79 us at the maximum: those eight were a defect of the test, whose diagnostic reads of the pad ran before the wait for the event, so the event was already waiting and the sample measured the diagnostic's own 100 us wait (the application had slept 0 us before the stamp in all eight). A core waking from `WFI` is not slow: a timed wait of 20 us to 30 ms on the application's core ends 2.8 to 4.1 us late whatever the length of the idle (record `1796807823782480705-ab818f58`), so no idle state with an exit latency showed up for sleeps up to 30 ms while core 0 kept its tick. A FreeRTOS tick fell inside the pull-to-wake window of 114 of the samples without making any of them slow. Whether the A55 cluster takes a deeper state when every core of it is idle was not tested: core 0 ran its tick throughout. The time from the application's pull call to the handler's stamp, 108 us at p50 and 111 us at p99, is dominated by the owner task's pin-manager call and does not separate the pad's rise or the interrupt entry.

## Limits

- No edge was driven by anything but the pull resistor, so the edge interrupt's latency from a real external signal, the debounce setting and the PD bank's logic thresholds are unqualified.
- The pads are 3.3 V: a 3.3 V peripheral connects directly, and a 5 V peripheral needs a level translator, which the header does not provide.
- Diagnostic capture and pad watching occupy the owner task while sampling, for no longer than the caller's timeout. PWM0 has an interrupt (GIC_SPI 35, INTID 67), so no hardware forces the polling; the capture polls because its wrap bound is the time of the last poll that saw the falling edge clear, which an interrupt wait would loosen by the interrupt's latency, unmeasured. A board run that measures the PWM0 capture interrupt's latency (the stamp in the handler against the edge) would settle it. Pad watching stops when the caller's array fills or its window ends. PWM capture uses the caller's timeout for each edge and stops before the 16-bit latch counter wraps after a falling edge.
