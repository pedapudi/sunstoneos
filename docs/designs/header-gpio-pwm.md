# Header GPIO and PWM classes

Two classes give an application the 40-pin header's PD pads through `include/sunstone_gpio.h` and `include/sunstone_pwm.h`, for any use of a pad: a sensor's interrupt line, a chip select, a motor driver's enable, a backlight, a servo, an indicator. The classes are implemented in `apps/os/hio.c`, qualified on the board with nothing attached to the header, and have no manifest declaration: an application names the header position at open.

## Interface and ownership

- **Pins.** The board description (`drivers/board/orangepi_zero3w.c`) offers header positions 22, 32, 36, 33 and 37: pads PD0 to PD4, whose function 7 is PWM0 channels 0 to 4 (manual tables 18-26 and 18-27, schematic sheet 17). Their other functions are display data lines that the board does not use. The PD bank is supplied at 1.8 V (BLDO1); the service changes no rail.
- **One owner.** The OS owner task (`os-hio`, core 0) runs every register operation: the pin lease and configuration through the pin manager (`drivers/pinctrl/a733_pins.c`), the PWM0 clock lease and the channel registers. The application's calls return at once (1 done, 0 repeat after `ss_pin_wait`, -1 refused). A pin is held from open to close and goes back in the state it inherited.
- **GPIO.** An input, an output, or an edge-interrupt input (function 14) with a pull, a drive strength and, for the output, the first level. The pad's level is read through its data register. A change of pull goes through `a733_pins_set_pull_banked`, which keeps the manager's record of the pin in step: a pull written behind the manager makes the release fail verification and the manager retains the pin.
- **Edge interrupt.** The line is GPIOD non-secure (INTID 105), enabled at the first edge pin's open. The handler acknowledges the leased pins' status bits, stamps each edge with the system counter and the pad level, stores it in a ring the OS takes from the memory ledger (read-write for the application) and wakes the application. It touches no manager state.
- **PWM.** `ss_pwm_open` rounds the period and active time to the 24 MHz tick with a prescale of 1 to 256 and 1 to 65536 steps (83 ns to 700 ms), takes the PWM0 clock lease (the controller as a whole, while any channel is open) and releases the gate and reset to the state they had when the last channel closes. The channel is programmed with its clock gate open, the pad takes function 7 with the channel disabled, then the channel starts. `ss_pwm_set` changes the period and active time in place. `ss_pwm_info` reports what was programmed and the registers as read back.

## Qualification

`apps/pin-rt` ran on the board with nothing attached (record `1796807477880961785-f10ea54f` in [buses-rtc.jsonl](../evidence/buses-rtc.jsonl), with the runs that led to it).

- **PWM output, register level: qualified.** Eight waveforms on header 33 (PD3, channel 3), 10 us to 2 ms periods, duty 10 to 90 percent: PER, PCR, PPR and PCGR read back exactly as written, and the programmed period and active time equal the request to the tick. The pad is returned to its inherited state at close.
- **The pad was not observed independently.**
  - The data register does not follow the pad in function 7: a back-to-back watch of 600 us to 12 ms saw no edge in any of the eight waveforms.
  - The channel's capture input latched the low time: the rising edge after a falling edge, with the falling edge restarting the counter, read the programmed low time plus 3 ticks (125 ns) for every waveform, from 123 ticks to 24003 ticks.
  - The other latches did not behave. With both edges enabled to restart the counter the falling-edge latch read 3; with one restart edge it read 3 again and the rising-to-rising latch read the low time, which cannot be the period; with no restart edge, the latch flags re-set at once with stale values and the counter register read 0 to 3 at every latch. The capture counter is the channel's own counter (the manual says the channel's PCNTR starts to work when capture is enabled), and the capture disturbs or shares what generates the output.
  - So the low-time latch is supporting evidence that the waveform reaches the capture's input at the programmed low time, but the period and duty at the pad have not been measured; that needs an external instrument or a second pad.
- **GPIO: qualified.** An output reads back the 1, 0, 1, 0 written. An input with nothing attached reads 1 with the pull-up and 0 with the pull-down, and the pad follows a pull switch within the 100 us after it. The pad data register's level under function 7 is not the pad.
- **Edge interrupt: qualified.** The pad's own output cannot drive its edge interrupt: function 14 is an input function. With nothing attached the pull resistor is the only source, so each edge is made by switching the pull between up and down. 1000 toggles gave 1000 events at the right level, none lost, idle and with a load task on every core. The handler stamp to application wake is 7.6 us at p50 and 7.8 us at p99 (8.3 us at the maximum under load, where the idle run had its first event at 72 us in every run: the interrupt's first delivery after open). The time from the application's pull call to the handler's stamp, 108 us at p50 and 111 us at p99, is dominated by the owner task's pin-manager call and does not separate the pad's rise or the interrupt entry.

## Limits

- No edge was driven by anything but the pull resistor, so the edge interrupt's latency from a real external signal, the debounce setting and the PD bank's logic thresholds are unqualified.
- The pads are 1.8 V: a 3.3 V peripheral needs a level shifter, which the header does not provide.
- The capture is a diagnostic that holds the owner task for its waits; the PWM watch likewise.
