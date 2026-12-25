# DRAM controller and memory-bus priority

**Status** — The priority hook, latency window, copy pass and Double Data Rate (DDR) passive thermal trip are implemented and host-tested (`checks/dram-controller.py`). Non-secure Exception Level 1 (EL1) reads of Network System Interconnect (NSI) registers and writes to the nine target-agent words are board-qualified ([DRAM bandwidth](designs/dram-bandwidth.md), [dram-bus-priority.jsonl](evidence/dram-bus-priority.jsonl)). Only `apps/board-bundles-dram` links the priority hook (its board run was inconclusive), and no image links the latency window or copy pass yet. Priority-table writes to ports 2, 14 and 15 and physical latency windows remain unqualified.

The `drivers/dram/` component prioritizes Display Engine (DE) scan-out on the A733 memory bus and measures port-2 read latency under CPU memory load. Separately, the thermal policy triggers passive throttling when the SoC DDR temperature channel reaches 85 °C ([thermal policy](thermal.md)). DRAM training, frequency scaling, voltage and the DRAM firewall remain inside `boot0`. See the [DRAM controller design](designs/dram-controller.md) for the port derivation, 136-byte evidence block layout and board test plan, and the [bus priority design](designs/dram-bus-priority.md) for barrier analysis and failure classes.

## Ports 2, 14 and 15 serve display scan-out

