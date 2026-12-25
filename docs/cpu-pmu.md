# Per-core cycle and event counts for measurement regions

**Status.** Implemented in [platform/a733/cpu_pmu.c](../platform/a733/cpu_pmu.c)
and checked under Unicorn instruction emulation and QEMU Cortex-A55 and
Cortex-A76 models. Core 0 (Cortex-A55) passed on port 3-3 in
`apps/board-bundles-cpu` (`cpu-pmu-board-core0` in
[evidence/cpu-pmu.jsonl](evidence/cpu-pmu.jsonl)). Cortex-A76 cores 6 and 7
remain open on hardware. Design budgets and trade-offs live in
[designs/cpu-pmu.md](designs/cpu-pmu.md).

The Performance Monitoring Unit (PMU) module measures one code region on one
CPU core. At region start it zeroes up to six hardware event counters and reads
the 64-bit cycle counter (`PMCCNTR_EL0`) and generic architectural counter
(`CNTPCT_EL0`). At region end it reads them again and writes the differences
into a 64-byte record for board A/B comparisons.

## A pinned EL1 task calls begin and end

[include/a733_cpu_pmu.h](../include/a733_cpu_pmu.h) declares two functions.

```c
struct a733_cpu_pmu_region region; /* caller's stack (24 bytes) */
struct a733_cpu_pmu_record record; /* caller's result buffer (64 bytes) */
if (a733_cpu_pmu_begin(&region) == A733_CPU_PMU_OK) {
    work();
    a733_cpu_pmu_end(&region, &record); /* check record.status */
}
```

Every caller must meet three requirements.

- **Run at EL1.** Only tasks started at EL1 by the privilege hook
  (`npu_service_task_privileged` in
  [patches/freertos-smp-privileged.patch](../patches/freertos-smp-privileged.patch)
  or `board_application_task_privileged` in [apps/os/main.c](../apps/os/main.c))
  may call these functions. At EL0, `PMUSERENR_EL0` is zero, so accessing `DAIF`
  or PMU registers traps into the EL1 synchronous-exception panic. EL0 clients
  request measurements from an EL1 worker.
- **Pin affinity to the current core.** `a733_cpu_pmu_begin()` checks
  `vTaskCoreAffinityGet(NULL)` and refuses any mask other than `1 << core`. No
  peer task may change the measured task's affinity during a region, because a
  task migrated away and back passes the end-of-region core check with wrong
  counts.
- **Call from task context.** Interrupt handlers cannot call
  `a733_cpu_pmu_begin()` because `vTaskCoreAffinityGet()` is a task-level
  kernel API.

Hardware counters count everything executing on that core during the region,
including interrupts and other tasks, so A/B runs keep the measured core idle
otherwise. Regions exclude `SMC` calls because `MDCR_EL3.SPME` is zero and
counting EL3 time depends on SoC debug authentication signals.

## The record

`struct a733_cpu_pmu_record` is little-endian and occupies one 64-byte cache
line.

| Offset | Field | Meaning |
| --- | --- | --- |
| 0 | `format` | `1` (`A733_CPU_PMU_FORMAT`) |
| 1 | `core` | Core that ran `end`, or `0xff` when `end` refused its arguments |
| 2 | `counters` | Event counters used, `min(PMCR_EL0.N, 6)` |
| 3 | `supported` | Bit `i` set if event `i` is implemented and assigned a counter |
| 4 | `overflow` | Bit `i` set if 32-bit event `i` wrapped (count reported as zero) |
| 5 | `status` | `enum a733_cpu_pmu_status` |
| 6 | `reserved0` | `0` |
| 8 | `midr` | `MIDR_EL1` |
| 12 | `cntfrq` | `CNTFRQ_EL0` |
| 16 | `cycles` | `PMCCNTR_EL0` difference |
| 24 | `ticks` | `CNTPCT_EL0` difference |
| 32 | `events[6]` | 32-bit counts for `INST_RETIRED` (`0x08`), `L1D_CACHE_REFILL` (`0x03`), `L2D_CACHE_REFILL` (`0x17`), `BUS_ACCESS` (`0x19`), `DTLB_WALK` (`0x34`) and `ITLB_WALK` (`0x35`) |
| 56 | `reserved1` | `0` |

Unsupported or overflowed events report zero. On any refusal, every field
except `format`, `core` and `status` is zero. `decode()` and `measured_rate()`
in [checks/cpu-pmu.py](../checks/cpu-pmu.py) unpack the record and compute the
core clock rate as `cycles * cntfrq / ticks` ([cpu-clock.md](cpu-clock.md)). At
2 GHz, an event incrementing four times per cycle wraps its 32-bit counter in
roughly 0.5 s.

## Begin configures the PMU once per core

When a core's private state flag is clear or `PMCR_EL0.E` reads zero (as after
a warm reset, Cortex-A55 TRM D5.4), `a733_cpu_pmu_begin()` configures the PMU
with IRQs masked.

1. Read `PMCR_EL0.N`, refusing `N = 0` with `A733_CPU_PMU_NO_COUNTERS`, and cap
   used counters at 6.
2. Read `PMCEID0_EL0` and `PMCEID1_EL0` to build the `supported` bitmask
   (event `e < 0x20` uses bit `e` of `PMCEID0_EL0`, and `0x20 + k` uses bit `k`
   of `PMCEID1_EL0`, TRM D5.2–D5.3).
