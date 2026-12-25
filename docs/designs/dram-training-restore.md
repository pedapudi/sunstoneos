# Design — restoring DRAM training from a saved record

**Status** — Board-qualified for the USB boot-ROM (FEL) RAM-only restore on both boards (explicit-record restores, chip-ID (SID)-selected default twice on port 3-1, and full-map 12,224 MiB March C- after FEL restore on both boards). Measured on port 3-3 for microSD card boots, where the composed first stage (FEL recovery gate plus card restore `boot0` and its 11,260-byte helper) restored copy A in 8.531 s and 8.532 s against 13.355–13.411 s with full training, reporting 12,631,146,496 usable bytes and serving SSH and HTTP (`1797800432211343491-867e3526`, `1797800460486258996-f7cd29e1`). The SRAM decision mailbox (`apps/os/dram-restore.c`), real-time clock (RTC) `card_stop` breadcrumb, one-shot retrain flag and paired-record planner are host-tested (`checks/card-ddr.py`, `checks/card-fel-recovery.py`, `checks/training-record-copies.py`, `checks/obs-devices.py`, `checks/os-image-identity.py`). Post-edit `card_stop` return to FEL, full-map March C- after card restore, multi-temperature captures, lower P-states and OS-side `diag/dram-restore` readback on hardware remain open ([card restore runbook](../board-runbooks/card-dram-restore.md)).

A restore replaces `boot0`'s 4.4 s P-state 0 training with an initialization-only firmware run (`SequenceCtrl = 1`) and a write of 879 saved physical-layer (PHY) registers, keeping P-state 0 at 2,040 MHz ([DRAM fast boot](dram-fast-boot.md)). Addresses written `0x5xxxx` refer to the pinned `boot0` (SHA-256 `829ea8e3b65d71a02f2d0e094bc073de3a10869f948f62db49dbf023d07fabe3`). Evidence lives in [dram-training-restore.jsonl](../evidence/dram-training-restore.jsonl), and operational runbooks live in [dram-restore-records.md](../board-runbooks/dram-restore-records.md) and [dram-restore-test-1.md](../board-runbooks/dram-restore-test-1.md).

<a id="the-restore-set-comes-from-three-kinds-of-capture"></a>

## Restore register set (899 entries)

Comparing three read-only capture kinds ([capture runbook](../board-runbooks/dram-training-capture.md)) isolates every register written by P-state 0 training.

1. **Four-P-state captures** classify status, lifetime and per-board variation across both boards.
2. **P-state-0-only captures** (`tools/prepare-ddr.py --variant pstate0`, `dram_tpr13` bit 2 clear) supply the reference values.
3. **Initialization-only captures** (`--variant init-only`, `SequenceCtrl = 0x0001`) identify which registers training modifies. Subtracting status registers leaves the masked restore set.

The fixed set contains 899 entries, made of 20 parameter words (words 32–51, holding receive reference voltages (`Vref`) and MR14/MR15 read via `0x576e4`) and 879 masked PHY halfwords (402 byte-lane registers, 445 Address/Command State Machine (ACSM) words, 10 registers in the `0x30000` region, 20 message-block fields and 2 others). Excluded ranges are the `0xa0000` ACSM sequence memory (rewritten by `boot0`), byte-lane status offsets (`0xe0`, `0xe2`, `0xe6`, `0xe8`, `0x1c4`) and PHY-owned read-only/aliased registers (byte-lane `0x11e`, `0x1aa`–`0x1be`, `0x130`, `0x30000`/`0x31000` offsets `0x15e`–`0x17c` and `0x0a940014`). Because chip IDs (`0x40892413` vs `0x40792413`) and trained byte-lane codes (median difference 2 codes) vary per board, every record binds to one chip ID. Records currently cover room-temperature cold starts only, and MR12 is not saved.

## Hook sites and wide-memory write ordering

Restore intercepts two `boot0` calls so that every pre-admission check runs before modifying parameters or PHY state, and no path retries `init_DRAM` after a partial restore.

