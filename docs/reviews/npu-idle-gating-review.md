# Review package for NPU internal clock gating

**Status: historical code-review record. Resident-queue idle clock gating is
now implemented and board-demonstrated.** Three reviewers (simplicity,
performance and correctness) approved the design with the revisions below on
`work/npu-fastpath-1101` (initial diff `383bfb8a..bc0eef5f`). Current board
measurements (34 gates and resumes at the 10 ms threshold, longest ungate 7 µs,
and two-fetch replay after gated idle) are recorded in [NPU status](../status/npu.md)
(`1796895505999593045-3607f364`, `1796896511913674791-f6838835`,
`1797897496365777912-fafaa229`).

## Scope

Internal clock gating touches only the NPU register window at `0x03600000`
using the vendor VIPLite gate sequence. It leaves the PCK4 power domain, PLL,
852 MHz rate and 800 mV supply unchanged. Gating is opt-in through the
resident-queue power owner ([npu_idle.h](../../include/npu_idle.h)).

## Changes required by the reviews

| Item | Change |
| --- | --- |
| Simplicity 1 | `struct npu_idle_part` (`include/npu_idle.h`) holds register offsets, bit patterns, full-idle mask, idle delay, resume budget and hard settle bound. `include/a733_npu_idle.h` holds A733 constants only. |
| Simplicity 2 | Removed `can_idle` and `ready` callbacks and their NULL branches until an EL0 consumer needs them. |
| Simplicity 3 | Removed transient SUSPENDING and RESUMING phases and recorded `step` (suspend or resume) beside `phase` in `struct npu_idle_failure`. |
| Correctness 4 | A GIC quiet query returning `0` defers gating by 1 ms. Only `-1` latches a fault. |
| Correctness 5 | `npu_runtime_queue_submit()` admits and submits under one raw IRQ lock span and returns `0` (pending) while resuming. |
| Correctness 6 | After resume, the owner rechecks GIC quiet before unlocking and tags any pending IRQ with `NPU_IDLE_RESUME_IRQ`. |
| Correctness 7 | Over-budget resumes always increment `resume_over_budget` and `resume_max_ticks`, retaining the queue only in `strict` mode. |
| Performance 8 | A busy queue arms the owner's alarm one idle delay ahead. Completion interrupts store only a timestamp without waking the owner task. |
| Performance 9 | Added a no-owner baseline variant (`--idle none`) alongside the no-write control and gating variants. |
| Performance 10 | Reported idle-task runtime per window alongside charged CPU time (noting that IRQ time during idle is charged to the idle task). |
| Performance 11 | Used five 12,000-job windows per image (~450 ms each) compared by medians and spread. |

Recommended cleanups completed included passing `q->observed`, removing zero
placeholders and dropping the priority-query hook.

## Invariants

1. **Restricted register window.** Only the clock, shader and status offsets in
   `struct npu_idle_part` are accessed, never the destructive event register.
2. **No reads while suspended.** After the final suspend write, the only read
   is the clock register at resume entry (verifying the stored gate value),
   followed by the ungate pulse and a settle of at least 1 µs before other reads.
3. **Serialized transitions.** Every transition executes under the queue's raw
   local IRQ lock with bounded settle waits.
4. **Idle-only gating.** The owner gates only when the ring is empty, all
   submissions have completed with full idle, lifetime health holds and GIC
   pending/active state is quiet.
5. **No suspended hardware access on submit.** Submitting while suspended posts
   a resume request and returns pending without touching hardware or fences.
6. **First-fault retention.** Any fault preserves its first site, phase, step,
   offset, observed value and expectation with no retries.
7. **Unexpected interrupts are fatal.** Any IRQ while suspended or idle retains
   the queue without device access (attributed to `NPU_IDLE_RESUME_IRQ` when
   caught during resume).
8. **Resume before close.** Closing resumes clocks first and retains ownership
   if resume fails.
9. **Zero-write control and zero-hop fast path.** Control mode (`enabled = 0`)
   runs the identical wake schedule without register writes, and completions
   add only one timestamp store.

## Questions for each reviewer

- **Performance.** Does 10 ms owner preemption stay within the 105% p99 and
  110% maximum limits on ~10 µs jobs, or does it need priority or core pinning?
- **Correctness.** The finite-image virtual timer composition (EL3-installed
  PPI 27 beside the physical tick on PPI 30) relied on control and baseline
  runs.

## Host evidence

Review artifacts were saved under
`~/.cache/sunstoneos/build/npu-fastpath-1101/review-evidence2/`.

| Check | Result |
| --- | --- |
| `checks/npu-idle.py` (`npu-idle/`) | Nine groups covering delayed MMIO, suspended-read limits, injected faults and over-budget resumes in strict and non-strict modes. |
| Retired handoff check (`npu-queue-handoff/`) | Former standalone handoff check (16 owner cases and 9 relink mutations) now superseded by `checks/npu-idle-queue.py`. |
| `checks/npu-idle-report.py` (`npu-idle-report/`) | Baseline, control and gating decoding, three-way comparison and 20 corrupted reports. |

## Limits of the evidence

- Host models used virtual counter ticks and modeled scheduler/GIC behavior.
- Three hardware questions remain open in [NPU status](../status/npu.md#open-work),
  covering shared SRAM access while gated, fault recovery from gated idle, and
  physical energy savings (the PMIC provider has no DCDC2 current readback, so
  an external meter is required).

## Board plan

The standalone `apps/npu-finite/` benchmark images described in the original
review (61,231 jobs across 1 warmup, 1,000 legacy, five 12,000-job windows and
9/11/100 ms idle gaps) have since been retired. Resident-queue idle clock
gating now runs inside the integrated OS image as documented in
[NPU status](../status/npu.md) and [npu-idle-power-owner.md](../designs/npu-idle-power-owner.md).
