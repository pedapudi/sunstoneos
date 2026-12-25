# Memory qualification image (`a733-memtest`)

**Status** — Implemented and host-modeled (`checks/memtest-plan.py`, `checks/memtest-image.py`, `checks/memtest-emulate.py`). After a USB boot-ROM (FEL) training restore, both boards passed the window scan, page signature and March C- over all 12,224 MiB with zero mismatches in 61.339 s (port 3-1, `1797792994412880056-756723ab`) and 61.328 s (port 3-3, `1797793097229627417-209f018f`). Port 3-1 also passed the data-line and address-line tests separately. The bandwidth/latency harness, multi-contract chained resume and unimplemented DMA0 tests remain open ([memory-qualification.jsonl](evidence/memory-qualification.jsonl), [memory-dma.jsonl](evidence/memory-dma.jsonl)).

`a733-memtest` runs one FreeRTOS task on core 0 at Exception Level 1 (EL1), tests the 12,224 MiB of LPDDR5 DRAM outside its 64 MiB protected window and returns to FEL under the [native probe contract](board-probe-contract.md) (WDT0 watchdog, `SMC 0x734` renewals and checksummed result readback over USB0). See the [memory qualification design](designs/memory-qualification.md) for the beacon and March C- proofs, failure taxonomy and host-model budgets.

## Memory layout and recovery beacons

An *offset* is `physical_address - 0x4000_0000`, and a *block* is 2 MiB.

| Physical range | Contents |
| --- | --- |
| `0x4000_0000`–`0x43ff_ffff` | Protected 64 MiB window (`boot0`, launcher, image, result block), never tested |
| `0x4100_0000` | EL3 monitor entry and EL1 start code |
| `0x4100_1000`–`0x4100_4fff` | Recovery region (4 pages — vector table, recovery code, monitor state, `0x7c0`-byte stack) |
| `0x4100_5000` | 128-byte run contract (zero in image, written by host after upload) |
| `0x4200_3000`–`0x4200_3fff` | Non-cacheable result record (`struct memtest_record`, last page of 16 KiB result block) |
| `0x4400_0000`–`0x3_3fff_ffff` | Tested map (12,224 MiB less excluded ranges) |

Because recovery runs at Exception Level 3 (EL3) with the MMU off, only the four recovery pages (`apps/memtest/link.ld`) are needed to return safely. `apps/memtest/beacons.py` fills offsets `0x7c0`–`0xfff` of each recovery page with a *beacon* (`physical_address XOR K`, where `K = 0xa5c3_5a3c_0000_0000`). Fixed write extents inside the tested map are the data-line line (`0x4400_0000`, 64 B), address-line span (`0x4c00_0000`, 64 MiB, 21 words), harness buffer (`0x1_0000_0000`, 192 MiB) and latency chase table (`0x1_2000_0000`, 256 MiB).

## Run contract, admission and test order

`struct memtest_contract` ([apps/memtest/memtest.h](../apps/memtest/memtest.h)) carries magic `MMSTCON1`, sequence number, march slice `[slice_start, slice_end)` in 2 MiB block indices, test mask, budget in 24 MHz ticks, data seed and up to 10 excluded block ranges. Mask bits select data lines (`1`), address lines (`2`), page signature (`4`), March C- (`8`), harness (`16`), and unimplemented DMA0 cache (`32`) and reachability (`64`). The window scan always runs first.

Before writing outside the 64 MiB window, `memtest_admit()` ([apps/memtest/plan.c](../apps/memtest/plan.c)) refuses invalid magic, unknown or DMA0 mask bits, invalid/unsorted/overlapping exclusions, empty or excluded slices or fixed extents, slices under 512 MiB (which cannot form march groups), seeds within 1 of `K` in bits 34–63, zero budgets, unsupported `DCZID_EL0` (must allow 64-byte data-cache zero by virtual address, `DC ZVA`), data-cache totals outside `1..8 MiB`, remote writers outside `{OR100, CE, USB0}` and any invalid EL1 mapping across the 12 level-1 and 480 level-2 descriptors ([complete map check](designs/memtest-map-admission.md)). The planner cuts the slice into <= 256 MiB members grouped into pairs or triples where the remaining members of each group total >= 256 MiB (48 members in 21 pairs and 2 triples for the full map).

Tests execute in this order (`apps/memtest/kernels.S`), storing each block address in `progress` and renewing the 2 s secure timer and 16 s WDT0 via `SMC 0x734` every 200 ms.