- **Around `init_DRAM` (`0x5e216` on card, DDR wrapper on FEL).** Compute the strap CRC-32 over parameter words 0–31 and run all pre-admission checks. Only after admission passes, clear `dram_tpr13` bit 2, set `dram_tpr10` bits 28:16 to `0x0001`, set `dram_tpr1` bit 31 and copy words 50–51 (MR14/MR15). After `init_DRAM` returns, verify the reported DRAM size, perform a second full PHY readback (setting `UcclkHclkEnables = 3` while `MicroContMuxSel = 0` so PHY data memory is clocked, then restoring both) and run the quick check.
- **At per-P-state timing (`0x56142`).** Branch to a trampoline that clears `MicroContMuxSel`, writes the 879 PHY entries under their masks, reads all 879 back, restores `MicroContMuxSel = 1` and calls `0x4bca8`. Because ACSM memory (`0x0a982000`–`0x0a983fff`, 64-bit words) and PHY data memory (`0x0a9b0000`, 32-bit words) latch only when the highest halfword is written, the helper writes whole words in ascending halfword order and rewrites 89 adjacent unchanged halfwords.

<a id="admission-fallback-and-temperature-limits"></a>

## Pre-admission fallback and post-edit containment

| Check before any edit | Mismatch action |
| --- | --- |
| One-shot retrain flag in RTC `FAULT` (`0x07090110` bits 31:8 == `0x0c0601`) | Transition to `0x0c0602XX` and run full training |
| Record magic, version, header CRC and payload CRC | Full training |
| Pinned `boot0` checksum (eGON word `0x0c`) | Full training |
| Chip ID (`SID 0x03006200`–`0x0300620c`) | Full training |
| Strap (selected parameter-set index and CRC of words 0–31) | Full training |
| SoC thermal sensor (THS) DDR temperature (`0x02522000` ch 1, SID cal `0x03006244`) within `temperature_limit_mc <= temp_band_mc` | Full training |

Once parameters or PHY registers are modified, any readback, size or quick-check error aborts the attempt.

- **FEL path.** Reports an error code in the SRAM mailbox (`0x86000`) and returns to FEL. The host resets via Watchdog Timer 0 (WDT0) and runs full training once.
- **Card path (`card_stop`).** Writes the error to SRAM `0x8601c` and `0x0c060000 | code` to RTC `FAULT` (unless `FAULT` already holds a non-`0x0c06` OS fault, which is preserved), then halts in `wfe`. On a bench boot-once (`ONCE` set in RTC general-purpose scratch register 2, `GP2` `0x07090108`), the 16 s WDT0 returns to FEL with `FAULT` intact. On an autonomous cold boot (`COLD` set, `ONCE` clear), `card_stop` sets bit 8 in `FAULT` (`0x0c0601XX`) and writes `A733_CARD_FEL_RETRAIN` (`0x7e7a0c02`) to `GP2` so WDT0 triggers one full-training boot before falling back to FEL on any second failure.

Card boots read THS channel 1 once before admission and reset THS (`CCU+0xfe4 = 0`) on every exit path. The default temperature band (`DEFAULT_TEMP_BAND_MC = 15000` m°C, ±15 °C, capped at 50 °C) is an unmeasured conservative default until multi-temperature captures run. Default card images reject un-stamped records (`INT32_MIN`), while `--experimental-unknown-temperature` permits them for supervised room-temperature bench runs.

<a id="card-training-records-have-reserved-extents"></a>

## Record format and microSD card layout

Records are little-endian in one contiguous extent (header in sector 0, payload from sector 1, up to 24 KiB).

| Offset | Field |
| --- | --- |
| 0, 8, 12 | Magic `AS73DTRN`, version `1`, header size `128` |
| 16, 20, 24 | Payload length, payload CRC-32, 64-bit generation |
| 32, 48 | Four-word chip ID, pinned `boot0` checksum |
| 52, 56 | Selected parameter-set index, CRC-32 of parameter words 0–31 |
| 60, 64 | Capture temperature (m°C), allowed difference (m°C) |
| 68, 72 | Reference training-step mask, DRAM size (MiB) |
| 76..99, 100..123, 124 | Section offsets/counts (register runs, masks, mode-register writes), reserved zero, header CRC-32 |

In `CARD_ALLOCATION_DEFAULT` (`tools/card_ddr_layout.py`), the twelve 4 MiB allocation units `[40960, 139264)` divide into Slot A `40960:40960` (20 MiB), Training Record A `81920:8192` (4 MiB), Slot B `90112:40960` (20 MiB) and Training Record B `131072:8192` (4 MiB), keeping MBR, boot area, existing slot starts and FAT32 (`>= 139264`) untouched. Each 4 MiB record unit stores the record in sectors `0..48` and a helper (at most 32 KiB) in sectors `64..127`. Both `boot-slots.py` and `training-record.py` verify that live slot extents never overlap record units. `training-record.py select` picks the eligible copy with the highest nonzero generation (A on tie), and `plan-standby` updates only the inactive copy (payload before header) through `storage-update.py` backup-first sessions.

