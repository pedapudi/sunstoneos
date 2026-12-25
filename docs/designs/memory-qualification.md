# Design — returning memory qualification image

**Status** — Implemented, host-modeled and board-passed on both ports for the window scan, page signature and full-map 12,224 MiB March C- after FEL training restore (`1797792994412880056-756723ab`, `1797793097229627417-209f018f`), plus data-line and address-line tests on port 3-1 ([memory-qualification.jsonl](../evidence/memory-qualification.jsonl), [memory-dma.jsonl](../evidence/memory-dma.jsonl)). The bandwidth/latency harness, multi-contract chained resume and DMA0 cache/reachability tests remain open.

See [memory-qualification.md](../memory-qualification.md) for the memory layout, contract fields, build commands and board submission workflow. This design records the mathematical proofs behind the window scan and March C- cache eviction, the Advanced SIMD (NEON) kernel pipeline, the planned DMA0 tests, the failure taxonomy and the `boot0` secure-memory audit.

## Why the window scan detects recovery-region aliases

Each of the four recovery pages holds monitor code or state in lines 0–31 (`0x000`–`0x7ff`) and a beacon word (`pa XOR K`, with `K = 0xa5c3_5a3c_0000_0000`) at offset `0x7c0` (line 31) and in every word of lines 32–63. Before any write outside the 64 MiB window, the window scan reads offsets `0x7c0` and `0xfc0` (lines 31 and 63) of every tested 4 KiB page in 8-page batches (16 loads before the first compare, hiding in-order Cortex-A55 latency when the 4 KiB stride defeats hardware prefetching).

Suppose tested page `T` aliases recovery page `R` and maps line `i` to `f(i)`.

- **XOR or hashed line fault `f(i) = i XOR d`.** For every `d` in `0..63`, either `31 XOR d >= 32` or `63 XOR d >= 32`, so at least one load hits a beacon in lines 32–63.
- **Single stuck line-index bit `k` (offset bit `6 + k`).** Stuck at 1 maps line 63 to line 63 (a beacon). Stuck at 0 maps line 63 to `63 - 2^k >= 32` for `k < 5`, and maps lines 31 and 63 to line 31 (`0x7c0` is a beacon) for `k = 5`.
- **Upper address bits 26–33.** A fault on bit `b` maps page `R + 2^b` to `R`'s beacon, identifying the faulty bit directly. Refusing seeds within 1 of `K` in bits 34–63 guarantees no test pattern mimics a beacon.

Multi-bit stuck line-index faults (such as bits 6 and 11 both stuck at 0) or partial-page aliases remain an accepted residual (`partial-page-alias`), because scanning all 64 lines per page would read 12 GiB (~6 s) on every run.

## Why March C- avoids manual cache maintenance

March C- runs six passes (`up(w P)`, `up(r P, w ~P)`, `up(r ~P, w P)`, `down(r P, w ~P)`, `down(r ~P, w P)`, `down(r P)`) with `P(a) = a + seed mod 2^64`. The planner partitions the slice into <= 256 MiB members grouped into pairs or triples where every member's peers total at least 256 MiB. Each element finishes all members of a group in fixed member order before the next element begins (down elements traverse each member from top block to bottom block).

Because at least 256 MiB streams through at most 8 MiB of CPU data cache between writing a line and reading it back, the survival probability under LRU, pseudo-LRU or random replacement is below `e^-32`. Keeping fixed member order preserves that 256 MiB eviction distance between the last up pass and first down pass (reversing member order would read the last written member straight from cache), with the trade-off that cross-member coupling faults are tested in up order only.

The NEON kernels (`apps/memtest/kernels.S`) alternate register sets `v0–v3` and `v8–v11` (issuing each `LD1` one line ahead of use), prefetch 16 lines (1 KiB) ahead with `PRFM PLDL1STRM` (clamped at member ends), accumulate mismatches into `v24` and test with `UMAXV` once per 2 MiB block. The FreeRTOS port saves floating-point registers across the 1 kHz tick (`vApplicationFPUSafeIRQHandler`).

## Harness and planned DMA0 tests

