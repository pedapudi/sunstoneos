# Design: a CPU0 return deadline for the returning eight-core workload

**Status: historical.** The standalone returning diagnostics under `boot/a733`
and their host builders were removed in December 2026 because the resident OS
executes the same bring-up checks on every boot. This document and
[workload-bisect.jsonl](../evidence/workload-bisect.jsonl) record what those
board runs established. At the time of removal, the failed-survey path
(reason 3) was board-qualified, while FIQ capture (reason 1), the EL1 cache
cleaner (reasons 1–2), GIC `RWP` waits and status-bit masks were host-tested
only.

In the returning eight-core workload, each core ran a floating-point worker
across 32 one-tick delays plus a background counter task, driven by CPU0's
1 kHz FreeRTOS tick and SGI 0. After the rounds, all cores stopped timers and
interrupts, cleaned the owned writable interval (`0x41200000`–`0x41291000`),
and returned CPU0 to the boot ROM once cores 1–7 reached OFF. Because every
failed check parked silently, the deadline unit gave CPU0 an EL3 return path
that captured every core's state before returning to ROM.

## Failure modes the unit locates

- **GIC restoration comparison.** `restore_local` on CPU0 rewrote SGI/PPI
  group, modifier, configuration and priority words and compared a snapshot
  with the baseline. `GICR_CTLR` bit 3 (`RWP`) and bit 31 (`UWP`) are hardware
  status bits that can assert between reads, causing intermittent false
  mismatches unless masked.
- **Unobserved candidates.** Residual lifetime state, late ticks leaving CVAL
  behind the counter, lost kernel-lock `WFE` wakes, unexpected pending PPIs at
  drain and sustained eight-core load.

## Corrections

- **Wait for RWP.** CPU0's `restore_local` polled `RWP` clear before its
  snapshot (cleanup error 4), and each secondary polled `RWP` right after its
  four restoring stores (cleanup error 7), matching Linux `gic_cpu_init` and
  TF-A.
- **Mask status bits.** All `GICR_CTLR` comparisons ignored bits 31 and 3
  while preserving raw values in records and keeping the `RWP` waits, matching
  masking on `GICR_WAKER`, `GICR_ISPENDR0` and `GICR_PWRR`
  ([multicore-correctness-1025.md](multicore-correctness-1025.md), item 1).
- **Bounded exit after deadline return.** When the ROM answered with a
  deadline record, `tools/workload-bisect-host.py` read the record and owned
  memory, journaled and quarantined the instance, released the board lock and
  exited nonzero (retaining the indefinite hold if journaling or quarantine
  failed).

## Two returning profiles

Passing `--return-deadline` (with `--task-workload`) to
`tools/prepare-secondary-identity-probe.py` added
`boot/a733/workload-deadline-probe.S` and two EL3 patches.

- **Arm.** On CPU0 at EL3 entry, PPI 29 (EL3 physical timer `CNTPS`) was
  configured as Group 0 priority 0 with `CNTPS_CVAL` set to startup deadline
  plus 12,000,000 ticks (0.5 s) and `SCR_EL3.FIQ` set so EL3 preempted any
  EL0/EL1 mask or wait.
- **Capture and return.** On FIQ, failed EL3 survey or unexpected CPU0 SMC,
  EL3 stopped the timer, disabled the EL3 MMU, wrote the 512-byte record below,
  dropped to CPU0 EL1 to clean the 9,280 cache lines of the owned interval via
  `SMC #0x736`, restored `SCR_EL3` and returned to ROM via RVBAR/RMR. A normal
  completion SMC disarmed `CNTPS` and Group 0 before normal return.

| Profile | Added to the workload | What it separates |
| --- | --- | --- |
| `all-core-task-workload-deadline-v1` | Return deadline only. | Whether CPU0 still took interrupts (reason 2 detail 30/0 vs reason 1) and every core's GIC/power/progress state (deadline ~1.5 s, runner wait 10 s). |
| `all-core-task-workload-quiet-deadline-v1` | Also replaced the background `BL ucPortGetCoreID` loop with `WFE` (`--quiet-background`). | Reduced sustained load together with removing `SVC #0x6d` traffic, so it could not isolate load alone. |

The `--top-opp` profile built on the same deadline workload ([cpu-top-opp.md](cpu-top-opp.md)).

### Record at `0x4201b200`

The 512-byte record occupied the start of CPU0's EL1 record page (64-bit
words). The overlay used 12,112 of 12,288 bytes.