The NSI arbitrates memory-bus traffic among hardware masters. Each initiator port *n* occupies `0x02020000 + 0x200 * n`, and its latency counters run on the memory-bus (MBUS) clock. DE uses port 2, and the input/output memory management unit (IOMMU) page-table walkers IOMMU0 and IOMMU1 that translate DE reads use ports 14 and 15 ([port derivation](designs/dram-controller.md#de-uses-nsi-port-2-and-its-iommu-walkers-use-ports-14-and-15)).

## Priority hook (`drivers/dram/a733_dram.c`)

`a733_dram_priority(io, evidence)` sets mode 0, priority 2 (DE) or 3 (IOMMU0, IOMMU1) and select 1 across ports 2, 14 and 15 through the caller's register read and write callbacks. The framebuffer calls it once per instance while holding the register lock. `SUNSTONE_DRAM_PRIORITY` selects mode `2` (apply table with readback) or `1` (reads only, writing nothing), and compilation fails without one of those values. `a733_dram_address()` admits only the eleven registers the hook touches.

1. Read Clock Control Unit (CCU) `NSI_CLK_REG` (`+0x580`, requiring gate bit 31 and reset bit 30 set) and `NSI_BGR_REG` (`+0x584`, requiring reset bit 16 and gate bit 0 set). A failed CCU read stops with stopping field `10` (`A733_DRAM_CCU_FAILED`). A closed gate or asserted reset records both words and returns failure with stopping field `0` and zero NSI accesses.
2. Read each of the nine port fields (`+0x10` bits 1:0, `+0x14` bits 3:0, `+0x18` bit 0). In mode `2`, rewrite any differing field (preserving unrelated bits) and read it back under the field mask.
3. Stop immediately on the first failed access or readback mismatch, recording stopping field `1 + 3 * port + field` in the evidence block. On failure, the framebuffer retains its register lock, clock tokens and lease, and performs no later NSI access.

## Latency window and copy pass (`drivers/dram/a733_dram_load.c`, `a733_dram_copy.S`)

Compiled only with `SUNSTONE_GPU_DISPLAY_DRAM_LOAD`, `a733_dram_window_step()` runs once per pass of the 1 ms `gpu-display` output loop and programs port 2's counters for 50 ms windows. Phase A runs for 2 s with scan-out alone, and phase B adds eight per-core copy tasks until `stop_at` minus 1 s.

- **MBUS dynamic scaling check.** Before the first window start, the driver reads CCU `MBUS_CLK_REG` (`+0x588`). If `MBUS_DFS_EN` (bit 28) is set, the MBUS clock rate can vary during a 50 ms cycle count, so the step skips port accesses, ends the phases early and sets `A733_DRAM_MBUS_SCALING`.
- **Phases and monotonicity.** Phase transitions (`A733_DRAM_BEGIN_B`, `A733_DRAM_END`) happen only between windows and perform no register accesses. Every 24 MHz counter sample passes `a733_monotonic_advance()`, and a backward sample refuses an in-flight window as late. `phase_ticks_max` (offset 38 of the evidence block) records the longest start or collect span, saturating at 65,535 ticks.
- **Free-running fallback.** Collect reads the read-data register twice. If the two counts differ, the counters did not hold at period end. The driver refuses that window as free-running and disables bit 0 of `+0xc0` before reading in every later collect (seven accesses, adding the disable write before the six reads).
- **Barriers, abandon and failures.** The driver adds zero `DSB` or `DMB` instructions because the framebuffer register path ends each access with `DSB SY` before the closing counter read (`ISB`, `MRS CNTPCT_EL0`). Losing eligibility or calling `a733_dram_window_abandon()` drops an in-flight window with zero register accesses and sets the early-end bit (making the run inconclusive). A busy lock retries on the next step. Any failed register access or failed lock entry (`enter` callback) stores `A733_DRAM_ENDED` with release semantics to stop the copy tasks, keeps the lock held on a failed access for caller retention and latches all later steps to return immediately.
- **Copy pass.** `a733_dram_copy_pass()` checks the phase and application state with acquire loads, returning `-1` before phase B and `0` once ended. During phase B it copies 2 MiB with `a733_dram_copy_2mib` (two `LDP` and two `STP` of 128-bit Q registers per 64 bytes in assembly, since C sources compile with `-mgeneral-regs-only`). `a733_dram_window_block()` packs window counts and copy passes into the 136-byte evidence block.

## Per-boot DRAM decode check

`int a733_dram_decode_check(const struct a733_dram_range *ranges, unsigned count, uint64_t *scratch, unsigned scratch_words)` ([include/a733_dram.h](../include/a733_dram.h)) runs once on core 0 at EL3 with the Memory Management Unit (MMU) off before `platform/a733-smp-cached/memory.c` maps DRAM above the boot image (`0x4800_0000`–`0x7900_0000` and `0x8000_0000`–`0x3_3fe0_0000`). Because write-back mappings permit speculative reads, returning `1` requires linear decode without aliasing across every listed range and Non-secure firewall access.

Three definitions exist in the tree.

- **Default weak stub (`platform/a733-smp-cached/memory.c`).** Returns `0` so diagnostic images that do not opt in map only lower DRAM.
- **Register-based check (`drivers/dram/a733_dram_decode.c`).** Also makes no access and returns `0`, because no pinned source documents the DRAM controller (`DRAMC`) or firewall (`SMC0`/`SMC1`) registers. No image links it yet.
- **Address-test probe (`drivers/dram/a733_dram_decode_probe.c`).** Linked by the OS image. It writes one token to the caller's EL3 scratch word and a second token to the last word of the reserved top 2 MiB block (`0x3_3fff_fff8`), then reads power-of-two offset partners, gigabyte multiples and range endpoints without writing application memory ([12 GiB EL1 map](designs/memory-map-12g.md)). It confirms linear decode on every boot, while Non-secure firewall access rests on the board memory-qualification runs.

## Host checks and budgets

Run `checks/dram-controller.py OUTPUT` (using pinned vendor sources and host toolchains) to execute `checks/dram-priority.c` and `checks/dram-window.c` under AddressSanitizer and UndefinedBehaviorSanitizer, cross-check observed register offsets and bit masks against pinned Linux, U-Boot and manual sources, inspect AArch64 object sizes and barriers, and count instructions in Unicorn.

| Metric | Budget | Measured result |
| --- | --- | --- |
| Hook accesses | 2 CCU reads, 0–27 NSI accesses (9 at table, 0 if NSI off) | 21 NSI from reset, 9 at table, 27 worst case, 9 reads-only, 0 if off |
| Window accesses | Start 6 (+1 `+0x588` on first), collect 6 (7 after fallback), pending 0, <= 4,100 per run | Matches budget (4,009 accesses across 40 phase A and 294 phase B windows in 18 s) |
| Accesses, `enter` calls and counter reads after failure | 0 | 0 |
| Instructions outside callbacks | Hook <= 600, start <= 200, collect <= 300, pending <= 50 | Hook 552 (307 reads-only), start 161, collect 158, pending 39 |
| `DSB` and `DMB` in component objects | 0 | 0 |
| Copy loop | 6 instructions per 64 B, 2 acquire loads per 2 MiB pass | 6 instructions, 2 acquire loads |
| Code size | Hook <= 2 KiB text and <= 128 B data, decode check <= 16 B | Hook 704 B text (588 B reads-only) and 0 B data, decode check 8 B, load code 3,000 B C + 32 B asm |

Detailed host figures live in [dram-bus-priority.jsonl](evidence/dram-bus-priority.jsonl) and [dram-controller.jsonl](evidence/dram-controller.jsonl). Inspect tables with `tools/evidence.py table dram-bus-priority`.