3. Write each `PMEVTYPER<n>_EL0` with its event ID and zero filter bits, and
   zero `PMCCFILTR_EL0`, so counters count at EL0 and EL1 only.
4. Disable PMU overflow interrupts in `PMINTENCLR_EL1` (bits `0..5` and 31,
   TRM C2.5) and clear `PMUSERENR_EL0` so EL0 access traps.
5. Enable the used counters and cycle counter in `PMCNTENSET_EL0`, set
   `PMCR_EL0.E` and `LC`, clear `D`, leave `P` and `C` zero (preserving the
   free-running cycle counter for `a733_cpu_cycles_enable`), preserve `DP` and
   `X` and issue `ISB`.
6. Read back every written register once. Only when all match does the module
   mark the core configured and cache `MIDR_EL1` and `CNTFRQ_EL0`. Otherwise it
   returns `A733_CPU_PMU_CONFIG_MISMATCH` and retries on the next call.

Each core owns one 64-byte aligned state line in `.bss` (512 bytes total),
written exclusively by that core with IRQs masked, so the module needs no lock,
`DMB` or `DSB`. Callers passing a record across cores use a FreeRTOS queue,
notification or release store.

## The configured path costs 28 register accesses

On an already configured core, `begin` and `end` each perform 14 system-register
accesses (counting `MSR DAIFSet`) and 1 `ISB`, with zero `CurrentEL` reads,
config readbacks, `DSB`, `DMB` or `SVC` instructions. Counters are accessed
directly via `PMEVCNTR<n>_EL0` without `PMSELR_EL0`, so interrupts cannot alter
counter selection.

- **Begin.** Read `DAIF`, mask IRQs, read `TPIDR_EL1` and `PMCR_EL0`, tail-call
  a leaf that zeroes counters `n-1` down to 0 (`INST_RETIRED` last), clear
  overflow flags (`PMOVSCLR_EL0`), execute `ISB`, read `PMCCNTR_EL0` and
  `CNTPCT_EL0` and restore `DAIF`.
- **End.** Read `DAIF`, mask IRQs, execute `ISB`, read `PMEVCNTR0_EL0`,
  `PMCCNTR_EL0`, `CNTPCT_EL0` and `TPIDR_EL1`, verify the core matches `begin`,
  read remaining event counters, `PMOVSSET_EL0` and `PMCR_EL0` and restore
  `DAIF`.

Zeroing counter 0 last in a tail-called leaf and reading it first in `end`
minimizes the counted window. Both QEMU models and core 0 on hardware count 20
instructions for an empty region.

## Every refusal leaves the core usable

Every refusal returns before altering device state and retains no resources.
`end` fills a refusal record whenever `record` is non-null.

| Status | Raised by | Condition |
| --- | --- | --- |
| `BAD_ARGUMENT` | `begin`, `end` | Null `region` or `record` pointer |
| `NOT_PINNED` | `begin` | Affinity mask differs from `1 << core` |
| `NO_COUNTERS` | `begin` | `PMCR_EL0.N` reads 0 |
| `CONFIG_MISMATCH` | `begin` | Any configuration register readback mismatched |
| `NOT_BEGUN` | `end` | `region` came from a failed `begin` |
| `CORE_CHANGED` | `end` | `end` ran on a different core than `begin` |
| `GENERATION_CHANGED` | `end` | Another region started on this core (rejects nesting) |
| `DISABLED` | `end` | `PMCR_EL0.E` read 0 at `end` |

## Prerequisite: MDCR_EL2 gives EL1 the event counters

[apps/os/continue.S](../apps/os/continue.S) sets `MDCR_EL3 = 0x10000000`
(`TPM = 0`, preventing EL3 traps) and copies `PMCR_EL0.N` into `MDCR_EL2.HPMN`
with `TPM`, `TPMCR` and `HPME` clear, matching the vendor monitor. Leaving
`HPMN = 0` reserves every event counter for EL2 and is CONSTRAINED
UNPREDICTABLE on Armv8.2 cores. A trapped access at EL2 or EL3 enters the EL1
synchronous-exception panic.

## Validation and open work

- `checks/cpu-pmu.py OUTPUT` compiles `cpu_pmu.c` with board SMP flags and runs
  20 Unicorn cases covering configuration, access counts, memory bounds,
  overflows, `N < 6`, readback failures, all refusals, DWARF struct layouts,
  pinned source digests ([checks/cpu-pmu-sources.json](../checks/cpu-pmu-sources.json))
  and the `MDCR_EL2.HPMN` copy in `continue.S`.
- `checks/cpu-pmu-smp.py --output OUTPUT` runs `checks/cpu-pmu-smp.c` on
  two-core QEMU (`-icount shift=0`) for both `cortex-a55` and `cortex-a76`,
  verifying empty regions (at most 24 instructions), exact 2,000-instruction
  loop deltas and refusal paths. QEMU models `INST_RETIRED` only.

Board measurements and the remaining Cortex-A76 core-6 qualification checklist
(`cpu-pmu-board-a76`) are recorded in [designs/cpu-pmu.md](designs/cpu-pmu.md)
and [evidence/cpu-pmu.jsonl](evidence/cpu-pmu.jsonl).