- **Bandwidth and latency harness.** Runs on core 0 at the 494 MHz boot clock (giving a single-core A55 lower bound). Read (`LD1` four Q registers, ascending and descending without `PRFM`), write (two `STP Q` per 64-byte line to trigger Cortex-A55 write streaming after three lines, Technical Reference Manual r2p0 A6.2.6) and copy kernels run three samples each, followed by a linear-congruential permutation pointer chase inside one 512 MiB-aligned half of a 1 GiB block. If write streaming does not engage, up to 8 MiB (~4%) of dirty lines can remain buffered, making the write figure a 4% upper bound.
- **Planned DMA0 tests (mask bits 5–6, currently refused at admission).** Will test unaligned-offset cache clean and invalidate with stale-data controls (marking a case `MEMTEST_INSENSITIVE` if omitting maintenance does not reveal stale data), plus bit-32 (`0x1_8000_0000`) and bit-33 (`0x2_8000_0000`) reachability against guarded low-32-bit aliases ([DMA address widths](../dma-address-width.md)). Both-bits (`0x3_2000_0000`) is omitted because dropping both bits hits the PCIe window at `0x2000_0000`. Before each DMA start, the image will set `dma_phase` in the record (`DSB SY`) and clear it after completion so any abort or timer exit during DMA blocks later uploads until FEL confirms DMA0 quiet.

## Barriers, failure classes and host-model budgets

Inner March C- loops issue zero barriers. `DSB SY` appears only in data/address-line checks, once per 2 MiB block in page signature, after recovery-digest maintenance, before write-sample closing timestamps and before `platform_exit`. The SError mask bit (`PSTATE.A`) is cleared so SErrors enter EL1 exception capture.

- **Admission refusal.** Stops before writing outside the 64 MiB window and retains nothing.
- **Scan hit, decode fault or digest mismatch.** Stops before the next write and blocks further uploads until reviewed in the run log.
- **Cell mismatch or unconfirmed hit.** Finishes the current group to bound the fault extent and blocks further runs in the session until reviewed.
- **Abort or SError.** Leaves an untrusted record. The host excludes `progress` and its neighbor(s) for the next session.
- **Budget expiry.** Normal stop updating `resume` for chained runs.

Host-model figures (`memory-qualification-host-models` in [memory-qualification.jsonl](../evidence/memory-qualification.jsonl)) are summarized below.

| Metric | Figure |
| --- | --- |
| Tested map and plan | 12,224 MiB in 48 members (23 groups), 256 MiB eviction distance in every group |
| EL1 mapping | 12,288 MiB (12,286 MiB WB, 2 MiB NC) in 8 KiB of tables, 3 `AT` at admission |
| March C- cycles per 64-byte line (write, read, read-write) | 12.19, 21.19, 33.19 (estimated 2.59, 1.49, 0.95 GB/s at 494 MHz) |
| Window scan and page signature | 6,258,688 loads (6.58 instructions/page), 3,129,344 `DC ZVA` + `DC CIVAC` + 6,112 `DSB SY` |
| Image footprint | 41,256 B text, 8,416 B data, 79,840 B BSS, 57,512 B upload |

## Appendix A — `boot0` configures no secure-memory region

In the pinned `boot0` (SHA-256 `829ea8e3…07fabe3`), no 32-bit literal, `MOVW` or `ADR` references the strings `sunxi_smc_config`, `ERROR: SMC is not enabled!`, `smc-v2.c`, `smc_region1_mb >= dram_size_mb` or `sec_mem_map[%d]`, whereas adjacent strings (`mmc_get_mclk`, `mmc_set_mclk`) have literals at `0x5cedc` and `0x5c440`. The full 217-function call graph from the DDR wrapper entries (`0x48fad`, `0x49bdd`) loads zero literals in `SMC0`/`SMC1` (`0x0A00_0000`–`0x0A01_FFFF`).

## Open work

1. Run the bandwidth/latency harness and chained multi-contract resume on hardware after recording acceptance of the three residuals.
2. Implement the DMA0 cache-maintenance and bit-32/bit-33 reachability tests with their stale-data controls and admission authority checks.
