# CPU, interrupts and scheduling

**Status.** All eight cores start in the native FreeRTOS image. Board evidence
covers finite coherent workloads, interrupt delivery and task context on both
core types. The [one-minute mixed workload](latency.md#capabilities) ran
on both clusters, with the GPU service and dependent loads on CPU0, NPU
work on CPU1, GPU submissions on CPU6 and checked memory streams on the
other five cores. Repeated startup, longer application runs and fault
recovery remain open.

## CPU startup, interrupt delivery and stop

- **Admission and startup.** Cores 0–5 are Cortex-A55 and cores 6–7 are
  Cortex-A76. The hardware core number is MPIDR Aff1, with Aff0 equal to zero.
  Card stage 2 holds secondaries in static OFF before admitting cache ownership.
  The OS monitor publishes the entry and mailbox before releasing that policy
  and requesting power. Each secondary reports arrival and waits for release
  until the primary has completed the power request and cleared its controls.
  A failed check or startup deadline records a failure and stops or parks the
  CPU. The watchdog owns recovery when boot cannot proceed.
  [Stage-2 CPU owner](../../boot/a733/stage2/cpu.c) ·
  [OS monitor](../../apps/os/boot.c) · [entry protocol](../cpu-entry.md)
- **Coherence and IRQ admission.** The monitor verifies core and shared DSU
  identity, publishes initial memory, and discovers GIC-600 redistributors by
  affinity. It powers each redistributor separately from its CPU. All eight
  cores rendezvous after local interrupt setup and again before entering
  cached Nonsecure EL1. The IRQ port saves the integer and floating-point
  context on the default build. Reschedule SGIs use the target's Aff1.
  PPI 30 drives local one-shot scheduler deadlines in the default build.
  Periodic control images use CPU0 for the global tick. CPU0 also handles
  the shared virtual-timer deadline on PPI 27.
  [Cached continuation](../../platform/a733-smp-cached/continue.c) ·
  [IRQ dispatch](../../apps/os/platform.c) ·
  [Timer selection](../../cmake/sunstone-os-core.cmake)
- **Placement and clocks.** CPU0 hosts the supervisor. Default application
  affinity uses the available A55 cores. Explicit application placement can
  include both A76s, subject to the image's grants. The thermal owner runs
  the CPU clock driver and requests the supported speed bin's top CPU-B,
  CPU-L and DSU points. An application can query `ss_clock_ready()` for
  completion of that boot sequence. Measured topology is an opt-in API.
  [Placement](../../include/a733_smp_placement.h) ·
  [Clock owner](../../apps/os/cpu.c) · [Topology](cpu-topology.md)
- **Resident stop.** Application completion publishes a result while the
  OS keeps running. A bench `halt` quiesces devices for USB0 readback while
  secondary cores can still service interrupts. On `reboot usb`, the
  supervisor finishes quiescing owners and requests that each secondary
  stop its timers, mask interrupts and park in EL1. CPU0 proceeds to reset
  after the parking deadline and records any missing acknowledgments. FEL
  entry follows a system reset. Earlier returning images measured secondary
  power-off and restored boot state and DRAM in place.
  [Stop supervisor](../../apps/os/cpu-return.c) ·
  [Bench stop](../designs/failure-return.md)

## Capabilities

| Capability | Evidence | Scope |
| --- | --- | --- |
| Eight-core entry, cache coherence and context | Board-demonstrated in returning images | All eight reached first task and preserved task context across the tested interval. Separate coherent transfer and atomic tests passed on the secondaries. The 32-round workload verified cross-core interrupts and secondary timer delivery through the IRQ frame. [SMP records](../evidence/a733-smp-supervised.jsonl) · [Returning workload](../hardware-worklog-20261031.md) · [Operating-point records](../evidence/cpu-top-opp.jsonl) |
| Pinned eight-core reliability workload | Board-demonstrated in one returning image on port 3-3 | All eight completed 4096 rounds in 4096 ticks with matching payload digests. Seven secondary OFF states, normal return and watchdog disarm were observed. [CPU records](../evidence/cpu.jsonl) |
| Startup from static OFF | Host-checked for the cold stage-2 owner | Returning controls on port 3-1 demonstrated static-OFF normalization and reuse without a replug. The controls exercised a different ownership path from the card loader. [CPU records](../evidence/cpu.jsonl) · [Cold owner checks](../evidence/cold-cpu-static-off.jsonl) |
| Normal and failure endings | Scoped board evidence for returning images. Resident stop implemented and host-checked | Selected GPU, NPU and storage application failures reached FEL with native retirement verified, seven secondaries OFF and no watchdog reset. Those records exercise the returning image's teardown. Resident reset coverage belongs to the [card boot and recovery records](../designs/card-boot.md). [Failure records](../evidence/failure-return.jsonl) |
| CPU and DSU top operating points | Board-demonstrated in finite returning images | Bin 4 runs used CPU-L at 1794 MHz, CPU-B at 2002 MHz and DSU at 1274 MHz. Capacity and recognition checks apply to their measured inputs. [Operating-point records](../evidence/cpu-top-opp.jsonl) · [Capacity](cpu-topology.md) · [Recognition](mimus-cpu.md) |
| Cacheable EL1 table walks | Default enabled. Board-demonstrated on both CPU types | The walk loop, both cluster controls and a 512-frame recognition check passed within their recorded scope. [Table-walk records](../evidence/cpu-table-walks.jsonl) |
| Wait-for-interrupt idle and PMU events | Board-demonstrated on CPU0 in finite probes | A single-core image woke from WFI on all 1,000 ticks in one second. The A55 PMU probe checked six events. All-core interrupt wake and broader A76 PMU qualification remain open. [Power-state records](../evidence/cpu-power-states.jsonl) · [PMU records](../evidence/cpu-pmu.jsonl) |
| Runtime performance modes and CPU fault capture | Host-checked | Physical mode changes, fault-record retention and recovery are open. [Performance modes](../evidence/performance-modes.jsonl) · [Fault capture](../evidence/cpu-fault-reset.jsonl) |

## Open work

1. Run the eight-core workload on the resident image across cold boots. Check
   identity, cache visibility, timer and SGI delivery, payload integrity, and
   context on both A76s. For the ending, capture all seven park acknowledgments
   and a successful reset to FEL.
2. Qualify all-core WFI wake, sustained per-core interrupt and coherence
   workloads, retention, cluster power-down and CPU fault recovery. Track
   scheduler masking and wake timing in the [latency status](latency.md).
3. Qualify runtime operating-point changes under load and follow
   [power and thermal status](power-thermal.md) for thermal recovery.
   Narrow the unresolved longer recognition nonreturn before rerunning it.
   [Return and thermal capture records](../evidence/cpu-return-thermal.jsonl)

## Evidence

Board results are records in `docs/evidence/cpu.jsonl`. Add a record with
`tools/evidence.py add`.

<!-- evidence-table:begin -->
4 records in `docs/evidence/cpu.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793513595977482947-679bf1ea` | 2026-11-01 | 3-3 | `ad25bc86d871` | returned | passed | run_total 69.236 s |
| `1793563765178868625-47ea9df5` | 2026-11-01 | 3-1 | `3baaace90784` | returned | passed | run_total 10.599 s |
| `1793563856677556459-2fc4fcf6` | 2026-11-01 | 3-1 | `61d3d9582ec9` | returned | passed | run_total 10.995 s |
| `1793563904446986983-31e882d1` | 2026-11-01 | 3-1 | `3baaace90784` | returned | passed | run_total 10.524 s |
<!-- evidence-table:end -->
