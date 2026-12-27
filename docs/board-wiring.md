# Board wiring and physical recovery

The manufacturer publishes a V1.2 schematic, a component-position drawing and a
V1.0 user manual, pinned by hash and URL in [sources.lock.json](../sources.lock.json).
The [manufacturer's support page](http://www.orangepi.org/html/hardWare/computerAndMicrocontrollers/service-and-support/Orange-Pi-Zero-3W.html)
(HTTP only because HTTPS was unreachable) links the
[schematic folder](https://drive.google.com/drive/folders/199S7SkbqVDjMpPT7tkcbBX6kmbfnz94r)
and [manual folder](https://drive.google.com/drive/folders/1ExSLqUoKxfNj2n8demccJj07aOQpTBW1).
Downloads stay outside Git under `~/.cache/sunstoneos/sources/board-documents/`.
Wiring diagrams describe the documented board and still require physical
verification on attached hardware.

```sh
python3 tools/fetch-sources.py board-schematic board-position board-manual
```

## BOOT and GND provide a physical FEL input

The board exposes test pads beside the mini-HDMI connector rather than a BOOT
button. Per the [manual](https://drive.google.com/file/d/1R1MC9erKTztd87GvJ_UFE132x6KgPATe/view)
(section 2.9, printed pages 34–35, PDF pages 41–42), BOOT is nearest the HDMI
connector, GND is next toward the board edge and the third pad is PWRON (unused
for FEL). Schematic sheet 5 routes BOOT through R84 (1 kΩ) with C267 (1 nF) to
ground, and sheet 8 connects the FEL net to SoC ball 1W1 (input with internal
pull-up).

[Captured ROM analysis](watchdog.md) shows that four consecutive low samples of
bit 8 at `0x03000024` (observed high as `0x101`) force FEL before storage boot.
Physical pad assertion has not been tested and is deferred while no contact
fixture is attached. USB power-control investigation is closed (read-only notes
remain under `~/.cache/sunstoneos/evidence/recovery-power-20261017/`).

Prepare a future protected watchdog reset trial in four steps.

1. Disconnect power, confirm the board matches the manual's pad layout and
   attach a removable connection between BOOT and GND.
2. Reconnect USB on port `3-1` with the microSD card preserved.
3. Run the read-only input check below and require four low samples before any
   watchdog-reset trial, keeping the connection in place through the trial.
4. Disconnect power before removing the connection.

```sh
python3 tools/check-fel-input.py \
  --fel "$HOME/.cache/sunstoneos/build/sunxi-a733/sunxi-fel" \
  --rom "$HOME/.cache/sunstoneos/evidence/rom-copy-20261016-084055/physical-rom.bin"
```

[`check-fel-input.py`](../tools/check-fel-input.py) verifies the pinned ROM
bytes, saves and restores its SRAM workspace, samples the input four times
without enabling a watchdog, exits 2 on any high sample and stops on transport
errors. [`checks/fel-input.py`](../checks/fel-input.py) covers host cases
(raw evidence in `~/.cache/sunstoneos/evidence/fel-input-preparation-20261016/`).

## TYPEC24 has a documented DisplayPort route

Schematic V1.2 sheets 10–11 label TYPEC24 "TypeC DP Port" and route four
high-speed COMB0 pairs to it. TYPEC16 carries USB0 and input power with its
Sideband Use (SBU) pins unconnected.

| Sheet-10 net pair | Sheet-11 path | TYPEC24 pins (P/N) |
| --- | --- | --- |
| `COMB0-LANE0-P/N` | C223/C224, `TX-1P/N` | A2/A3 |
| `COMB0-LANE1-P/N` | `RX-1P/N` | B11/B10 |
| `COMB0-LANE2-P/N` | `RX-2P/N` | A11/A10 |
| `COMB0-LANE3-P/N` | C226/C227, `TX-2P/N` | B2/B3 |

SoC `DP-AUXP/N` (balls A24/B24) connect to TYPEC24 SBU1/SBU2 (A8/B8) through
C221/C222. The `DP-HPD` ball (`1A15`) is unconnected, so hot-plug detection
(HPD) comes through Type-C Power Delivery rather than a dedicated wire. The
manual advertises DP 1.4 (pages 2, 8 and 38), and the
[exact-board device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60i-a733-orangepi-zero3w.dts#L401)
defines COMB0 orientation switching (lines 401–428), DP alternate-mode SVID
`0xff01` (lines 2630–2636) and `allwinner,drm-dp` (lines 2829–2845). Physical
Type-C negotiation, COMB0 USB3 exclusion, link training and scanout remain
unqualified.

## Audio and camera routes are independent of mimus

Schematic sheets 14 and 18 separate external header Inter-IC Sound (I2S) audio
from the Bluetooth module's Pulse Code Modulation (PCM) bus. No microphone is
attached, and external header electrical operation remains untested.

| Audio signal | Documented route |
| --- | --- |
| External I2S0 master clock | Header pin 7, PB4 |
| External I2S0 bit clock | Header pin 12, PB5 |
| External I2S0 frame clock | Header pin 35, PB6 |
| External I2S0 input | Header pin 38, PB8 |
| External I2S0 output | Header pin 40, PB7 |
| Bluetooth PCM input to SoC | Module PCM_DOUT to I2S1_DIN0 |
| Bluetooth PCM output from SoC | I2S1_DOUT0 to module PCM_DIN |
| Bluetooth PCM clocks | I2S1_BCLK and I2S1_LRCK to module PCM_CLK and PCM_SYNC |

Radio module U5 (`CDW-20800D8-00`) connects Wi-Fi over four-bit SDIO and
Bluetooth over UART1 (PG6–PG9 with RTS/CTS), wake/reset lines and I2S1. Because
header pins 29/31 (PE12/PE13) share the same UART1 controller, header UART1 and
Bluetooth cannot run concurrently. UART2 (PB0/PB1) routes to pins 11/13, and
UART6 (PE0/PE1) shares pins 24/23 with SPI3 CS0 and clock ([UART record](uart.md)).

Sheet 13 routes four MIPI CSI-2 data lanes, one clock pair and `VCC_3V3_CSI` to
each 22-pin camera socket. CAM1 uses MCSIA, TWI11 and PE5/PE6, and CAM2 uses
MCSIB, TWI9 and PE9/PE10. Always verify pinout, voltage and ribbon orientation
before powering a camera module. Sheet 17 routes four MIPI DSI1 lanes, clock,
backlight PWM, display reset, tearing-effect sync, power enable, touch signals,
TWI12 and ADC4 to the 30-pin LCD connector. Panel selection remains open.

## Current boards have no populated eMMC or UFS

Neither attached board has eMMC or UFS chips populated, even though the
schematic and manual document those optional footprints. Do not probe absent
eMMC or UFS devices. MicroSD cards remain governed by the storage rules in
[docs/goal.md](goal.md#preserve-recovery-and-storage). Shared header functions on sheets 5–18 (including fan
PWM, status LEDs, reset and power-on pads) require explicit pin ownership.

## The 40-pin header uses 3.3 V logic

Every signal pin on the 40-pin header belongs to pad bank PB, PD, PE or PL, all
supplied at 3.3 V from the PMIC's `SWOUT2` (`DCDC1` switched output `DC1SW2`,
sheet 6 and sheet 18 `18_EX_GPIO`). Direct connections require 3.3 V logic, and
5 V peripherals need level translators.

The A733's supply-level detectors confirm 3.3 V on hardware. Before every
launch, `tools/board_state.py` reads `GPIO_POW_VAL` (`0x02000048`, User Manual
V1.00 §18.14.6.2), which returned `0x020FF980` across all 2,855 runs on ports
3-1 and 3-3 through 2026-12-20. PC, PE and PK encode `00 = 1.8 V` and
`01 = 3.3 V`, while the other banks encode `10 = 3.3 V` and `11 = 1.8 V`.

| Bank supply | Bits | Field | Level |
| --- | --- | --- | --- |
| VCC-IO (PB) | 25:24 | 10 | 3.3 V |
| VCC-PK | 21:20 | 00 | 1.8 V |
| VCC-PJ | 19:18 | 11 | 1.8 V |
| VCC-PH | 15:14 | 11 | 1.8 V |
| VCC-PG | 13:12 | 11 | 1.8 V |
| VCC-PF (microSD) | 11:10 | 10 | 3.3 V |
| VCC-PE | 9:8 | 01 | 3.3 V |
| VCC-PD | 7:6 | 10 | 3.3 V |
| VCC-PC | 5:4 | 00 | 1.8 V |

In the always-on pin controller, `SGPIO_POW_VAL` (`0x07025348`, §18.14.7.21)
read `0xE` on port 3-1 (`1797786214473072305-dbcc1498`), confirming PL at 3.3 V
(`10`) and PM at 1.8 V (`11`, CLDO1). `SGPIO_POW_MOD_SEL` (`0x07025340`) read
`0x000AAAAA`, matching PL's 3.3 V supply. Sheet 2's power-sequence table lists
PD and PE at 1.8 V under BLDO2 and BLDO1, which contradicts both sheet 6 and
the live register measurements (where PE reads 3.3 V and PK reads 1.8 V).

| Header pins | Pads | Bank | Level |
| --- | --- | --- | --- |
| 3, 5, 7, 11, 12, 13, 35, 38, 40 | PB3, PB2, PB4, PB0, PB5, PB1, PB6, PB8, PB7 | PB (VCC-IO) | 3.3 V, measured |
| 8, 10 | PB9, PB10 (UART0 console), through 1 kΩ (R82, R83) | PB (VCC-IO) | 3.3 V, measured |
| 22, 32, 33, 36, 37 | PD0, PD1, PD3, PD2, PD4 | PD | 3.3 V, measured |
| 15, 19, 21, 23, 24, 26, 29, 31 | PE11, PE2, PE3, PE1, PE0, PE4, PE12, PE13 | PE | 3.3 V, measured |
| 16, 18, 27, 28 | PL2, PL3, PL5, PL4 | PL | 3.3 V, measured |

At 3.3 V (A733 datasheet Table 5-3), thresholds are `VIH >= 2.31 V`,
`VIL <= 0.99 V`, `VIN <= 3.63 V`, `VOH >= 3.0 V` and `VOL <= 0.2 V`. Header
pins 1 and 17 supply `VCC_3V3_EXT` (0.5 A max from DCDC1), and pins 2 and 4
connect to the 5 V rail (2 A in, 0.5 A max out).

## PWM outputs and analog inputs have specific board uses

- **Fan PWM.** PWM0 channel 5 routes through PD5 (3.3 V PD bank) to transistor
  Q2, while the fan header receives 5 V through R88. Stopping PWM alone does
  not prove Q2 is off until final pin level and electrical behavior are
  qualified.
- **LED and LCD PWM.** The status LED uses PL7 (`S_PWM0` channel 5, overriding
  a conflicting `PWM0-7` label on sheet 5). The LCD connector exposes PWM1
  channel 7 on PJ25 pin 17.
- **GPADC.** The General-Purpose Analog-to-Digital Converter routes board
  straps and ID dividers (do not inject external signals or alter straps).

| Channel | Board connection |
| --- | --- |
| GPADC0 | Boot-selection resistor network |
| GPADC1 | DDR-parameter selection divider |
| GPADC2 | Board-identification divider |
| GPADC3 | USB upgrade and COMB1 selection divider |
| GPADC4 | LCD selection input, display connector pin 21 |
| GPADC5–6 | Unconnected |
| GPADC7 | No route shown (manual describes seven pads despite eight kernel entries) |

The Low-Resolution ADC (`LRADC0`) has a 10 kΩ pull-up (R23) to AVCC (`CLDO3`)
with no key ladder fitted, and the PMIC's GPADC pin is unconnected. Per
[lradc-sources.json](../drivers/adc/lradc-sources.json), Manual §18.13.1
specifies a 1.8 V supply with a 0–1.35 V input range, and Datasheet §5.7 gives
1.286 V as maximum full-scale (`LEVELB`). Because the 1.8 V pull-up exceeds
both limits with no documented idle overrange tolerance, keep LRADC disabled
until electrically assessed. Datasheet V0.93 §5.3 leaves GPADC supply bounds
unspecified, so native sampling must verify CLDO3 independently and report raw
codes until calibrated. Source hashes and circuit references remain in
`~/.cache/sunstoneos/evidence/pwm-adc-topology-20261018/audit.json`.