1. **Window scan.** Reads offsets `0x7c0` and `0xfc0` of every tested 4 KiB page (16 loads per 8-page batch) and stops immediately before any write if a word matches a recovery beacon. Covers offset bits 26–33.
2. **Data lines (bit 0, mask 1).** Walking ones and zeros across one word and one 64-byte line at `0x4400_0000` with `DC CIVAC` and `DSB SY`.
3. **Address lines (bit 1, mask 2).** Writes base `0x4c00_0000` and 20 single-bit partners (offset bits 6–25) with unique tags, flushes all 21 and reads back.
4. **Page signature (bit 2, mask 4).** Zeroes line 0 of each page with `DC ZVA`, stores `page_address XOR seed`, cleans with `DC CIVAC` (`DSB SY` per block), checks the 12 KiB recovery digest and verifies every page in 8-page batches. Any foreign page signature proves an alias and stops before March C-.
5. **March C- (bit 3, mask 8).** Runs the six March C- elements with `P(a) = a + seed` across each group's members in fixed member order (streaming >= 256 MiB through <= 8 MiB of cache between writes and reads without manual cache maintenance). Nonzero NEON accumulators trigger a scalar rescan that distinguishes decode aliases (stopping immediately) from cell mismatches (logging the first 32 and finishing the group) or unconfirmed hits. Checks the recovery digest and updates `resume` after each group, starting a group only when the slowest observed rate fits the budget (initial model rate `136,000` ticks/MiB = 1.45 s per 256 MiB).
6. **Harness (bit 4, mask 16).** Three 192 MiB ascending read, descending read and write samples, three 64 MiB copy samples, a 16 KiB–256 MiB dependent-load chase (2^18 loads per point) and clock words from `a733_cpu_clock_report`.

<a id="host-side"></a>

## Result record, residuals and host workflow

`struct memtest_record` ends with an FNV-1a checksum over all earlier words. The host rejects any record whose magic, version, sequence, contract digest or checksum differs. On an abort or System Error (SError) asynchronous abort (unchecksummed), `abort_exclusion` in `apps/memtest/check.py` excludes the `progress` block and its travel-order predecessor (both neighbors during March C-).

Three residuals cannot be detected or survived in software, and `apps/memtest/check.py prepare` refuses to generate contracts until the run log records user acceptance of all three (`remote-writers-or100-ce-usb0`, `bus-stall`, `partial-page-alias`).

- **Remote writers.** The ROM leaves OR100, CE and USB0 enabled, and exclusion is checked only at admission.
- **Bus stall.** A bus hang on a denied access halts the core until the secure timer or watchdog intervenes.
- **Partial-page alias.** A fault aliasing lines 31 and 63 to non-beacon words while another line hits monitor code could corrupt recovery.

`check.py prepare` also blocks new uploads whenever an earlier run requires review (scan hit, decode fault, digest mismatch, leftover DMA0 marker, untrusted record or current-session failure).

## Full-map run on a board

Run all four core tests (data lines, address lines, page signature, March C-) across all 12,224 MiB in one probe submission from a build of `a733-memtest`.

```sh
py="$HOME/.cache/sunstoneos/venv/bin/python3"
$py -B apps/memtest/probe-input.py --march --output IN/contract.bin
$py -B tools/board.py submit BUILD/a733-memtest.elf --port 3-1 --kind probe \
  --input IN/contract.bin --run-seconds 180 --worker NAME \
  --hypothesis TEXT --reference docs/memory-qualification.md#full-map-run-on-a-board
$py -B apps/memtest/check.py verdict --result RUN/output.bin --contract IN/contract.bin
```

The contract sets a 150 s ceiling budget (~62.9 s measured on both boards after FEL restore, ~71 s predicted by the slow model rate), and `--run-seconds 180` leaves 30 s for return. Because `SMC 0x734` renews the 16 s WDT0 every 200 ms, only a stall over 16 s triggers a watchdog reset. `verdict` exits `0` (`pass`) only when every test count matches the full map (6,258,688 scan words, 3,129,344 signature pages, 8,011,120,640 march words), `2` (`incomplete` or `fail`) otherwise and `1` on an untrusted record. Submit with default `--training-dir` to test a DRAM restore (`dram_training_record` non-null) or an empty `--training-dir` to test full training (`dram_training_record` null). Record results with `tools/evidence.py add ENTRY_ID --subsystem memory-qualification` using `verdict --json`.

## Build, host checks and `SUNSTONE_MEMTEST` hooks

`cmake/a733-memtest.cmake` defines the `a733-memtest` target (excluded from the default build, built with `cmake --build BUILD --target a733-memtest`). Under `SUNSTONE_MEMTEST`, the shared returning platform changes three behaviors.

- `platform/a733/platform.c` maps all 12,286 MiB of write-back DRAM with `A733_EL1_DRAM_BLOCK(pa)` and leaves the 2 MiB result block non-cacheable.
- `platform_puts()` caps logs at offset `0x3000`.
- `monitor_init()` writes `(0x57525452 << 32) | a733_remote_writers_excluded()` at `0x4200_3010` and refuses EL1 entry (`finish(4)`) on any writer outside OR100 (bit 1), CE (bit 4) and USB0 (bit 12) ([remote-writers.md](remote-writers.md)).

Run all three host checks without hardware using the commands below.

```sh
PY="env PYTHONDONTWRITEBYTECODE=1 $HOME/.cache/sunstoneos/venv/bin/python"
$PY checks/memtest-plan.py --out OUT/plan
$PY checks/memtest-image.py --elf BUILD/a733-memtest.elf --binary BUILD/a733-memtest.bin --out OUT/image
$PY checks/memtest-emulate.py --elf BUILD/a733-memtest.elf --binary BUILD/a733-memtest.bin --out OUT/emulate
```

`memtest-plan.py` verifies C/Python layout parity, admission refusals, 256 MiB eviction distance and `verdict`. `memtest-image.py` checks recovery placement, beacons, relocations, EL3 stack depth and `platform_init` tables. `memtest-emulate.py` runs the linked kernels in Unicorn over a 64 MiB map, injecting faults and verifying instruction/barrier budgets.
