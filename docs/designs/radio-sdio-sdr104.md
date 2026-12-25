# Radio SDIO at SDR104 design

**Status.** Implemented and board-qualified at 200 MHz SDR104 with CMD19 tuning on ports 3-1 and 3-3 ([radio-platform.md](../radio-platform.md), [status/radio.md](../status/radio.md), `tools/evidence.py table radio`).

At 25 MHz four-bit default speed, the SDIO bus ceiling is 100 Mbit/s raw (about 74 Mbit/s measured upload). SDR104 at 200 MHz raises raw bus bandwidth eightfold to 800 Mbit/s, matching the vendor's operating point for the AIC8800D80 module.

## Fixed 1.8 V signaling requires no rail change

The module's SDIO lines already operate at 1.8 V from power-on, so moving to SDR104 writes no PMIC regulator and changes no pad voltage.

- **Board wiring and supplies.** Schematic V1.2 sheet 14 connects module VDDIO and all six SDIO pull-ups to `VCCIO_1V8_WIFI`. The board device tree assigns BLDO5 (`VCC-PG`, SDC1 pins) and CLDO1 (`VCC-PM`), both at 1.8 V, to the radio.
- **Vendor no-op switch.** The Linux SDC1 node sets `sunxi-dis-signal-vol-sw` and names no `vqmmc-supply`, making `sunxi_mmc_signal_voltage_switch()` (`sunxi-mmc.c`) return immediately without touching regulators or pad bias.
- **Shared rails.** CLDO1 also powers LPDDR 1.8 V, and BLDO5 supplies bank PG. The platform never writes CLDO1 and enables BLDO5 at 1.8 V only when off ([radio-vendor-power-sequence.md](radio-vendor-power-sequence.md)).

## Vendor UHS sequence and how a fixed 1.8 V card behaves

In `drivers/mmc/core/sdio.c` (`mmc_sdio_init_card`), Linux runs six steps for a UHS-capable host (`sd-uhs-sdr25`, `sdr50`, `ddr50`, `sdr104`).

1. **CMD5 with S18R.** Set bit 24 in CMD5 to offer 1.8 V signaling. A card currently signaling at 3.3 V that supports switching replies with S18A (bit 24) set in R4.
2. **Optional CMD11.** Run CMD11 (`mmc_set_uhs_voltage`) only when S18A is set (card drives CMD and DAT[3:0] low, host stops clock >= 1 ms, switches I/O voltage, restarts clock, verifies DAT[3:0] high). Per SDIO 3.0 section 3.1.2, a card already powered at 1.8 V answers with S18A clear, and the host skips CMD11 while continuing steps 3 to 6.
3. **Four-bit width and UHS capabilities.** Enable 4-bit mode and read CCCR `0x14` (UHS modes) and `0x15` (driver strengths).
4. **Bus speed select.** Write `3` (SDR104) to CCCR `0x13` bits 3:1 and switch host timing.
5. **Clock.** `sunxi-mmc-v5p3x` asks for 416 MHz (`2 × 208` MHz), selects the nearest 400 MHz parent, and runs the card at 200 MHz (zero sample phases in `sunxi-dly-208M`).
6. **CMD19 tuning.** Sweep 64 sample delays (`execute_tuning_in_kernel`) and pick the midpoint of the widest passing window.

## Implemented native sequence and fallback

The fitted AIC8800D80 answers CMD5 with S18A clear and SDR104 supported in CCCR `0x14`, so [a733_radio_platform.c](../../drivers/net/a733_radio_platform.c) executes the fixed-1.8 V path directly at boot.

- **Parent clock and bus check.** The platform reuses the `PERI0 400 MHz` branch already leased for four-bit mode (producing the same 200 MHz card clock as `PERI1 400 MHz`, with `PERI0 300 MHz` offering a 150 MHz fallback when active). Because firmware is not yet loaded during platform startup, the post-tuning bus check compares FIFO CMD53 reads and a write of the common CIS and CCCR `0x10..0x13` against the 25 MHz reference.
- **CMD19 tuning and step-down.** At 200 MHz (and 150 MHz fallback), `sunxi_sdio_tune()` runs the 64-delay sweep (20 tuning blocks per delay, requiring a passing run of at least 12 delays) and verifies the CMD53 reference check. Any failure resets the controller in trial mode and steps down through 150 MHz, 50 MHz high speed, and 25 MHz default speed without requiring a power cycle.
- **Future CMD11 cards.** Because no CMD11 state exists yet, any card replying with S18A set stays at 50 MHz high speed (when SHS is set) or 25 MHz. Adding CMD11 later requires power-cycling via PM1 low for at least 10 ms on a failed switch while leaving BLDO5 and CLDO1 enabled.
