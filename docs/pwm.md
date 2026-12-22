# PWM0, the fan and the status LED

The OS header GPIO and PWM service (`apps/os/hio.c`,
[design](designs/header-gpio-pwm.md)) programs the controller's channels in cycle
mode. It drives channels 0 to 4 on the header pads
PD0 to PD4, and channel 5 on the fan's PD5. The board description lists PD5 at
position 0, which applications name as `SS_PWM_FAN` (include/sunstone_pwm.h);
`apps/fan-pwm` runs it at 40 kHz, the 600-tick period that the retired
standalone fan image chose. The [halt supervisor](../apps/os/cpu-return.c) requests PL7 as an
active-high GPIO and alternates its level once a second. It leaves the pin
alone if the inherited state prevents a lease. No thermal policy drives the fan.
Waveform, gate voltage, discharge time, off-current and visible LED behavior
need physical qualification.

The [board wiring audit](board-wiring.md) is the canonical routing and
population record. It accounts for the fan switch, LED, exposed header routes,
optional display waveform and ADC connections. Its source hashes and rendered
sheets are preserved under
`~/.cache/sunstoneos/evidence/pwm-adc-topology-20261018/`.

## Electrical observations have limited meaning

The schematic's sheet 6 connects SWOUT2, the PMIC's switched DCDC1 output, to
VCC-PD, VCC-PL, VCC-IO and VCC-PE, and the SoC's bank detector reports the PD
bank at 3.3 V ([header logic level](board-wiring.md#the-40-pin-header-uses-33-v-logic)).
The fan's separate 5 V source reaches its connector through R88. Sheet 5
places nominal R89 = 10 kilohms between PD5 and Q2's gate.

At the 3.3 V pad supply, the input-low limit is 0.99 V (0.3 × VCC, A733
datasheet Table 5-3); Q2's minimum threshold is 0.45 V at 250 microamps. An
input pull-down and digital-low sample therefore cannot establish Q2 off. The
GPIO output-low limit is 0.2 V. Using
nominal R89 and Q2's 5 microamp maximum gate leakage gives a 50 mV drop, or
0.25 V including that output-low limit. This estimate excludes resistor
tolerance and transient gate charge. Threshold voltage is not an off-current
guarantee; physical capture must qualify discharge and actual fan behavior.

PL7 feeds the LED through R86 while DCDC1 feeds the same LED through R85.
A requested GPIO-low state therefore does not necessarily mean optical off.
GPIO LED control does not implement the pin's alternate S_PWM0 mode.

## Source adaptation

The native driver preserves GPL terms for the register layout and ordering
adapted from pinned Orange Pi U-Boot `sunxi_pwm.c` and `sunxi_pwm.h`.
Its FDT/global synchronous lifecycle cannot enforce the required common
FreeRTOS owner, deadlines or retained failure state. No U-Boot or Linux runtime
is required. A733 manual sections 18.7.6.2 and 18.7.8.25 define cycle mode,
period readiness and enable ordering; section 18.14 defines GPIO behavior.
Electrical references are `A733_Datasheet_V0.93.pdf`, section 5.4/table 5-3,
schematic sheets 5–6 and the
[WNM2021-3/TR datasheet](https://www.lcsc.com/datasheet/C239556.pdf).
