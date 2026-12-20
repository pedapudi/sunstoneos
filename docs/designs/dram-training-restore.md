# Design: restoring DRAM training from a record on the microSD card

Status: **qualified on the board** for the RAM-only restore through FEL (explicit-record restores on both boards, the SID-selected default twice on port 3-1, and full-map 12,224 MiB March C- after FEL restore on both boards). **Measured on port 3-3** for the card path: the composed first stage (FEL recovery gate plus card DRAM restore boot0) with its 11,260-byte helper restored record A in two card boots of slot A at 8.531 and 8.532 s against 13.355–13.411 s with full training, with 12,631,146,496 B usable memory and SSH/HTTP serving (`1797800432211343491-867e3526`, `1797800460486258996-f7cd29e1`); the SRAM decision mailbox read by the OS into `dmesg` and `info diag/dram-restore`, the RTC `card_stop` crumb, the one-shot retrain flag and the paired-record planner are host-tested (`checks/card-ddr.py`, `checks/card-fel-recovery.py`, `checks/training-record-copies.py`, `checks/obs-devices.py`, `checks/os-image-identity.py`). **Open:** board verification of a post-edit `card_stop` return to FEL, full-map 12 GiB March C- after a card restore, temperature-stamped records and multi-temperature captures to set the temperature band, lower P-states, and reading the OS-side decision word on a board boot with an updated OS image ([coordinator runbook](../board-runbooks/card-dram-restore.md)).

A cold start trains the board's 12,288 MiB of LPDDR5 at four operating frequencies in about 5.1 s. A restore replaces boot0's 4.4 s P-state 0 training with an initialization-only firmware run and a write of 879 saved PHY registers, and keeps P-state 0 at 2040 MHz. [DRAM fast boot](dram-fast-boot.md) derives boot0's training flow and its cost. This design specifies how a saved record is identified, the restore sequence, its fallbacks, the record and its card region. Addresses written `0x5xxxx` are load addresses in the pinned boot0 (SHA-256 `829ea8e3b65d71a02f2d0e094bc073de3a10869f948f62db49dbf023d07fabe3`).

Measured figures, the capture analysis, the offline card evidence and the qualification plan are records in [dram-training-restore.jsonl](../evidence/dram-training-restore.jsonl). The restore runner is described in the [record runbook](../board-runbooks/dram-restore-records.md); the derivation of the register set is in the [first-test runbook](../board-runbooks/dram-restore-test-1.md).

## The restore set comes from three kinds of capture

The read-only capture ([runbook](../board-runbooks/dram-training-capture.md)) reads the parameter block, the SID chip ID and thermal calibration, the controller, the PHY over boot0's own address extents, the firmware message block and PHY registers `0x0000`–`0xbfff`, which boot0 never accesses; all read zero. `tools/analyse-ddr-captures.py` classifies each register as status, lifetime, board or constant. Three kinds of capture feed the restore set:

1. **Four-P-state captures** after boot0's normal training. They show chip and lifetime variation and the status class, but are not the restore reference. The restore runs boot0's P-state-0-only path, which differs: message byte 4 is `0x30` (`0x59de6`), `0x4bca8` branches on `dram_tpr13` bit 2 (`0x4bcb2`), and the call `0x581b4` (`0x57a08`) does not run. The block at `0x55a98` runs on neither path on this board, because `dram_tpr10` bit 29 is set during training (`0x55a9e`).
2. **P-state-0-only captures**, taken after a training with `dram_tpr13` bit 2 clear. These are the reference values.
3. **Device-initialization-only captures**, taken after a run with training-step value `0x0001`. Every PHY register that differs between kinds 2 and 3 was set by training, including values that repeat in every training. The restore set is those registers, minus the status class, each with the mask of the bits that differ.

The P-state-0-only and initialization-only kinds use DDR wrapper variants (`tools/prepare-ddr.py --variant pstate0` or `init-only`). The firmware accepts the initialization-only step value.

The fixed set has 899 entries: 402 byte-lane registers, 445 address/command sequencer (ACSM) words, 10 registers of the two `0x30000`-region blocks, 20 message-block fields, 20 parameter words and two others. It is derived by one recorded command over all captures, per board and united, with status pooled over both boards and with firmware controls, firmware inputs and controller read-result words left out. Exclusions:

- The `0xa0000` block (ACSM sequence memory loaded per kind): its words change between lifetimes of the same kind, including words that boot0 writes with fixed values. The restore relies on boot0 rewriting it on its own path.
- Byte-lane status registers, decided per register offset because the lanes share one register map: `0xe0`, `0xe2`, `0xe8` and `0x1c4`, and offset `0xe6` (register `0x73`), which does not hold a written value ([runbook](../board-runbooks/dram-restore-test-1.md#the-first-board-run-stopped-at-a-byte-lane-register-that-does-not-hold-a-write)).
- Registers the PHY owns, which do not keep an APB write at the hook ([runbook](../board-runbooks/dram-restore-test-1.md#the-survey-run-separated-wide-memory-words-from-registers-the-phy-owns)): byte-lane offset `0x11e` (a copy of offset `0x4c` or `0x4e`), offsets `0x1aa`–`0x1be` and `0x130`, offsets `0x15e`–`0x17c` of the blocks at CSR `0x30000` and `0x31000` (`0x0a960000`, `0x0a962000`) and `0x0a940014`.

Of the 899 entries, 20 are parameter words 32–51 and 879 are masked PHY halfwords. The chip IDs of the two boards differ in their last word only (`0x40892413`, `0x40792413`), and trained byte-lane values differ between the boards by a median of 2 codes, so a record belongs to one board, as the chip-ID check requires. The records have no qualified temperature range; a record is valid for room-temperature cold starts.

The LPDDR5 mode registers MR14 and MR15 of each channel and rank are already in every capture. In boot0's stored parameter set, `dram_tpr10` bit 29 is set, so every boot runs the save routine `0x576e4`, and parameter words 32–49 hold the receive Vref values and words 50 and 51 the mode registers, read with MR16 set to 5 (`0x57796`). MR12 is not saved; a capture variant would read it through `0x4b5ac` after `init_DRAM`.

## The hook wraps init_DRAM and writes the PHY registers inside it

boot0's P-state-0-only LPDDR5 path runs `init_DRAM` (`0x49bdc`): DRAM supply (`0x4b618`), clock and reset setup (`0x57a4c`), controller setup (`0x578a4`, `0x57238`, `0x570d4`). Then `0x55990` runs PHY setup (`0x55654`, `0x4f57c`), P-state 0 clocks (`0x4f58c`, `0x4f500`), message block (`0x59d00`, which reads the training-step value at `0x59d6a`), firmware load (`0x4bbb8`, `0x4b97c`), firmware run (`0x4f47c`), per-P-state timing (`0x4bca8`, called at `0x56142`) and the final PHY stage (`0x4f46c`). After it come the post-training settings (`0x57310`, `0x4b7ec`, `0x561a0`). A firmware result other than 7 returns 0 from `0x55990` (`0x5612e`) and `main` then stops without a reset (`0x5e21e`), so every check and fallback lives around the `init_DRAM` call. The restore uses two patch sites:

- **Around `init_DRAM`** (the call at `0x5e216` on a card boot; the DDR wrapper on the FEL path). Before the call: compute the strap CRC over parameter words 0–31 as boot0 selected them, and run every record check below. Only then edit the parameter block: clear `dram_tpr13` bit 2, set `dram_tpr10` bits 28:16 to `0x0001`, set `dram_tpr1` bit 31 and words 50–51 to the recorded MR14 and MR15 values (boot0's own path, `0x5a08e`). After the call: require a nonzero size equal to the record's, read the restore set back and run the quick check.
- **The call at `0x56142`**: clear `MicroContMuxSel`, write the restore set under its masks in record order, set `MicroContMuxSel` to 1 and call `0x4bca8` as boot0 would.

No path retries `init_DRAM` after a partial restore: the PHY state is unknown and retraining within one lifetime has not run on these boards.

## Pre-admission rejection trains fully; post-edit failure resets on the FEL path and stops on the card

| Check, before any parameter edit | Mismatch |
| --- | --- |
| One-shot retrain flag in RTC `FAULT` (`0x07090110` bits 31:8 equal `0x0c0601`) | Clear pending bit (`0x0c0602XX`) and run full training |
| Record magic, version, header CRC and payload CRC | Full training |
| Pinned boot0 checksum, a constant in the hook, equal to the record's | Full training |
| Chip ID, SID `0x03006200`–`0x0300620c` | Full training |
| Strap: selected set index and CRC of parameter words 0–31 | Full training |
| THS DDR temperature (`0x02522000` channel 1, SID calibration `0x03006244`): `|T_now - temperature_mc| <= temperature_limit_mc <= temp_band_mc` | Full training |

Once restore changes parameters or PHY registers, readback, size and quick-check failures stop the attempt.

- **FEL path.** The wrapper reports the error through its SRAM mailbox and returns through the normal FEL swap. The host resets the board with WDT0 and runs the plain four-P-state wrapper once on the new FEL instance ([FEL runner](#the-fel-runner-falls-back-through-one-watchdog-reset)).
- **Card path.** `card_stop` writes the error code to SRAM `0x8601c` and writes `0x0c060000 | code` to RTC `FAULT` (`0x07090110`, decoded by `tools/a733-crumbs.py`) before halting in `wfe` with interrupts masked.
  - On a bench boot-once run (`ONCE` set in GP2 `0x07090108`), `card_stop` leaves GP2 untouched; the gate's 16 s WDT0 (`0xb1`) resets the board into the gate's warm path and FEL with `FAULT` intact.
  - On an autonomous cold boot (`COLD` set, `ONCE` clear in GP2), `card_stop` sets bit 8 (`0x0100`) in `FAULT` (`0x0c0601XX`) and writes `A733_CARD_FEL_RETRAIN` (`0x7e7a0c02`) to GP2. After WDT0 resets the board, the gate takes its cold path once, replacing GP2 with a plain cold record (`0x0c0280XX`), and `card_preflight` transitions `FAULT` to `0x0c0602XX` and runs full four-P-state training in that boot. A later failure finds the plain cold record in GP2 and enters FEL rather than looping.

On a card boot, the helper reads THS channel 1 (DDR) once before admission and restores THS gate and reset (`CCU+0xfe4 = 0`) on every return path so OS thermal startup finds its reset state. The temperature band parameter `DEFAULT_TEMP_BAND_MC` (`15000` m°C, ±15 °C; `--temp-band-mc` in `tools/prepare-card-ddr.py`, capped at `50000` m°C) has basis **not yet measured**: no cold-soak or hot-soak LPDDR5 captures exist. ±15 °C is a conservative default covering indoor room-temperature variation and warm restarts after load while excluding wide temperature swings until multi-temperature captures followed by full-map March C- set a measured bound. A default card image refuses un-stamped records (`temperature_mc == INT32_MIN`, `temperature_limit_mc == 0`); `--experimental-unknown-temperature` admits them for supervised room-temperature bench runs while still enforcing the band on any temperature-stamped record.

## The record format

Little-endian, in one contiguous card extent.

| Offset | Field |
| --- | --- |
| 0 | Magic `AS73DTRN` |
| 8, 12 | Version 1; header size 128 |
| 16, 20 | Payload length; payload CRC-32 |
| 24 | Generation, incremented by every record write |
| 32 | Chip ID, four words |
| 48 | Pinned boot0 checksum (eGON word `0x0c`) |
| 52, 56 | Selected parameter-set index; CRC-32 of parameter words 0–31 |
| 60, 64 | Capture temperature in m°C; allowed difference in m°C |
| 68, 72 | Training-step value of the reference training; DRAM size in MiB |
| 76..99 | Section offsets and counts: register runs, masks, mode-register writes |
| 100..123 | Reserved, zero |
| 124 | Header CRC-32 over bytes 0–123 |

Registers are stored as runs: base address, count, then 16-bit values padded to 4 bytes, with a list of `(address, u16 mask, u16 zero)` for registers restored under a mask. Mode-register writes are `(channel, rank, register, value)` in write order, including MR16. At about 2 bytes per register, 64 KiB holds over 30,000 registers. On the card the header fills the unit's first sector and the payload starts at the second.

## Card training records have reserved extents

The vendor's SD parameter sector 24,504 and tuning pattern at sectors
24,512–24,571 lie inside the fixed boot area. The boot-slot allocation
assigns paired training-record copies A and B inside `[40960, 139264)`, clear
of the boot area, slots A and B, and the FAT32 partition at sector 139,264.
The default card slice (`CARD_ALLOCATION_DEFAULT` in
`tools/card_ddr_layout.py`) divides those twelve 4 MiB SD allocation units into
Slot A `40960:40960` (20 MiB, AUs 5–9), Training Record A `81920:8192` (4 MiB,
AU 10), Slot B `90112:40960` (20 MiB, AUs 11–15) and Training Record B
`131072:8192` (4 MiB, AU 16). Both existing slot start sectors (`40960` and
`90112`), MBR and FAT32 remain untouched. Each 20 MiB slot holds current
`mimus` payloads (10.01 MiB, 20,507 sectors, 9.99 MiB headroom) as well as the
largest historical resident payload on port 3-3 (`1797223908942700433-93010a8e`,
16.59 MiB, 33,984 sectors ending at 124,095, 3.41 MiB headroom). `boot-slots.py`
and `training-record.py` inspect live slot headers in the supplied card image
and refuse any allocation that overlaps a live slot extent or leaves a live
slot extent outside its assigned slot region. Each paired copy needs at least
128 sectors (49 for the record, 64 for the helper from offset 64). A host
backup precedes each write session. The writer commits the header after the
payload, so a record with a mismatched CRC after an interruption causes boot0
to run full training.
[Card layout](../boot-slots.md#card-layout) [Storage preservation](../goal.md)

## Card boots compose the FEL gate with the restore boot0 variant

`tools/prepare-card-ddr.py` derives an optional `0x3c000`-byte image from the
pinned 245,760-byte boot0, leaves the default microSD packager input unchanged,
recomputes the eGON additive checksum and publishes the original and derived
identities. `tools/card-fel-image.py --restore-variant manifest.json` validates
that variant and composes it with the 872-byte FEL recovery gate at `0x83000`
(`boot0-fel-first-stage.fex`, 246,784 bytes, sectors `16..497`), updating word
0, length `0x3c400` and the additive checksum. The gate and restore patches
modify disjoint ranges except the header checksum word at offset `0x0c`.
Two card boots of the composed image are measured on port 3-3 (`1797800432211343491-867e3526`,
`1797800460486258996-f7cd29e1`); negative paths, card-restore memory qualification
and temperature-stamped records remain open in the [card restore runbook](../board-runbooks/card-dram-restore.md).

| Pinned boot0 address | Derived contract |
| --- | --- |
| `0x5db08` | Thumb function: `r0` sector, `r1 = 1`, `r2` SRAM destination. Returns zero on success; rejects any count other than one. |
| `0x5baa8` | Lower reader: controller, sector, count, destination in `r0..r3`; returns the completed count or zero. |
| `0x5b88c..0x5b896` | Transfers above 512 bytes enter the DMA branch, whose descriptor buffer is at untrained DRAM `0x42000000`. Single-sector reads select PIO. |
| `0x49ab4..0x49ade` | boot0 initializes storage and performs four single-sector reads into SRAM before `init_DRAM`. The initialized flag is at `0x83c14`. |
| `0x5da64` | Returns the boot storage selector; the hook admits only selector zero, SD0. |
| `0x4b372..0x4b37e` | A parameter slot's first word determines whether it is populated. Code in empty slots preserves those words as zero. |
| `0x47b1c..0x47b34` | Card entry disables translation, data cache and instruction cache and starts its stack at `0x8d000`. |
| `0x5e216`, `0x56142` | Calls to `init_DRAM` and per-P-state timing; the two redirected existing calls. The timer entry at `0x48d6c` is also patched. |

Raw instruction excerpts stay in `~/.cache/sunstoneos/evidence/dram-card-restore-20261026/`.

### The bootstrap loads a separately reserved helper

Only 1,024 bytes in parameter slots 8–15 (`0x476f4..0x47af4`) are available. A small Thumb bootstrap occupies them while leaving the first four bytes of every slot zero; branches skip those words. The selected set 5 at `0x47574` stays untouched. A separate timing trampoline calls boot0's original `0x4bca8` whenever restore mode is inactive, preserving all four-P-state training calls after a pre-admission rejection.

Each paired extent reserves its first 49 sectors for the record and sectors
64–127 for a helper of at most 32 KiB. A helper plan writes those two helper
extents through the backup-first storage sessions. The derived boot0 embeds
the extent addresses, helper length and CRC. The CRC check rejects a stale
helper even if the record is valid. Helper and boot0 updates can temporarily
force full training while both saved records still pass validation.

The bootstrap uses the one-sector PIO interface to load the helper into `0x92000..0x9a000` and checks the complete helper CRC before entering it. A successful read with a bad helper CRC may try the other copy; a card-read error or deadline expiry stores an SRAM error and stops, without retrying storage or entering full training with uncertain controller state. The bootstrap saves `r0`, `r1`, callee-saved registers, the return address and the original stack pointer, and restores them before the one fallback `init_DRAM` call with its original two arguments.

### Restore reads have one full-width deadline

The vendor timer at `0x48d6c` divides only the low 32 bits of the 24 MHz counter, which wraps about every 179 seconds, and PIO refreshes its timeout after every word. Neither bounds a complete transfer. The optional image redirects the timer entry to a bootstrap shim with an active flag that starts at zero in loaded boot0 bytes, outside every slot's presence word. Inactive calls reproduce the original counter instruction and continue at `0x48d70`.

Before its first sector read, restore captures the full 64-bit counter. Every read shares one non-refreshable deadline of `96,000,000` ticks (4 seconds at 24 MHz, `DEFAULT_IO_BUDGET_TICKS` in `tools/card_ddr_layout.py`, configurable up to `144,000,000` ticks = 6 seconds via `--io-budget-ticks`), checked before and after each read and by each vendor timer call while a read is active. Expiry records an SRAM and RTC error (`0x0c06000c`) and stops with interrupts masked. Physical PIO latency under `0x5db08` is unmeasured; single-sector reads on the board measured 0.519–0.540 ms (`sd_status_read`) and 0.821 ms (`mbr_read`, `docs/evidence/storage.jsonl`). Four seconds allows 17.7 ms per sector across the 226-sector format cap (21× the measured single-sector read) while keeping a worst-case fallback (4.0 s PIO + 5.1 s full training + ~1.4 s boot0/TOC1 overhead = ~10.5 s) 5.5 seconds below the gate's 16-second WDT0. This bounds a blocking read by the remaining budget plus one finite poll iteration, assuming the counter advances and MMIO accesses return; it gives no protection from a stalled bus or stopped CPU. The wrapper requires the vendor zero-success result.

The focused call graph is `0x5db08` → `0x5baa8` → `0x5b9cc`/`0x5ba1c` → `0x5b32c`. PIO FIFO, command completion, data completion, controller-reset and error-path clock-reset waits (the last in `0x5d0d8`) all call `0x48d6c`. Before reading, admission checks the initialized SD0 controller, the 512-byte block size, a nonzero chunk limit, the pinned host function pointer, SD0 register and FIFO addresses, card capacity, 32-bit LBA arithmetic, clear SCTLR translation and cache bits (`0x1005`, cleared by boot0 at `0x47b1c`–`0x47b30` with no cache enabled before `init_DRAM`), and `CNTFRQ` equal to either `0` (unprogrammed, because neither BROM nor boot0 writes `CNTFRQ` while the hardware counter runs at 24 MHz) or `24,000,000` (refusing any other declared rate), so malformed metadata or an unexpected clock/cache state cannot select DMA, a zero-progress loop, or mis-scaled deadlines. The wrapper saves and clears the log-enable byte at `0x60670` during each read (both log functions, `0x498e4` and `0x4993c`, then return early) and restores it on success, because UART output has a separate unbounded wait.

The helper uses a private stack at `0x9b000..0x9f000`. Record A and B buffers occupy `0xa0000..0xa7000` and `0xa7000..0xae000`, each with room for a 24 KiB record and a padded sector. The card-boot stack, boot0 body and BSS, the mailbox at `0x86000` and ROM scratch intervals stay disjoint; the build rejects allocated sections outside those intervals.

### Admission, fallback and temperature limits

The helper checks both copies without editing parameters, using the fixed address and mask profile, the actual SID, the original firmware identity, the selected parameter CRC, the live THS DDR temperature against the record's capture temperature and band, and the highest nonzero generation (A first on a tie), and applies only the selected record. The record names the original boot0 checksum; the derivative's and composed first stage's checksums differ. The host producer pins every unchanged byte and the allowed call and timer patches. A nine-word version-2 configuration block at `0x47ac8` supplies the unknown-temperature policy bit, unit sectors, helper length and CRC, I/O deadline ticks, and maximum temperature band in m°C; `validate_variant` checks those bytes against the manifest and the helper artifact.

A missing, corrupt, stale, wrong-board, out-of-band-temperature or otherwise ineligible record calls the original `init_DRAM` once with the original parameters. Every path that continues past `init_DRAM` (both a completed restore and any pre-admission decline) writes a two-word decision record to shared SRAM `0x00086000` (`A733_CARD_DDR_MAGIC` = `0x43445231`) and `0x00086004` (`outcome[31:24] | step[23:16] | detail[15:0]`, defined in `include/a733_card_ddr_decision.h`). Neither boot0's TOC1 loader, its `RMR_EL3` warm reset, nor stage 2 touches `0x86000` or clears shared-SRAM CPU routing (`SYSCTRL 0x03000008` bit 1). At OS EL3 startup, `board_dram_restore_prepare` (`apps/os/dram-restore.c`) reads the mailbox once on card boots while bit 1 is set, clears the magic word so a later soft reboot into stock boot0 cannot inherit a stale word, and publishes the word to DRAM before secondary cores, EL1 or the NPU run. The OS logs the outcome, step, detail and raw word in its sealed boot log (`dmesg`, `apps/os/start.c`) and exposes them in the system-information registry at `diag/dram-restore` (`info` and `info diag/dram-restore`, `apps/os/obs-devices.c`), without touching any RTC word owned by the FEL gate or breadcrumbs:

| `outcome` | `step` | `detail` (`bits 15:0`) | Meaning |
| --- | --- | --- | --- |
| `1` (`restored`) | `0` (`none`) | `1` or `2` | Restored from copy A (`1`) or copy B (`2`) |
| `2` (`declined`) | `1` (`policy_gate`) | `1` OS fault (`0xfa......` in `FAULT`), `2` one-shot retrain consumed, `3` disabled (`EXPERIMENTAL=0` and `TEMP_BAND_MC=0`) | Policy gate selected full training |
| `2` (`declined`) | `2` (`selector`) | `vendor_selector() & 0xff` (expected `0`, SD0) | Boot medium is not SD0 |
| `2` (`declined`) | `3` (`sd0_state`) | `1` `[0x83c14]!=1`, `2` `[0x83648]!=0x838f8`, `3` `[0x838f8+0x20]!=0x83858`, `4` `[0x83858]!=0x04020000`, `5` `[0x83858+0x14]!=0x04020200`, `6` `[0x838f8+0xa8]!=0x5b32d`, `7` `[0x838f8+0x90]!=512`, `8` `[0x838f8+0xe8]==0` | Unexpected boot0 SD0 controller metadata |
| `2` (`declined`) | `4` (`capacity`) | `1` `SCTLR & 0x1005 != 0`, `2` `CNTFRQ` neither `0` nor `24,000,000`, `3` `max(unit_a, unit_b) + 128` wraps 32 bits, `4` card sector count `[0x838f8+0xec]` too small | CPU cache/counter or card-capacity check refused |
| `2` (`declined`) | `5` (`helper_crc`) | `3` | Both helper copies A and B failed CRC-32 |
| `2` (`declined`) | `6` (`record_select`) | `(err_b << 8) | err_a`; per-copy codes: `1` geometry, `2` header CRC, `3` payload CRC, `4` chip ID, `5` boot0 checksum, `6` strap CRC, `16` temperature, `17` blank/bad magic, `18` generation zero, `19` payload length out of range | Neither record copy passed admission |

If RTC `FAULT` (`0x07090110`) already holds an OS fault (`0xfa......`, left by a serving-OS hang), `card_policy_gate` falls back directly to full training without modifying `FAULT`, `ESR`, `ELR` or `FAR`. After restore starts, a readback, size or sampled-memory failure stores its error in SRAM `0x8601c` and enters `card_stop`: when `FAULT` is zero or holds an earlier `0x0c06xxxx` card-stop crumb, `card_stop` clears `ESR`/`ELR`/`FAR` (preventing mixed decodes), writes `0x0c060000 | code` (or `0x0c060100 | code` plus `GP2 = A733_CARD_FEL_RETRAIN` on an autonomous cold boot), and halts; if `FAULT` already holds a non-`0x0c06` fault, `card_stop` leaves `FAULT`/`ESR`/`ELR`/`FAR` and `GP2` intact so the watchdog returns to FEL with the OS fault preserved. The default derived image enforces the THS temperature band (`--temp-band-mc`, default 15,000 m°C, basis not yet measured) and rejects un-stamped records (`INT32_MIN`). `--experimental-unknown-temperature` admits un-stamped room-temperature records for supervised bench tests while keeping false physical and thermal qualification fields in its manifest.

The host interface takes `--boot0`, `--restore-set`, `--allocation`, `--backup` and `--output`, plus optional `--io-budget-ticks`, `--temp-band-mc` and `--experimental-unknown-temperature`. The allocation must bind the ordinary backup's hash and capacity, contain two disjoint reserved record units, and keep every live slot extent inside its slot region and clear of the record units. The output holds `boot0-card-restore.bin`, `card-ddr-helper.bin`, `manifest.json` and a `helper-plan/plan.json`. `tools/card-fel-image.py --restore-variant manifest.json` is the only packager that accepts the derivative, composing it with the FEL recovery gate into `boot0-fel-first-stage.fex`; `tools/prepare-microsd-boot.py` refuses restore variants so an ungated boot0 cannot leave `card_stop` without an armed watchdog.

Read caps: the first valid helper uses 22 sectors (11,260 bytes) and the two records 48 sectors (35,840 bytes total). A bad first helper followed by a valid second uses 47,104 bytes; the format caps both helpers and both records at 226 sectors, 115,712 bytes, under one non-refreshable four-second budget. Restore performs 879 masked PHY writes and up to 89 rewrites of other wide-memory halfwords, a readback pass and a separate 879-read final pass; the quick check writes and reads 262,392 bytes each way. `checks/card-ddr.py` executes the exact composed first stage in Unicorn across 50 cases with real card-boot defaults (`CNTFRQ=0`, `SCTLR=0x00c50838`): warm/request gate paths, temperature-stamped and experimental restore, `CNTFRQ=0` and `24 MHz` admission, foreign `CNTFRQ` and enabled `SCTLR` refusals, non-SD0 selector and every boot0 SD0 metadata refusal, undersized capacity refusal, THS calibration and GPADC24M clock-restore invariants, temperature refusals, corrupt-record fallbacks, exact SRAM decision words on every path, bench `card_stop` returning to FEL with RTC `FAULT` preserved, autonomous one-shot retrain without looping, OS-fault preservation, ungated-packaging refusal, live-slot overlap refusal, inactive timer equivalence, and host `validate_variant` refusals.

## RAM-only implementation contract

The implementation admits only the fixed 899-entry set and its recorded P-state-0 captures. The builder binds the analysis file by SHA-256, checks the capture chip ID, training kind and stage tables, and uses the pinned boot0 parameter set 5 for the strap CRC. Capture words 32–51 are 32-bit values: the record encodes their 40 little-endian halfwords as a run at `0x83278`. Temperature is unknown (`INT32_MIN`, limit zero), so the profile is restricted to the supervised room-temperature cold-start experiment.

The wrapper keeps its entry and mailbox at `0x85000` and `0x86000`. The record occupies at most 24 KiB at `0x87000`, ending before the FEL shadow at `0x8e000`. The restore helper and its compiled address and mask allowlist occupy at most 32 KiB at `0x92000`; a private 16 KiB stack ends at `0x9f000`. These intervals lie in CPU-routed shared SRAM (`0x74000..0xf3fff`, [ROM analysis](../vendor-firmware/boot-rom-and-boot0.md#sram-stack-and-the-shared-sram-routing)). The host backs up and verifies every added upload interval before launch.

Admission checks both CRCs, the record geometry, the actual SID, the pinned boot0 checksum, the set index and the selected parameter CRC before editing parameters, and requires the complete compiled address and mask sequence, so a valid CRC cannot authorize another MMIO destination. It admits no separate mode-register writes: boot0 consumes MR14 and MR15 from words 50–51. The wrapper clears training bits 29:16, selects initialization-only step 1 and P-state 0, and enables boot0's saved-value path through `dram_tpr1` bit 31. The call at `0x56142` becomes a Thumb BLX to an ARM trampoline that preserves the original arguments, applies and checks every PHY write with `MicroContMuxSel` clear, restores the mux to 1, then calls boot0's `0x4bca8`.

The helper writes every entry, then reads every entry back in a separate pass. Two PHY memories store words wider than an APB access: the ACSM memory (`0x0a982000`–`0x0a983fff`, 64-bit words) and the PHY data memory (64 KiB from `0x0a9b0000`, 32-bit words). Each holds a halfword write until the word's highest halfword is written, and reads return the stored word until then. The helper therefore writes the whole word of each entry in those ranges in ascending halfword order and rewrites the halfwords that are not entries with their stored values (89 rewrites for this set). The PIE and message-block loaders in boot0 also write every halfword in ascending order.

A readback mismatch does not end the pass: mailbox words 11–13 keep the first mismatch's address, expected and read values, word 27 counts mismatches, and words 28–31 hold the second to fifth as profile index (upper half) and value read (lower half). A failed pass exits directly to the wrapper's saved SRAM context with error 7 and must not resume boot0. After a successful `init_DRAM`, the wrapper checks the size, reads every entry back a second time and runs the [quick check](#the-quick-check-covers-address-lines-and-sixteen-windows-below-4-gib); a mismatch in the second readback fails with error 15. Failures have distinct mailbox codes for record geometry, header CRC, payload CRC, chip ID, boot0 identity, strap, PHY readback at the hook, PHY readback after `init_DRAM`, size and memory comparison. The host writes no RAM page after a reported restore failure.

The second readback runs the PHY microcontroller clock. After the hook, boot0's final PHY stage (`0x4f46c`, here `0x5a210`) ends with `UcclkHclkEnables` = 2 (`0x5ae9a`) and `MicroContMuxSel` = 1, and then, for an LPDDR5 set, `0x57310` runs twice on these boards (`dram_tpr13` bit 6, `0x579ce`). It clears `MicroContMuxSel`, sets `UcclkHclkEnables` to 3, reads thirteen halfwords of the message block from `0x0a9b0026` to `0x0a9b004c` (including `0x0a9b002c` and `0x0a9b0030`), programs controller timing from their maxima, writes `UcclkHclkEnables` = 0 (`0x5749a`) and sets the mux to 1 (`0x574ac`). No other boot0 code after the hook writes the data memory or `UcclkHclkEnables` (`0x4bca8`, `0x5a210`, `0x4b7ec`, `0x561a0`, the size probe `0x4b74c` and the simple test `0x4b4cc` do not). No code writes `MicroReset`, which stays 1, so the training firmware stays stalled while the clock runs. With the clock off the data memory reads 0 over APB. The second readback therefore sets `UcclkHclkEnables` to 3 after clearing the mux, as `0x57310` and the capture reader do, and writes back the value it read (0 on boot0's path) before setting the mux to 1.

The quick check finds gross errors only; the March C- qualification stays required. Host instruction checks exercise the real wrapper and helper with modeled boot0 calls and MMIO, require exact fault codes and zero later memory accesses for wrong-board, CRC, readback and quick-check failures, and establish software ordering only.

### The quick check covers address lines and sixteen windows below 4 GiB

`restore_check` in `boot/a733/ddr-restore.c` runs after the second readback pass with the MMU and caches off. In AArch32 it reaches DRAM only from `0x4000_0000` to `0xffff_ffff`, the first 3 GiB of the 12 GiB map. Both card and FEL restores use it.

- **Address lines 2–31.** It writes a distinct word at `0x4000_0000` and at `0x4000_0000 + 2^k` for k = 2..31, reads all 31 back, then repeats with the complements. A stuck or shorted address line makes two words share a location. For single-bit offsets this also tests the linear decode below 4 GiB.
- **Data.** Sixteen 4 KiB windows start at `0x4000_0000` and are 192 MiB apart; the last ends at `0xf400_0fff`. Each of four passes writes all windows before reading any: a rotating one (word i holds `1 << (i mod 32)`), its complement, the word address XOR `0xa55a5aa5`, and that value's complement.

The check touches 65,616 distinct bytes and writes and reads 262,392 bytes each way. A mismatch stores the bytes read so far, the address, and the expected and actual word in mailbox words 10–13. Mailbox words 25 and 26 hold the low word of the 24 MHz counter at the start and end of `restore_check`; the host reports the difference as the check time.

### The FEL runner falls back through one watchdog reset

`tools/run-ddr.py` with a restore build also takes `--fallback-build`, the plain four-P-state wrapper for the same boot0. The run has at most one WDT0 reset and one full training:

1. Before any launch it requires the reconnect access rule for the port, reads the SID over FEL and compares it with the record's chip ID. A mismatch skips the restore and runs the plain wrapper on the same instance.
2. It requires WDT0 disabled, then arms it: output 2, configuration 1 (system reset), mode `0x41` (enabled, four seconds) and restart word `0x14af`, all under key `0x16aa0000`, with readback.
3. One FEL request executes the wrapper and then writes mode `0x16aa0000`, so WDT0 is disabled as soon as the wrapper returns. The runner records the request's duration as `exe_seconds`.
4. A clean restore result, the expected size and the host's two RAM pages end the run with exit status 0.
5. Any other returned result arms WDT0 again. A hang, or a request that fails while WDT0 counts, needs no second arming; the runner sends nothing more to the old instance.
6. Within 20 s of arming, the runner adopts the new FEL instance on the same port. An enabled mode register shows that WDT0 fired. The runner disarms WDT0 and runs the plain wrapper once. Success gives exit status 3.

A missing new instance, an instance whose WDT0 was not enabled, a failed full training or any FEL transport failure stops the run and quarantines the current instance. The WDT0 register values match the launchers in [watchdog.md](../watchdog.md); the runner writes no RTC FEL flag or ROM redirect word.

### The wrapper returns CPU-L and the DSU to the ROM clock point

boot0's board setup leaves CPU-L at 1014 MHz (PLL `0xf8802700`, mux `0x03000000`) and the DSU at 780 MHz (`0xf8801e00`, `0x03000105`). The boot ROM sets both to 494 MHz (PLL `0xf8802600`, muxes `0x03010000` and `0x03010105`) when it is entered. The wrapper returns to the live FEL instance with `bx lr`, so at `finish` in `boot/a733/ddr-entry.S`, whenever the run reached board setup (mailbox word 1 at least 2), it writes the ROM words back. This covers the plain, restore and fallback runs. CPU-B keeps boot0's word, as it does after a ROM entry.

CPU0 runs on CPU-L while this code runs, so each domain follows the CPU clock driver's sequence (`drivers/clock/a733_cpu_clock.c`), timed with the 24 MHz counter:

1. Park the mux on the oscillator, read it back and wait 20 µs.
2. Write N = 38, then write it again with the update bit (bit 26) set.
3. Wait up to 10 ms for the update bit to clear.
4. Wait up to 70 ms for the lock bit (bit 28) on three consecutive reads at least 3 µs apart, then wait 20 µs.
5. Write the final mux with the source field clear (the divider alone), then the final mux, and wait 20 µs.

A domain that already holds the ROM words is left alone. Mailbox word 15 is 0 on success; otherwise it is `0x100` × domain (1 CPU-L, 3 DSU) plus a code. Code 1: the PLL is not enabled or its update bit is set (nothing is written); code 2: update timeout; code 3: lock timeout (both leave that mux on the oscillator). Code 4: the counter does not advance within `0x1000000` polls (the mux stays on the oscillator unless the stop comes during the last 20 µs wait); code 5: the mux did not read back as parked (the PLL is not written). A CPU-L failure leaves the DSU untouched. In every failure case FEL still runs, at 24 MHz at worst. With the CPU on the oscillator the 16,777,216 polls take an estimated tens of seconds (1–3 µs per poll), longer than the four-second WDT0 interval of a restore run, so a stopped counter there ends in the watchdog reset.

`tools/run-ddr.py` refuses a build or fallback build whose manifest lacks `clock_point_word` 15, before any device access. After each run it reads, in the same FEL transaction as the mailbox, the PLL, pattern (+4, +8), LFM (+0x18) and mux words of the three domains, and records them as `cpu_clocks` with word 15 as `clock_point_result`. It requires the boot point: the ROM words for CPU-L and the DSU, `0xf8802700`/`0x03000000` for CPU-B, and pattern and LFM off. A plain or fallback run that does not meet them fails before the RAM-page checks; a restore run falls back through the watchdog reset, whose ROM entry sets CPU-L and the DSU again.

no host check runs the wrapper against a model of the PLL block (`checks/ddr_clock_model.py`) in which the old lock bit stays set until the update bit clears. It checks the order of writes, the waits and the final words. The cases include a wrapping counter and a lock bit that drops once, a lock timeout, an update timeout, a disabled PLL, a mux that does not park, a domain already at the ROM point. It also covers a stopped counter before the first wait, during the update wait and during the lock wait (with the poll limit lowered to 2,000).

### A diagnostic build records every entry around its write

`tools/prepare-ddr.py --variant restore --survey` builds the restore helper with `RESTORE_SURVEY` defined; without the flag the helper's bytes do not change. The diagnostic helper fills a survey at SRAM `0x96000`, inside the helper reservation above the helper's 9,912 bytes:

- **Header, 64 bytes.** Word 0 is `0x59565253` once the write pass starts, word 1 counts the entries recorded, word 2 holds `MicroContMuxSel` before the helper clears it, and words 3–6 hold `UcclkHclkEnables` (`0x0aa80100`), `MicroReset` (`0x0aaa0132`), `DctWriteProt` (`0x0aaa0062`) and `UctShadowRegs` (`0x0aaa0008`) at the hook. Word 7 counts the wide-memory halfwords rewritten with their stored values. Word 8 is 1 once the readback after `init_DRAM` starts; words 9 and 10 hold the `MicroContMuxSel` and `UcclkHclkEnables` values that pass found (1 and 0 on boot0's path).
- **Entries, 8 bytes each from `0x96040`.** For each entry in profile order: the value read before the write, the value read straight after it, the value the readback pass reads, and the mask.

For the 879 PHY entries the survey takes 7,096 bytes, ending at `0x97bb8`. `tools/run-ddr.py` uploads zeros over the survey with the helper and reads it back, so a helper that stops before its write pass leaves no earlier values. `tools/ddr-survey.py` puts each entry in one class, from the masked comparison with the record's value:

| Class | Values read | Meaning |
| --- | --- | --- |
| held | right straight after the write and in the readback pass | The register stores the value |
| already-at-value | as held, and the value before already matched | The write could not be observed |
| stored-later | wrong straight after the write, right in the readback pass | A wide-memory halfword stored with its word |
| changed-later | right straight after the write, wrong in the readback pass | The PHY or a later write changed it |
| unchanged | wrong in the readback pass and equal to the value before | The write did not reach a storage register |
| reads-zero | 0 in the readback pass, although the value before was not | A copy or status register the PHY clears |
| other-value | neither the value before nor the written value | The PHY produced the value |

The last four are mismatches. The runner writes every entry to `survey.json`, records the class counts, the mismatches by register family and the control words in `restore_result.survey`, and checks that the survey's mismatches equal mailbox word 27 after error 7 and 0 otherwise. A survey without its magic word, or with fewer entries than the profile, is an error and the run falls back as usual. `tools/ddr-survey.py SURVEY.BIN --record RECORD.BIN` decodes a saved survey offline.

## Two-copy host selection and standby update

The host tools use `boot-slots.py` allocations and `storage-update.py`
backup-first sessions. The record bytes are version 1. The allocation field
`training_records` assigns copies A and B to separate extents and is
mutually exclusive with `training_record`. The extents lie beyond the boot
area, outside slots and partitions, and inside the backed-up image. The
allocation records the backup's capacity and hash. Physical deployment also
requires reviewed ownership of the record extents.

`training-record.py select --allocation ALLOCATION --card-image IMAGE --record REFERENCE --restore-set ANALYSIS` reads each header before its bounded payload, checks both CRCs and the admitted RAM-restore profile (chip ID, boot0 identity, selected parameter CRC, temperature sentinel, size, register addresses and masks). It chooses the eligible copy with the highest 64-bit generation, A first on a tie. None eligible means `full-training`, before any parameter or PHY edit. The reference is a record from `from-capture` and the fixed analysis file is `restore-set-v4.json`. `plan-standby` takes the same arguments and `--output DIRECTORY`; its `plan.json` becomes the `--slot-plan` input to `storage-update.py plan`.

`plan-standby` targets the other copy, or A when neither is eligible. It refuses a valid record from another board, a repeated active payload and generation exhaustion, and assigns the generation one above the eligible copies. It writes the standby payload first and the header sector last, and binds the non-target copy's inspected header and payload hashes to the current card image. A changed source copy requires a fresh plan. Target ranges must equal their original bytes or the planned bytes; a torn range matching neither refuses conversion and needs a fresh backup and plan. A CRC-invalid standby copy cannot replace an eligible older copy, and preparing an identical update after the new header validates is refused so that it cannot overwrite the fallback. Plan ordering and CRCs do not establish card power-loss atomicity.

## Budgets

| Quantity | Budget | Basis |
| --- | --- | --- |
| DRAM interval with restore | 500 ms | 40 ms measured for the initialization-only path, 34.1 ms quick check measured, 879 writes |
| Helper and record reads | At most 115,712 bytes; one 4 s attempt deadline (`96,000,000` ticks) | Single-sector PIO; physical latency unmeasured (0.821 ms single-sector `mbr_read` on board; leaves 5.5 s below 16 s WDT0 after 5.1 s fallback) |
| THS DDR sensor read | 50 ms poll cap (`1,200,000` ticks); ~10 ms expected | 2-sample average at `28 << 12` period on 24 MHz; closed to reset before return |
| Temperature admission band | ±15 °C (`15,000` m°C, `DEFAULT_TEMP_BAND_MC`) | Not yet measured; conservative default until multi-temperature captures run |
| Record CRC | Bounded by the 24 KiB record limit | Instruction-checked |
| Quick check | 31 address-line words and sixteen 4 KiB windows below 4 GiB; 262,392 bytes each way | Measured on the board by mailbox words 25 and 26 |
| FEL fallback | One WDT0 reset (about 6 s) and one four-P-state training (about 5.1 s) | Only after a failed or hung restore |
| Hook code | 892 bytes in 1,024 bytes of slots 8–15; separate 11,260-byte helper; 872-byte gate | Eight zero presence words; reserved helper extents; fits in 482-sector first stage |
| Pre-admission fallback on a card | One full training in the same boot, about 5.1 s plus any successful reads | Bounded within the gate's 16 s WDT0 by the 4 s I/O cap |

## Open work

1. Run the full-map 12 GiB March C- test after a card DRAM restore under the [memory qualification contract](../memory-qualification.md) (full-map 12,224 MiB March C- has passed after FEL restore on both boards, `1797792994412880056-756723ab` and `1797793097229627417-209f018f`; the boot0 quick check covers only the lower 3 GiB).
2. Capture P-state-0-only training sets at cold, room and hot THS DDR temperatures on both boards and qualify restores across temperatures with temperature-stamped records to replace the unmeasured ±15 °C default band and `--experimental-unknown-temperature`.
3. Complete the remaining physical card negative tests in the [card restore runbook](../board-runbooks/card-dram-restore.md) on port 3-3 (corrupt-record fallback, forced `card_stop` return to FEL, and reading `diag/dram-restore` with an OS image built with `apps/os/dram-restore.c`).
4. Capture and qualify lower P-states before DRAM frequency scaling; restored boots use only the 2040 MHz P-state.
5. Add an EL3 cached burst check covering all 12 GiB in stage 2 before autonomous wide-temperature deployment, and periodic retraining every N boots once drift data sets N.

Registers outside the captured ranges, MR12 and other mode registers, record ageing and memory not covered by the quick check remain risks.
