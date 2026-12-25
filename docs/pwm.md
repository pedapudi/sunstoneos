# PWM0, the fan and the status LED

The OS Pulse-Width Modulation (PWM) service in `apps/os/hio.c` ([header GPIO and PWM design](designs/header-gpio-pwm.md), [`include/sunstone_pwm.h`](../include/sunstone_pwm.h)) drives PWM0 channels 0–4 on header pads PD0–PD4 and channel 5 on the off-header fan pad PD5 (`SS_PWM_FAN`). `apps/fan-pwm` drives PD5 at 40 kHz (a 600-tick period at 24 MHz) and passed register-level open/close qualification on board 3-3 ([buses and RTC status](status/buses-rtc.md#pwm-and-adc)). No thermal policy controls the fan yet.

The [halt supervisor](../apps/os/cpu-return.c) requests always-on pad PL7 as an active-high GPIO output and toggles it at 1 Hz, leaving the pin untouched if inherited state blocks the lease. Alternate `S_PWM0` output on PL7 is not implemented. The [board wiring audit](board-wiring.md) holds the canonical routing for the fan switch, status LED, header PWM, display PWM, and ADC nets, with archived source hashes and sheet renders under `~/.cache/sunstoneos/evidence/pwm-adc-topology-20261018/`.

## Electrical observations have limited meaning

Schematic sheet 6 ties PMIC switched output `SWOUT2` (from DCDC1) to `VCC-PD`, `VCC-PL`, `VCC-IO`, and `VCC-PE`, and the SoC bank detector confirms 3.3 V on bank PD ([header logic level](board-wiring.md#the-40-pin-header-uses-33-v-logic)). The fan connector receives 5 V through `R88`, and sheet 5 places nominal `R89 = 10 kΩ` between PD5 and N-channel MOSFET `Q2`'s gate.

- **Input pull-down does not prove the fan is off.** At 3.3 V pad supply, the SoC input-low limit is 0.99 V ($0.3 \times V_{CC}$, A733 datasheet Table 5-3), while `Q2`'s minimum gate threshold is 0.45 V at 250 µA. Reading logic 0 on a pulled-down input therefore cannot guarantee `Q2` is turned off.
- **Output low stays below threshold nominally.** The GPIO output-low limit is 0.2 V. Adding `Q2`'s 5 µA maximum gate leakage across nominal 10 kΩ (`50 mV`) gives 0.25 V, excluding resistor tolerance and transient gate charge. Physical waveform, discharge time, off-current, and fan behavior still require instrument capture.
- **PL7 low does not guarantee LED off.** PL7 drives the status LED through `R86`, while DCDC1 also feeds the same LED through `R85`. Visible LED toggling remains unverified.

## Source adaptation

The PWM register layout and enable sequence are adapted under GPL terms from pinned Orange Pi U-Boot `sunxi_pwm.c` and `sunxi_pwm.h`, rewritten to fit the shared FreeRTOS owner, deadlines, and retained failure state without U-Boot or Linux at runtime. Cycle mode, period readiness, and enable ordering follow A733 User Manual V1.00 §§18.7.6.2 and 18.7.8.25, and GPIO rules follow §18.14. Electrical limits come from `A733_Datasheet_V0.93.pdf` (§5.4, Table 5-3), schematic sheets 5–6, and the [WNM2021-3/TR datasheet](https://www.lcsc.com/datasheet/C239556.pdf).
