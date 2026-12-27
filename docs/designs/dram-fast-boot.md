# Design — shorter cold boot by reusing DRAM training

**Status** — Analysis complete and capture tooling board-used. The adopted path (register restore) is board-qualified for the FEL RAM-only flow and measured on port 3-3 for microSD card boots ([DRAM training restore](dram-training-restore.md)). Measurements and predictions live in [dram-fast-boot.jsonl](../evidence/dram-fast-boot.jsonl).

Every cold start trains 12,288 MiB of LPDDR5 at four operating frequencies in about 5.1 s, dominating cold-boot time. Addresses written `0x5xxxx` refer to load addresses in the pinned `boot0` (SHA-256 `829ea8e3…`), with curated facts in [`boot0-tables.json`](../vendor-firmware/data/boot0-tables.json) under `dram_training_controls`. See [boot0 analysis](../vendor-firmware/boot-rom-and-boot0.md#dram-training) and [boot.md](../boot.md#ddr-initialization-and-ram-transfer) for loader background.

Key concepts used below are defined first.

- **P-state.** One trained DRAM operating frequency. `boot0` trains P-state 0 at 2,040 MHz and P-states 1, 2 and 3 at 1,165, 816 and 408 MHz (`4 * 2040 / (byte_n(dram_tpr2) + 1)` with `dram_tpr2 = 0x13090603` at `0x559e4`).
- **Parameter block.** The `dram_para` table passed to `init_DRAM` (`0x49bdc`). Words 0–31 form the 128-byte block copied to the monitor header inside a 96-word boot parameter region (word 23 is `dram_tpr1`, word 27 `dram_tpr10`, word 30 `dram_tpr13`).
- **Training firmware.** Code loaded into the DRAM physical layer (PHY) embedded microcontroller to calibrate signal timings and reference voltages (`Vref`, stored in PHY registers and DRAM mode registers MR14 and MR15) for each P-state.

## P-state 0 training takes 4.4 s of the 5.1 s total

`boot0` trains in the order P-state 1, 2, 3, 0 (`0x559b0`–`0x55a2c`), printing `Training result is = 7` before each P-state's label. Across 58 logs from both boards (all reporting 12,288 MiB and `dram_tpr13 = 0x10065`), median intervals on `boot0`'s millisecond clock are listed below (`dram-fast-boot-training-timing`).

| Interval | Median |
| --- | --- |
| Supply and version prints | 2 ms |
| P-state 1 (1,165 MHz, including controller and PHY setup) | 151 ms |
| P-state 2 (816 MHz) | 177 ms |
| P-state 3 (408 MHz) | 346 ms |
| P-state 0 (2,040 MHz) | 4,414 ms |
| Return to P-state 0, size computation (`0x4b74c`) and report | 4 ms |
| `DRAM BOOT DRIVE INFO` to `Actual DRAM SIZE` | 5,094 ms |
| `boot0` simple memory test | 7 ms |

Size auto-detection is already skipped because `dram_tpr13` bit 0 is set (`0x49c50`). The FEL upload of the 245,760-byte `boot0` and readbacks add ~0.9 s (total ~6 s). P-state 0 takes 29× longer than P-state 1 despite loading the same firmware and `SequenceCtrl` bitmap (`0x125f` from `dram_tpr10` bits 28:16), differing only in message-block byte 4 (`0xa0` vs `0x91`/`0x82`/`0x83`) and mode-register fields.

## Synopsys-style PHY interface and vendor Vref reuse

The DRAM PHY at `0x0a900000` exposes 16-bit registers at `0x0a900000 + 2n` matching the published Synopsys DesignWare LPDDR4/5 PHY map (byte lanes from `0x10000`, master at `0x20000`, address/command sequencer at `0x41000`, microcontroller data memory at `0x58000`, initialization engine at `0x90000`/`0xc0000`, Advanced Peripheral Bus (APB)-only controls at `0xd0000`). Routine `0x4f47c` drives `MicroContMuxSel` (`0xd0000`), `MicroReset` (`0xd0099`), `UctShadowRegs` (`0xd0004`) and `DctWriteProt` (`0xd0031`), matching NXP's [U-Boot PHY helper](https://github.com/u-boot/u-boot/blob/d2a46d3eb2c337b81084300e8931a9c42b76c0fc/drivers/ddr/imx/phy/helper.c#L172-L187). Training routine `0x55990` branches on `dram_tpr13` bit 2 (set trains P-states 1, 2, 3, 0 while clear trains P-state 0 only), and no parameter bit bypasses `0x4f47c`.

`boot0` supports a 2 KiB boot parameter region at card sector 24,496 (`0x49ab4`, verified by magic `bootpara`, header checksum, additive checksum and chip ID `0x03006200`–`0x0300620c`, matching vendor U-Boot `b791be84` `include/boot_param.h` and `sprite/sunxi_boot_param.c`). However, its `dram_tpr10` bit 29 (save) and `dram_tpr1` bit 31 ("not training") flags only save and re-seed receiver `Vref` values (words 32–49) and MR14/MR15 (words 50–51) while leaving `SequenceCtrl` unchanged, so `boot0`'s built-in reuse still runs the full 4.4 s training firmware. Reference checks across other Allwinner loaders cached under `~/.cache/sunstoneos/sources/boot0-others-a95129bf/` (generic A733 `9213f1c5…`, A523 `fbe97cf0…`, H616 `cc0336af…` and mainline U-Boot `d2a46d3e` [`dram_sun55i_a523.c`](https://github.com/u-boot/u-boot/blob/d2a46d3eb2c337b81084300e8931a9c42b76c0fc/arch/arm/mach-sunxi/dram_sun55i_a523.c#L1249-L1284)) confirm similar Vref or step-mask mechanisms.

## Evaluated options (all keeping 2,040 MHz P-state 0)

1. **Train P-state 0 only.** Clearing `dram_tpr13` bit 2 skips P-states 1–3 (~0.68 s saved) and call `0x581b4`, leaving P-states 1–3 untrained.
2. **Restore trained PHY registers (adopted).** Run the firmware with `SequenceCtrl = 1` (initialization only), seed MR14/MR15 through `dram_tpr1` bit 31 and write captured trained PHY registers before `boot0` completes (`0x4bca8`, `0x4f46c`). Because missing registers or temperature drift can cause bit errors, restore validates strict admission checks, falls back to full training on pre-admission refusal and requires full-map March C- qualification ([DRAM training restore](dram-training-restore.md)).
3. **Fewer training steps.** Clearing individual `SequenceCtrl` bits (`dram_tpr10` bits 28:16) stays unranked until the embedded firmware's step semantics are decoded.
4. **Vendor `bootpara` Vref path alone.** Saves zero time, though `bootpara` could carry option 1 on a card boot under [storage preservation rules](../goal.md#preserve-recovery-and-storage) (sectors 24,496–24,499 share an erase unit with the slot B header).

## Six-stage register capture tooling

The baseline metric is `boot0`'s `DRAM BOOT DRIVE INFO` to `Actual DRAM SIZE` interval against the 58-log median, qualified by a passing full-map memory test.

- [`boot/a733/ddr-capture.S`](../../boot/a733/ddr-capture.S) is a 388-byte FEL table reader at `0x85000` that copies listed registers into DRAM from `0x43100000` and writes a completion word last ([capture runbook](../board-runbooks/dram-training-capture.md)).
- [`tools/prepare-ddr-capture.py`](../../tools/prepare-ddr-capture.py) builds six risk-ordered stage tables (chip-ID (SID) and thermal calibration, `boot0` save window, controller, `boot0`-accessed PHY blocks, message block and PHY `0x0000`–`0xbfff`).
- [`tools/run-ddr-capture.py`](../../tools/run-ddr-capture.py) verifies the SRAM mailbox, reads the 2 KiB parameter buffer and runs each stage via FEL, touching only `MicroContMuxSel` and `UcclkHclkEnables` (restored afterward).
- [`tools/analyse-ddr-captures.py`](../../tools/analyse-ddr-captures.py) classifies registers across captures as constant, board, lifetime or status. Host checks live in [`checks/ddr-capture-analysis.py`](../../checks/ddr-capture-analysis.py) and [`checks/ddr-capture.py`](../../checks/ddr-capture.py) (Unicorn).

## Open work

1. Time P-state-0-only training (option 1) on hardware with a full-map March C- check ([memory qualification](../memory-qualification.md)).
2. Derive the firmware's `SequenceCtrl` step list from its embedded image to evaluate option 3.
3. Finish qualifying the card-boot restore path in [DRAM training restore](dram-training-restore.md).
