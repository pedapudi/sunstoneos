# Radio SDIO operating points and physical admission

The vendor Linux configuration drives the AIC8800D80 over SDC1 in UHS-I (Ultra High Speed) SDR104 mode at a nominal 200 MHz card clock. SunstoneOS implements and has board-qualified this 200 MHz SDR104 path with CMD19 sample-delay tuning on ports 3-1 and 3-3 ([status/radio.md](status/radio.md), `tools/evidence.py table radio`). This audit records the vendor reference derivation, the remaining differences from Linux, and the read-only FEL register-observation list for bringing up new boards.

## The vendor reference targets SDR104 at 200 MHz

The published A733 kernel configuration enables `CONFIG_AW_MMC_V5P3X`, and the SoC device tree binds SDC1 (`0x04021000`) to `allwinner,sunxi-mmc-v5p3x`. The board device tree enables four-bit SDIO with SDR25, SDR50, DDR50, and SDR104 modes, `max-frequency = <208000000>`, kernel tuning, and `sunxi-dis-signal-vol-sw`. The AIC8800D80 driver likewise requests 208 MHz (the SDIO 3.0 SDR104 protocol ceiling).

For single-data-rate operation, `sunxi-mmc-v5p3x` requests twice the target card rate (416 MHz) from the 400 MHz and 300 MHz PLL parents, selects the nearest parent (400 MHz), and divides by two inside the controller to yield a 200 MHz card clock. Because `sunxi-dis-signal-vol-sw` is set and the board already supplies 1.8 V to `VCCIO_1V8_WIFI`, the vendor voltage-switch callback returns without modifying any regulator.

URLs, revisions, SHA-256 digests, licenses, and inspected line numbers for these host-side Linux references are pinned in [drivers/net/radio-sdio-reference-sources.json](../drivers/net/radio-sdio-reference-sources.json).

## Vendor UHS steps compared with SunstoneOS

[radio-platform.md](radio-platform.md) enumerates at 1-bit 400 kHz, widens to 4-bit 25 MHz, and then steps up through the bus speed table to 200 MHz SDR104 (falling back through 150 MHz, 50 MHz, and 25 MHz if tuning or the CMD53 bus check fails).

| Vendor reference step | SunstoneOS status |
| --- | --- |
| Read high-speed, UHS, and drive-strength capabilities (CCCR `0x13`–`0x15`) | Implemented and board-qualified at 25 MHz before speed selection |
| Negotiate 1.8 V signaling via CMD5 (S18R/S18A) and CMD11 | CMD5 sends S18R and records S18A. CMD11 is unimplemented because the fitted module boots at 1.8 V with S18A clear. A card answering S18A set stays at 50 MHz high speed |
| Set four-bit width, drive strength, and bus-speed select | Width and CCCR `0x13` bus-speed select are written with read-after-write. Driver strength stays at card default, matching Linux for hosts without driver-type overrides |
| Program v5p3x timing and clock parent | Implemented and board-qualified (`sunxi_sdio_retime`), using leased `PERI0 400 MHz / 1` (200 MHz card) or `PERI0 300 MHz / 1` (150 MHz card) |
| Tune SDR104 with CMD19 | Implemented and board-qualified (`sunxi_sdio_tune`, 64-delay sweep, 12-delay minimum window, followed by CMD53 reference check) |
| Deliver SDIO completion and card function interrupts (INTID 194) | Implemented with descriptor DMA and host-tested in [network-owner-events.md](designs/network-owner-events.md). Physical card-interrupt delivery after an empty status read remains open ([status/radio.md](status/radio.md#open-work)) |

## Read-only FEL observation of board registers

Schematic V1.2 routes PM2 through R61 to `BT_RST_N` and through R1130 to `LPO` with unconfirmed resistor population. Register reads cannot establish resistor population, continuity, pad voltage, or an oscillator waveform, and the AXP8191 PMIC sits behind I2C without FEL MMIO access. Even so, [apps/os/radio-facts.json](../apps/os/radio-facts.json) lets the coordinator read SoC identity (SID), speed-bin, APB/RTC clock routes, and PM/PG pin configuration safely before admitting a new board.

- **Prerequisites enforced by the list.** RTC reads run only when the RTC bus gate and reset bits are set. PIO reads run only when the expected APB clock route matches. No SDIO register is touched.
- **Latch limitation.** Reading PIO DATA reveals live GPIO output latches or input levels, never hidden latches for alternate-function pins.

The coordinator runs the read batch once per selected board with a fresh evidence directory. The reader holds the port lock, saves and verifies the 128-byte ROM scratch area, and stops on any transport failure.

```sh
SUNSTONE_USB_PORT=3-3 "$HOME/.cache/sunstoneos/venv/bin/python3" -B \
  tools/board-bundles-next-read.py apps/os/radio-facts.json \
  "$HOME/.cache/sunstoneos/evidence/radio-facts-3-3-ATTEMPT"
```

Expected output is `complete=true` and `scratch_restored=true` in `session.json`, matching the board's saved SID and speed-bin word (`0x496` and SID `32c05100 4c004900 58a30214 40892413` on port 3-3, `0x495` and SID `32c05100 4c004900 58a30214 40792413` on port 3-1). Any skipped word requires an explanation before admitting that board. Physical inspection or an authoritative fitted BOM remains necessary to confirm R61/R1130 population and any required LPO waveform.
