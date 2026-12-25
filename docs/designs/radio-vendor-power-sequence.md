# Radio power sequence and supply topology

**Status.** Implemented and board-qualified for power-on, scanning, Wi-Fi/Bluetooth operation, and readback shutdown on ports 3-1 and 3-3 ([status/radio.md](../status/radio.md), `tools/evidence.py table radio`). Physical failure-injection return and the optional version-4 PM2 Bluetooth reset route remain open.

This document records the AIC8800D80 supply wiring, the vendor Linux power-on order, and how [drivers/net/a733_radio_platform.c](../../drivers/net/a733_radio_platform.c) reproduces it safely.

## Module supplies and control lines

Schematic V1.2 sheet 14 supplies module U5 from two power nets. `VCC-3V3-WIFI` feeds VBAT through a ferrite bead from DCDC1 (always enabled at selector code 23, 3.3 V, [power.md](../power.md)). `VCCIO_1V8_WIFI` feeds VDDIO and all six SDIO pull-ups at 1.8 V. Control lines are PM1 (`WL_REG_ON`, active high), PM0 (`WL_HOST_WAKE`), and PM2 (shared `BT_RST_N` via R61 and `LPO` via R1130).

## The vendor kernel enables two 1.8 V supplies, then PM1

In `sun60i-a733-orangepi-zero3w.dts` (`&rfkill`), both `wlan` and `bt` name `axp8191-bldo5` and `axp8191-cldo1` at 1.8 V (`1800000` µV, selector code `13` / `0x0d` in both U-Boot and Linux under `500 mV + 100 mV × code`). Neither node names DCDC1 or DCDC8. Combining `sunxi-wlan.c` and `aicsdio.c` produces six steps.

1. At probe, configure PM1 low (and PM2 low in the Bluetooth helper).
2. Configure SDC1 pins PG0–PG5 to function 2 with pull-ups (20 mA drive on PG0, 10 mA on PG1–PG5).
3. In `aicbsp_platform_power_on()`, clear host DDR50 and call `sunxi_wlan_set_power(1)`.
4. For BLDO5 then CLDO1, set 1.8 V, verify readback, and enable the output (1 ms ramp delay). CLDO1 is `regulator-boot-on` and `regulator-always-on`, while BLDO5 starts off.
5. Wait 10 ms, then drive PM1 high.
6. Wait 50 ms, then enumerate SDIO (CMD5, CMD3, CMD7, and CCCR reads).

DCDC1 stays on throughout and is never written by the radio driver.

## Why DCDC8 is outside the radio path

Schematic sheet 2 lists DCDC8 as reserved `VDD-DRAM`, and sheet 6 leaves net `DCDC8` unconnected on all other sheets. Sheet 2 assigns CLDO1 to `VCC-PM`, `VCC33-18-USB`, and `VDD18-LPDDR`. In Linux, DCDC8 supplies only UFS VCCQ and one I2C bank. The disputed DCDC8 selector (code 100) therefore has no bearing on radio admission, and the platform refuses any topology naming DCDC8.

Two schematic omissions remain. Sheet 14 does not draw the upstream source of `VCCIO_1V8_WIFI`, and `VCC-PG` has no schematic supply label (the device tree annotates BLDO5 as `vcc-pg`). Enabling both BLDO5 and CLDO1 at 1.8 V covers either assignment.

## PG voltage detection and the first-run guard

`GPIO_POW_VAL` (`0x02000048`) bits 13:12 report bank PG's detected voltage (`10` = 3.3 V, `11` = 1.8 V, `00`/`01` = Invalid, A733 User Manual V1.00 section 18.14.6.2). `GPIO_POW_MOD_SEL` (`0x02000040`) stays at its adaptive-mode reset value (`0x01155550`). PM uses `SGPIO_POW_VAL` and `SGPIO_POW_MOD_SEL`.

Board observations read PG as `11` (1.8 V) both when BLDO5 is enabled and when BLDO5 is disabled (`docs/evidence/radio.jsonl`), so the detector does not identify which 1.8 V regulator feeds PG. The [first-run guard](radio-service-stages.md#the-first-run-guard-stops-before-any-write-unless-the-board-matches) therefore rejects only `10` (3.3 V, which would conflict with 1.8 V BLDO5) while recording all four pad-power words.

## Native power-on and shutdown sequences

`a733_radio_platform_poll()` reproduces the vendor order with identical 10 ms and 50 ms delays.

1. Lease SDC1 clocks and rails (BLDO5 exclusive, DCDC1 and CLDO1 shared).
2. Read DCDC1, BLDO5, and CLDO1 asynchronously via `a733_pmic`. Require DCDC1 enabled at 3.3 V, CLDO1 enabled at 1.8 V, and BLDO5 either off or enabled at 1.8 V (any other BLDO5 voltage refuses with no writes).
3. Mask INTID 194, acquire pins with PM1 driven low and PG0–PG5 on function 2.
4. If BLDO5 is off, call `a733_pmic_submit_power_on()` to write selector code 13 (preserving bits 7:5), read back, set enable register `0x21` bit 2, and read back. CLDO1 and DCDC1 are never written.
5. Re-read all three supplies to verify every rail enabled at its target voltage.
6. Wait 10 ms, drive PM1 high, wait 50 ms, enable the SDC1 clock, and enumerate.

**Orderly stop and failure shutdown.** On OS stop (`a733_radio_platform_stop`), the platform drains the single accepted SDIO or PMIC operation within the shared 3 s return deadline, waits for Bluetooth to close UART1 (and asserts PM2 low only when a version-4 `a733_radio_bluetooth_stop` contract is present, [bluetooth-return.md](bluetooth-return.md)), drives PM1 low, stops the SDC1 controller and descriptor DMA, retires INTID 194, gates and resets SDC1, and disables BLDO5 when proven enabled, reading back every step.

On a post-power-on fault, failure shutdown runs the same off sequence (PM1 low, INTID 194 retired, SDC1 clocks gated and reset, BLDO5 off) with readbacks inside a 2 s bound. Because BLDO5 powers only the radio, turning it off leaves other OS services untouched. When every readback matches (`a733_radio_platform_clean()`), the radio quiesce step reports `DONE` and returns the failure inside the decoded radio record. Any missed readback retains `FAULT`. The Crypto Engine is a separate OS service with its own `ce_close()` quiesce step ([apps/os/ce.c](../../apps/os/ce.c)).

## Remaining differences from the vendor kernel

- **PM2 preserved.** Without an explicit Bluetooth stop contract, SunstoneOS leaves PM2 unchanged because R1130 routes PM2 to `LPO`.
- **PM0 wake.** SunstoneOS samples PM0 by polling and does not configure a GPIO wake interrupt.
- **CMD11 omitted.** SunstoneOS reaches 200 MHz SDR104 directly on the fixed 1.8 V bus without implementing CMD11 voltage switching ([radio-sdio-sdr104.md](radio-sdio-sdr104.md)).
- **`GPIO_POW_MOD_SEL`.** Both Linux and SunstoneOS leave `GPIO_POW_MOD_SEL` at its boot-inherited value.
