---
name: sunstone-a733-multicore
description: Diagnose or change A733 secondary CPU startup, GIC-600 initialization, memory coherence and FreeRTOS SMP in SunstoneOS, using the documented physical checkpoints and pinned native-image contracts.
---

# Advance multicore startup from the last observed boundary

Workers can diagnose, implement, review and submit approved jobs through
the queue. The coordinator controls physical runs. Follow the
[board operations skill](../sunstone-a733-board/SKILL.md).
Use [current CPU status](../../../docs/status/cpu.md) and its evidence to establish
what has run. A successful instruction model is not a physical checkpoint.
Read the [Arm/Linux comparison](../../../docs/a733-multicore-reference-audit.md)
before changing CPU power, publication or interrupt initialization. Linux delegates
CPU power-on to PSCI firmware. Its kernel driver alone is not the direct EL3
startup contract. Distinguish required ordering from permitted reference choices.

## Follow the actual native control flow

The A733 has six Cortex-A55 and two Cortex-A76 cores. Its supported topology uses
MPIDR affinity level 1 for the core index and affinity level 0 equal to zero.
Do not substitute the common Aff0 core-index convention or derive SGI routing
from it. Use the [topology and power controller](../../../docs/cpu-start.md) and
[entry protocol](../../../docs/cpu-entry.md).

Trace the observed transition through the relevant layers.

| Boundary | Code and contract |
| --- | --- |
| Entry address and CPU power request | `platform/a733/cpu_start.c`, `docs/cpu-start.md` |
| ARMED, ARRIVED, RELEASE and RELEASED | `platform/a733/cpu_entry.S`, `docs/cpu-entry.md` |
| Identity, revision controls and publication | `platform/a733/cpu_coherence.c`, `docs/cpu-coherence.md` |
| Local GIC state machine only | `platform/a733/cpu_continue.c`, `docs/cpu-continue.md` |
| Cached EL3/EL1 transition and barriers | `platform/a733-smp-cached/continue.c`, `apps/os/continue.S` and `docs/a733-smp-cached.md` |
| Timer and interrupt dispatch | `apps/os/platform.c`, `kernel/scheduler/freertos.c` |

A power-state observation does not prove entry. ARRIVED does not prove RELEASED,
and RELEASED does not prove interrupt readiness, cache coherence or scheduling.
Capture the state needed to distinguish those boundaries, including the matching
core and epoch. Raw ESR/FAR values outside an observed exception path may be
reset or stale contents. Do not interpret them as a captured fault.

## Hold cold secondary CPUs until their entry is published

An OFF sample does not exclude an autonomous wake. The A733 CPU power pages
use the PCK-600 PPU protocol. Bind their identity and capabilities before using
standard policy semantics. Wait for both static-policy acknowledgment and actual
OFF before admitting memory ownership. Preserve that policy until the target's
mailbox, architecture and entry address have been published. The existing
mailbox protocol parks an immediately awakened target until primary power/request
cleanup completes. Only then may the continuation change its wake controls.
See the [cold CPU owner](../../../docs/designs/cold-cpu-static-off.md) and its
[pinned references](../../../boot/a733/stage2/cpu-sources.json).

A55 CLIDR/CCSIDR includes the A733's documented DSU L3. Do not require an
unsupported hypothetical external-cache authority. An in-flight wake can flush
private data into L3 after boot0 cleanup, so acknowledged final OFF must precede
fresh hierarchy cleanup for later DMA. This cleanup cannot retrospectively
protect the monitor bytes that boot0 already loaded. Keep that predecessor
contract and non-Arm exclusion separate from stage2's subsequent-load ownership.

## GIC-600 power and CPU power are separate protocols

Follow the [cached OS startup](../../../docs/a733-smp-cached.md). The OS
uses the local interrupt state machine from the [continuation module](../../../docs/cpu-continue.md).
Its non-cacheable table builder is separate from OS startup.

- Discover redistributor affinity through `GICR_TYPER`. Validate capabilities
  and the last-frame bit across the eight `0x20000` frames. Do not assume
  frame order from one board or a model.
- CPU power alone cannot authorize SGI/PPI access. Wait for equal group
  transition bits in `GICR_PWRR`, write zero to request power for the selected
  core and confirm `RDPD=0`. A rejected request returns to the group check
  within the original deadline. Retain ownership on uncertain access.
- Configure all implemented sources. Check `GICR_IGROUPR0` with mask
  `0x6000ffff` for the software-generated interrupts (SGIs) and private
  peripheral interrupts (PPIs) 29 and 30. Unimplemented bits read as zero.
  Extend the required mask when adding a PPI.
- Keep distributor affinity routing enabled once set. Never clear an enabled
  `ICC_SRE_EL3.SRE`, `ICC_SRE_EL2.SRE` or Secure `ICC_SRE_EL1.SRE` during
  restoration. Arm IHI 0069G §12.1.6 defines those transitions as unpredictable.
