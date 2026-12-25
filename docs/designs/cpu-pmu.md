# Design: per-core cycle and event counts for performance measurement

**Status.** Implemented in [platform/a733/cpu_pmu.c](../../platform/a733/cpu_pmu.c)
and documented in [docs/cpu-pmu.md](../cpu-pmu.md). Board-qualified on core 0
(Cortex-A55) in `apps/board-bundles-cpu` and host-tested on Cortex-A55 and
Cortex-A76 models. Cortex-A76 cores 6 and 7 remain open on hardware. Section
numbers below refer to [performance-architecture.md](../performance-architecture.md).

## Purpose and design choices

Board A/B runs in [memory-architecture.md](memory-architecture.md),
[power-authority.md](power-authority.md) and [npu-exact-sum.md](npu-exact-sum.md)
need per-core cycle, instruction, cache-refill, bus-access and TLB-walk counts
with low overhead. See [docs/cpu-pmu.md](../cpu-pmu.md) for the C API, 64-byte
record format, register sequence, `MDCR_EL2.HPMN` prerequisite and validation
commands.

- **Zero interrupts or locks in the measured window.** Counts are polled only
  at `begin` and `end`, avoiding wakeups and tick waits. Each core owns one
  64-byte-aligned `.bss` line (512 bytes total) written with IRQs masked, so no
  lock, `DMB` or `DSB` is needed. The single kernel critical section
  (`vTaskCoreAffinityGet`) completes before any counter is zeroed.
- **Direct register access and tail-call leaf.** Using `PMEVCNTR<n>_EL0`
  directly avoids `PMSELR_EL0` corruption by interrupts. Zeroing `INST_RETIRED`
  (counter 0) last in a tail-called leaf and reading it first in `end` keeps
  empty-region overhead at 20 instructions.
- **Coexistence and scope limits.** Cycle-counter configuration matches
  `a733_cpu_cycles_enable` so both coexist. Inline two-instruction helpers in
  `checks/device-memory-capacity.c` remain separate because a function call is
  longer. Sampling interrupts, EL0 PMU access, caller-selected events, 64-bit
  chained event counters, the DSU cluster PMU and event multiplexing are
  omitted because no consumer needs them.
- **Class 1 refusals.** Every error returns a status code before altering PMU
  state and retains no resources (section 1.8 class 1).

## Pinned sources and unproven items

[checks/cpu-pmu-sources.json](../../checks/cpu-pmu-sources.json) verifies the
hashes of Cortex-A55 TRM `100442_0200_00` (r2p0), TF-A `0892ad4d`
`include/arch/aarch64/arch.h` and the vendor `monitor.fex` disassembly
(`orangepi-build` `a95129bf`). Two references remain unpinned in that file. Arm
DDI 0487 covers `ISB` placement around counter reads, direct counter access
and `MDCR_EL2.HPMN = 0` on Armv8.2, and Cortex-A76 TRM `100798` r4p1
covers A76 event encodings and counter count.

## Qualified figures

| Figure | Budget | Result | Evidence |
| --- | --- | --- | --- |
| Instructions in an empty region (QEMU A55 and A76) | at most 24 | 20 | `cpu-pmu.jsonl`: `cpu-pmu-host-budgets` |
| Loop of 2,000 instructions above empty region | exact | 2,000 on both cores and models | same |
| System-register accesses and `ISB`, begin plus end | at most 28 and 2 | 28 and 2 | same |
| Locks, allocations, MMIO, wake-ups per region | one critical section before window, else 0 | as budgeted | same |
| Record, state and region size | 64 B, 512 B, at most 32 B | 64 B, 512 B, 24 B | same |
| Empty-region cycles, core 0 (A55) on board | at most 150 (provisional) | 64 median, 131 max | `cpu-pmu.jsonl`: `cpu-pmu-board-core0` |
| `L2D_CACHE_REFILL` on A733 A55 | implemented | 1,024 lines counted 1,031 refills | same |

QEMU implements `INST_RETIRED` only, and its cycle counter tracks virtual time.

## Open work

A scheduled board session is needed for record `cpu-pmu-board-a76`
([validation.md](../validation.md)).

1. Configure on Cortex-A76 core 6, record `PMCR_EL0`, `PMCEID0_EL0` and
   `PMCEID1_EL0` and confirm no exception occurs.
2. Measure empty-region instructions and cycles on core 6 (provisional budget
   at most 100 cycles).
3. Measure a known-length loop on core 6 and compare cycles per tick with the
   CPU clock report.