<a id="restore-reads-have-one-full-width-deadline"></a>

<a id="card-boots-compose-the-fel-gate-with-the-restore-boot0-variant"></a>

## Card first-stage composition, I/O deadline and OS decision mailbox

`tools/prepare-card-ddr.py` patches `boot0` (`0x3c000` bytes) with an 892-byte Thumb bootstrap inside empty parameter slots 8–15 (`0x476f4..0x47af4`, leaving each slot's presence word zero), a nine-word configuration block at `0x47ac8`, redirected calls at `0x5e216`/`0x56142` and a timer shim at `0x48d6c`. Only `tools/card-fel-image.py --restore-variant manifest.json` packages it (composing the 872-byte FEL gate into 246,784-byte `boot0-fel-first-stage.fex`), while `tools/prepare-microsd-boot.py` refuses restore variants so `card_stop` always runs under an armed watchdog.

Before reading the helper (`0x92000..0x9a000`, private stack `0x9b000..0x9f000`, record buffers `0xa0000..0xae000`) via `boot0`'s single-sector programmed I/O (PIO) reader (`0x5db08`, avoiding the DMA branch at untrained DRAM `0x42000000`), admission verifies SD0 selector `0`, initialized controller metadata (`0x83c14`, `0x83648`, `0x838f8`, `0x83858`), card capacity, clear `SCTLR` bits `0x1005` and `CNTFRQ` equal to `0` or `24,000,000`. All sector reads share one non-refreshable 64-bit counter deadline (default `96,000,000` ticks = 4 s, configurable up to 6 s via `--io-budget-ticks`), enforced across `boot0`'s timer polls (`0x48d6c`) with UART logging (`0x60670`) masked during reads.

Every card path continuing past `init_DRAM` writes a two-word decision to shared SRAM `0x00086000` (`A733_CARD_DDR_MAGIC = 0x43445231`) and `0x00086004` (`outcome[31:24] | step[23:16] | detail[15:0]`, [include/a733_card_ddr_decision.h](../../include/a733_card_ddr_decision.h)). At OS EL3 startup, `board_dram_restore_prepare` (`apps/os/dram-restore.c`) reads and clears the magic word while `SYSCTRL 0x03000008` bit 1 routes SRAM to the CPU, publishing the decision to `dmesg` and `info diag/dram-restore`.

| `outcome` | `step` | `detail` (`bits 15:0`) | Meaning |
| --- | --- | --- | --- |
| `1` (`restored`) | `0` (`none`) | `1` or `2` | Restored from copy A (`1`) or B (`2`) |
| `2` (`declined`) | `1` (`policy_gate`) | `1` OS fault, `2` one-shot retrain consumed, `3` disabled | Policy gate selected full training |
| `2` (`declined`) | `2` (`selector`) | `vendor_selector() & 0xff` (expected `0`) | Boot medium is not SD0 |
| `2` (`declined`) | `3` (`sd0_state`) | `1`–`8` failing `boot0` SD0 metadata word | Unexpected `boot0` SD0 controller state |
| `2` (`declined`) | `4` (`capacity`) | `1` `SCTLR`, `2` `CNTFRQ`, `3` logical block address (LBA) wrap, `4` card too small | CPU cache/counter or card-size refusal |
| `2` (`declined`) | `5` (`helper_crc`) | `3` | Both helper copies A and B failed CRC-32 |
| `2` (`declined`) | `6` (`record_select`) | `(err_b << 8) | err_a` (`1`–`6`, `16`–`19`) | Neither record copy passed admission |

`checks/card-ddr.py` runs 50 Unicorn cases over the exact composed first stage with card defaults (`CNTFRQ=0`, `SCTLR=0x00c50838`), covering warm/cold gate paths, temperature admission, all metadata/CRC refusals, SRAM decision words, bench `card_stop`, autonomous one-shot retrain and OS-fault preservation.

<a id="ram-only-implementation-contract"></a>
<a id="a-diagnostic-build-records-every-entry-around-its-write"></a>

## FEL RAM-only wrapper, quick check, fallback and clock restore

In the FEL wrapper (`boot/a733/ddr-entry.S`), the entry and mailbox sit at `0x85000` and `0x86000`, the record (<= 24 KiB) at `0x87000`, the helper and compiled address/mask allowlist (<= 32 KiB) at `0x92000` and a 16 KiB stack ending at `0x9f000`. The allowlist ensures a valid CRC cannot target unauthorized MMIO addresses. A diagnostic build (`tools/prepare-ddr.py --variant restore --survey`) records pre-write, post-write and readback halfwords for all 879 PHY entries at SRAM `0x96000` (`0x59565253`), decoded by `tools/ddr-survey.py` into `held`, `already-at-value`, `stored-later`, `changed-later`, `unchanged`, `reads-zero` and `other-value`.

### The quick check covers address lines and sixteen windows below 4 GiB

`restore_check` in `boot/a733/ddr-restore.c` runs in AArch32 with MMU and caches off, covering the lower 3 GiB (`0x4000_0000`–`0xffff_ffff`) on both FEL and card restores. It tests address lines 2–31 (`0x4000_0000` and `0x4000_0000 + 2^k` plus complements) and sixteen 4 KiB data windows spaced 192 MiB apart (`0x4000_0000` to `0xf400_0fff`) across four passes (rotating one, complement, `address ^ 0xa55a5aa5`, complement), touching 65,616 distinct bytes and moving 262,392 bytes each way (~34.1 ms measured). It catches gross errors only and never replaces full-map March C-.

### The FEL runner falls back through one watchdog reset

`tools/run-ddr.py` with `--fallback-build` verifies the port rule and reads SID first (falling back directly on SID mismatch). It arms WDT0 for 4 s (`mode 0x41`), executes the wrapper and disarms WDT0 on return. On any failure or hang, WDT0 resets the board within 20 s, and the runner adopts the fresh FEL instance, confirms WDT0 fired, disarms it and runs full four-P-state training once (exit status 3). Transport errors or a failed fallback stop and quarantine the instance.

### The wrapper returns CPU-L and the DSU to the ROM clock point

Because `boot0` leaves CPU-L at 1,014 MHz and DSU at 780 MHz whereas the boot ROM expects 494 MHz, `finish` in `boot/a733/ddr-entry.S` restores both domains (park mux on 24 MHz oscillator, write `N = 38` and update bit 26, wait <= 10 ms for update clear, wait <= 70 ms for three lock reads >= 3 µs apart, restore divider and mux) and reports status in mailbox word 15 (`clock_point_result`). `tools/run-ddr.py` reads all three domains' PLL, pattern, low-frequency-modulation (LFM) and mux words and rejects any mismatch before touching DRAM.

## Budgets

| Quantity | Budget | Basis |
| --- | --- | --- |
| DRAM interval with restore | 500 ms | 40 ms init-only + 34.1 ms quick check + 879 writes |
| Card helper and record reads | <= 115,712 B (226 sectors), 4 s deadline (`96,000,000` ticks) | Single-sector PIO (leaves 5.5 s below 16 s WDT0 after 5.1 s fallback) |
| THS DDR read | 50 ms cap (`1,200,000` ticks), ~10 ms expected | 2-sample average, reset to `CCU+0xfe4 = 0` on return |
| Temperature admission band | ±15 °C (`15,000` m°C default) | Conservative unmeasured default |
| Quick check | 31 address-line words + 16 × 4 KiB windows below 4 GiB | 262,392 B each way (34.1 ms measured) |
| Code footprints | 892 B bootstrap (in 1,024 B slots 8–15), 11,260 B helper, 872 B gate | Fits 482-sector composed first stage |

## Open work

1. Run full-map 12,224 MiB March C- after a card DRAM restore ([memory qualification](../memory-qualification.md)).
2. Capture P-state-0-only sets at cold, room and hot THS DDR temperatures on both boards to establish a measured temperature band and retire `--experimental-unknown-temperature`.
3. Finish port 3-3 card negative tests (corrupt-record fallback, forced `card_stop` to FEL and `diag/dram-restore` readback in an updated OS image).
4. Capture lower P-states before DRAM frequency scaling, add a stage-2 EL3 12 GiB burst check and add periodic retraining once drift data sets an interval. Registers outside captured ranges, MR12 and record ageing remain open risks.
