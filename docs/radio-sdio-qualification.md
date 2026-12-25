# SDIO bus qualification before radio firmware boot

Before uploading AIC8800D80 firmware on a new board revision or clock operating point, the SDIO data bus must pass both host admission checks and a bounded physical CMD53 data exchange. On the current Orange Pi Zero 3W boards (ports 3-1 and 3-3), one-bit 400 kHz enumeration, four-bit 25 MHz widening, and 200 MHz SDR104 operation with CMD19 tuning have already been demonstrated through the OS radio stages ([status/radio.md](status/radio.md), `tools/evidence.py table radio`).

## Why widening precedes firmware upload

Each firmware upload moves about 2.04 MB over SDIO when writing the Bluetooth patch table one word per command (or about 509 commands with `table_bursts` enabled, [radio-firmware.md](radio-firmware.md)). At the 1-bit 400 kHz enumeration rate, per-pair upload requires at least 46.7 seconds of raw bus time, exceeding early bootstrap bounds. Normal firmware owners therefore call `a733_radio_platform_four_bit()` before the first poll, and [a733_radio.c](../drivers/net/a733_radio.c) refuses to borrow a card that settles below four bits and 25 MHz.

## Host verification of the native SDC1 clock adapter

The native SDC1 clock callback admits only the implemented module-clock register encodings (initial `SYS_CLK24M / 30` and `PERI0`-backed four-bit operating points), requires the owner task to hold the shared register mutex, and preserves every unowned register bit. Parent PLL and shared-gate writes are refused.

[checks/radio-native-clock.py](../checks/radio-native-clock.py) runs the compiled AArch64 callback under Unicorn with modeled FreeRTOS state and MMIO across 24 cases. It verifies valid gate-off/source-change/gate-on transitions, preservation of nonzero unowned bits, and refusal of bad selectors, bad divisors, parent writes, and invalid task or mutex contexts. Each accepted module write performs one MMIO read, one MMIO write, and three `DSB SY` barriers (106 instructions at the identification clock, 104 instructions at the four-bit clock).

## Board prerequisites and bounded CMD53 check

When qualifying a new board revision or a new SDIO clock point, verify these prerequisites before enabling full firmware startup.

- **Pin and supply authority.** Verify PG0–PG5 (function 2), PM0 (input), PM1 (output low before power-on), preserved PM2, and the AXP8191 rail map (DCDC1 3.3 V, CLDO1 1.8 V, BLDO5 1.8 V) using [the first-run guard](designs/radio-service-stages.md#the-first-run-guard-stops-before-any-write-unless-the-board-matches) and [normal OS PM ownership](radio-platform.md#published-startup-and-inherited-boot-state).
- **Clock and fabric state.** Confirm inherited AHB, NSI, and MBUS dividers, enabled `STORE` and `MSI_LITE1` gates, disabled automatic SD-monitor gating, and an active `PERI0 400 MHz` branch. Confirm SDC1 starts with its local gate off, reset asserted, and INTID 194 masked and inactive.
- **Data-line verification with CMD53.** Because CCCR reads use CMD52 on the command line alone, they do not exercise the four data lines. Use stage limit 2 (`BOARD_RADIO_STAGE_IDENTITY` in [radio-service-stages.md](designs/radio-service-stages.md)) or the platform's built-in 25 MHz-versus-target CMD53 reference check ([radio-platform.md](radio-platform.md)) to verify four-bit data integrity before moving to stage 3 (firmware upload). Stage limit 2 issues the fixed bootstrap write (`0x40500058 = 0x40`) and both chip-ID reads (`0x40500000` and `0x00000004`) over padded 512-byte CMD53 transfers, then shuts down with readbacks.
- **Stop on first mismatch.** Stop at the first refusal, timeout, transport error, or identity mismatch and preserve the decoded `tools/radio_result.py` record before diagnosing the bus.