- Check interrupt groups from the Secure monitor. With `GICD_CTLR.DS=0`,
  Nonsecure reads of `GICD_IGROUPR` return zero and writes have no effect.
  At runtime check accessible priority, route and enable state.
- Set Secure `ICC_PMR_EL1` to at least `0x80` before entering Nonsecure EL1.
  With `SCR_EL3.FIQ=1`, a lower value blocks Nonsecure access. Verify the
  effective Nonsecure mask and implemented priority bits. A mask of `0xff`
  can round down to `0xf0`, leaving a source at `0xf0` masked.
- Check redistributor wake, system-register access and delivery separately.
  Review the [GIC revision and errata](../../../docs/a733-multicore-reference-audit.md)
  for the interrupt types enabled during delivery and shutdown.

## Match diagnostics to the exact executable

Follow the [host build rules](../../../AGENTS.md#host-builds-and-ssd-writes).
Match symbols and disassembly to the frozen ELF by hash. Verify generated
sources and linked objects. The [cached build](../../../cmake/a733-smp-cached.cmake)
applies [the continuation patch](../../../platform/a733-smp-cached/continuation-core.patch)
to the portable controller.

In a model, give whole-function hooks precedence over instruction hooks at
the same address. Include inlined `CNTPCT_EL0` reads in the modeled clock.

At a checkpoint inside C, reload core, epoch and mailbox identities from validated
storage. Callee-saved registers may hold values assigned by that C function until
it returns. They need not match the earlier assembly frame. Observe the target's
actual SCTLR/TCR banks. Copying primary reset values into every secondary can
hide differences between cores.

Trace counter setup through the executed startup before interpreting CNTFRQ or
converting deadlines. The cached secondary entry writes CNTFRQ before calling C.
A model must execute that write rather than reuse the ROM's initial declaration.
Keep raw ticks and microseconds distinct. Model read-only status bits separately
from writable controls, including GICR_WAKER.ChildrenAsleep. A write value is not
the resulting hardware status. Native code likewise waits for write-pending bits
(GICR_CTLR.RWP, GICD_CTLR.RWP) with a bound and excludes them from comparisons. The board has
read GICR_CTLR.RWP set after a completed wait. Snapshot equalities apply the
per-field status masks (GICR_CTLR, GICR_WAKER, GICR_ISPENDR0, GICR_PWRR).

For [OS shutdown](../../../apps/os/cpu-return.c), distinguish halting with
secondary cores idle from parking them before reset. Parking does not prove
power-off. If a probe powers down a CPU, capture original state before the
first write and restore interrupt state while accessible. Complete the sleep
and power handshake. Require a matching shutdown acknowledgment and an
independent OFF observation before shared cleanup.

A synchronous-exception handler cannot recover an MMIO load that never completes.
If no report returns, mark the location unknown. Choose a narrower observation or
a source-backed correction. Do not declare a suspected instruction the cause.
Preserve entry and return evidence. Check whether the new transition can
also affect earlier startup stages or cleanup.

## Trace local deadlines through the partitioned scheduler

The [partitioned scheduler](../../../docs/designs/scheduler-partitioned.md)
uses a one-shot PPI30 on each core by default. Each CPU programs its own
compare for deadlines and time slices. The shared counter supplies elapsed
time. A local interrupt must not add another tick to global time.

Check the [scheduler build](../../../cmake/scheduler-partitioned.cmake) and
[CPU0 timer selection](../../../cmake/sunstone-os-core.cmake) before diagnosing
a missing interrupt. Control-interrupt builds reserve PPI30 on CPUs 1–7
and keep CPU0 periodic. Some measurement builds also keep CPU0 periodic.
See [scheduler status](../../../docs/status/scheduler.md) for tested cases.

Trace secondary startup through `svc #106` in
[the cached continuation](../../../platform/a733-smp-cached/continue.c).
OS tasks start at [EL1](../../../docs/memory-protection.md). Check interrupt
masking and pending state across the first task restore.

## Check warm-image visibility across security mappings

An upload comparison verifies only the loader's data view. Before reusing code
addresses, establish publication and invalidation for the physical address space selected by the executable mapping.
EL3 maintenance with its MMU off targets Secure addresses. It cannot establish
coverage of an inherited Nonsecure alias merely because the numeric address
matches. See the [reference audit](../../../docs/a733-multicore-reference-audit.md).

If a new code path leaves no observation, check publication before repeating
the launch. A shared byte array in a model cannot verify security-tagged
cache visibility or system-cache retention. Never discard dirty runtime lines
on the assumption that code and tables were clean.

## Separate interrupt delivery, context restoration and task selection

Trace the production vector, saved general and floating-point registers,
per-core stack and nesting state, callbacks and task selection. Check scheduler
and deadline initialization before calling the dispatcher. Account for every
written page and synchronize it through the correct mapping before disabling
caches or transferring ownership.

Mask interrupts before taking final delivery counts. A handler can complete
between a timeout decision and masking. Stale counts can falsely report an
undrained interrupt. Reconcile the final counts with pending/active state before
classifying the result or attempting cleanup.