| Offset | Content |
| --- | --- |
| 0, 8 | Magic `0x413733444c4e5231`, version 1 |
| 16 | Reason (1 deadline FIQ, 2 early CPU0 exit SMC, 3 failed EL3 survey with `x30` as gate return, 4 refused completion SMC) |
| 24 | Stage (1 captured, 3 captured and cleaned. Reasons 3–4 always end at stage 1) |
| 32, 40 | Counter at capture and armed deadline |
| 48, 56, 64 | `ELR_EL3`, `SPSR_EL3`, `ESR_EL3` (reasons 2 and 4) |
| 72, 80 | `x0` and `x1` at entry |
| 88–128 | `ELR_EL1`, `SPSR_EL1`, `ESR_EL1`, `FAR_EL1` (0), `SP_EL0`, `SP_EL1` |
| 136, 144 | `x29` and `x30` at entry |
| 152 | Acknowledged Group 0 INTID (29, or 1023 otherwise) |
| 160, 168 | CPU0 `CNTP_CTL_EL0` and `CNTP_CVAL_EL0` |
| 176, 184 | `ICC_PMR_EL1` and `ICC_RPR_EL1` (0) |
| 200, 208 | Lines cleaned by EL1 helper and counter after cleaning |
| 216, 224 | Survey state and completed mask |
| 232 + 32·n | Core `n` `GICR_ISPENDR0`, `GICR_ISACTIVER0`, `GICR_ISENABLER0` and power status |
| 496 | `1` once ROM return begins |

### Host behaviour after a deadline return

Any report carrying the magic number was handled as a deadline return. The
runner validated header fields, read the `0x91000`-byte owned writable interval
into `owned-writable-after.bin`, wrote nothing to DRAM and quarantined the
instance for power removal because cores 1–7 could still be running FreeRTOS.

## Invariants and safety

- **Interrupt isolation.** Only CPU0 PPI 29 used Group 0 (invisible to
  Nonsecure drain reads, avoiding GIC-600 erratum 2384374 on SPI/LPI).
- **Residual state.** Deadline return restored only `SCR_EL3`, leaving EL3
  translation registers, PPI 29 and running secondaries unrestored because
  power removal was mandatory afterward.
- **Snapshot limits.** Inner Shareable cleaning captured dirty lines plus any
  later evictions from still-running secondaries rather than an atomic instant.
  EL3 stalls with FIQ masked or CPU0 bus hangs still gave no return.

## Shared files

The historical edits touched shared returning-probe files
(`boot/a733/native-el1-cache-probe.S`, `secondary-identity-probe.S`,
`primary-local-cache-probe.c`, `secondary-local-probe.c`,
`secondary-local-probe.h`, `tools/prepare-secondary-identity-probe.py`,
`tools/run-native-startup-probe.py`), requiring a refreeze of returning bundles
([native-refreeze-1025.md](native-refreeze-1025.md)).

## Qualified and checked figures

Records live in [docs/evidence/workload-bisect.jsonl](../evidence/workload-bisect.jsonl).

| Result | Value | Record |
| --- | --- | --- |
| Port 3-3 fresh lifetime, deadline workload, runs completed of five | 4 passed, run 5 returned via deadline unit at ~12 s with reason 3 | `workload-bisect-run5-gic-restore` |
| Profile with RWP waits, first run | Returned at ~5 s with reason 3, stage 1 (RWP read set again) | `workload-bisect-rwp-set-after-wait` |
| Completed-path cost | CPU0 +22 instructions at EL1 entry and +17 at completion SMC, each secondary +3 at entry and +4 per SMC | `workload-bisect-model-and-host-checks` |
| Capture cost (estimated) | ~150 EL3 instructions and 9,280 `DC CIVAC` (< 1 ms) | `workload-bisect-model-and-host-checks` |

## Limitations and open work

These historical gaps were never closed before the standalone probes were
retired (former instruction and host checks were removed with the probes,
while their recorded results remain in `docs/evidence/workload-bisect.jsonl`,
including `workload-bisect-first-profile-nonreturn` and
`workload-bisect-run5-gic-restore`).

- Status-bit masks, FIQ capture (reason 1) and the EL1 cleaning helper
  (reasons 1–2) never ran on hardware.
- A non-return could not distinguish CPU0 missing FIQ from a hung ROM return.
- Two one-word mitigations remained unused, programming ticks from the live
  counter instead of `CVAL` and enabling the `CNTKCTL` event stream.
