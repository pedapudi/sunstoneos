# CPU, interrupts and scheduling

**Status.** All eight cores boot in the native FreeRTOS image on the Orange Pi
Zero 3W (Allwinner A733). Board runs cover finite coherent workloads, interrupt
delivery and floating-point task context on both core clusters. In the
[one-minute mixed workload](latency.md#capabilities), the GPU service and
dependent loads ran on CPU0, neural processing unit (NPU) work ran on CPU1, GPU
submissions ran on CPU6 and checked memory streams ran on the remaining five
cores. Repeated startup across cold boots, longer application runs and physical
fault recovery remain open.

## CPU startup, interrupt delivery and stop

- **Admission and startup.** Cores 0–5 are Arm Cortex-A55 and cores 6–7 are
  Cortex-A76. The hardware core index sits in the Multiprocessor Affinity
  Register (`MPIDR_EL1`) field Aff1, with Aff0 equal to zero. On card boot, the
  stage-2 loader holds secondary cores in static OFF before admitting cache
  ownership. The OS EL3 monitor publishes the entry address and per-core
  mailbox before releasing that policy and requesting power. Each secondary
  reports arrival and waits until core 0 finishes the power request and clears
  its hotplug controls. Any failed check or expired startup deadline records a
  failure and stops or parks the core, leaving recovery to the watchdog timer
  (WDT0). [Stage-2 CPU owner](../../boot/a733/stage2/cpu.c) ·
  [OS monitor](../../apps/os/boot.c) · [Entry protocol](../cpu-entry.md)
- **Coherence and interrupt admission.** At EL3 (highest privilege), the
  monitor verifies core and DynamIQ Shared Unit (DSU) identity, builds and
  publishes translation tables and discovers the eight GIC-600 (Generic
  Interrupt Controller) redistributors by affinity. Each core powers its own
  redistributor separately from the CPU core. All eight cores synchronize after
  local interrupt setup and again before entering cached Non-secure EL1 (kernel
  privilege). On the default build, the interrupt handler saves both integer
  and floating-point context. Cross-core reschedule Software Generated
  Interrupts (SGIs) target each core's Aff1 index. Private Peripheral Interrupt
  (PPI) 30 drives local one-shot scheduler deadlines by default, while periodic
  control builds run a global tick on CPU0. CPU0 also handles the shared
  virtual-timer deadline on PPI 27.
  [Cached continuation](../../platform/a733-smp-cached/continue.c) ·
  [IRQ dispatch](../../apps/os/platform.c) ·
  [Timer selection](../../cmake/sunstone-os-core.cmake)
- **Placement and clocks.** CPU0 hosts the OS supervisor and core services.
  Unpinned application tasks default to the eligible Cortex-A55 cores, while
  explicit placement can include both Cortex-A76 cores within the image's
  grants. The thermal owner drives the CPU clock controller and requests the
  chip speed bin's top operating points for the little cluster (CPU-L), big
  cluster (CPU-B) and DSU. Applications poll `ss_clock_ready()` to wait for
  that startup transition. Measured topology queries are an opt-in API.
  [Placement](../../include/a733_smp_placement.h) ·
  [Clock owner](../../apps/os/cpu.c) · [Topology](cpu-topology.md)
- **Resident stop.** Finishing an application publishes its result while the OS
  continues running. A bench `halt` quiesces device owners for USB0 readback
  while secondary cores remain able to handle interrupts. On `reboot` or
  `reboot usb`, the supervisor finishes quiescing owners and directs each
  secondary core to disable its timers, mask interrupts and park in EL1 (`WFI`).
  After the parking deadline, CPU0 records any missing acknowledgments and
  resets the board into card boot or the boot ROM's USB recovery mode (FEL).
  Earlier returning images instead powered off secondary cores and restored
  boot state and DRAM in place.
  [Stop supervisor](../../apps/os/cpu-return.c) ·
  [Bench stop](../designs/failure-return.md)

## Capabilities

| Capability | Evidence | Scope |
| --- | --- | --- |
| Eight-core entry, cache coherence and context | Board-demonstrated in returning images | All eight cores reached their first FreeRTOS task and preserved task context across the tested interval. Separate coherent transfer and atomic tests passed on all seven secondaries. The 32-round workload verified cross-core SGIs and secondary timer delivery through the IRQ frame. [SMP records](../evidence/a733-smp-supervised.jsonl) · [Returning workload](../hardware-worklog-20261031.md) · [Operating-point records](../evidence/cpu-top-opp.jsonl) |
| Pinned eight-core reliability workload | Board-demonstrated in one returning image on port 3-3 | All eight cores completed 4,096 rounds in 4,096 ticks with matching payload digests, seven secondary OFF states, normal return and watchdog disarm. [CPU records](../evidence/cpu.jsonl) |
| Startup from static OFF | Host-checked for the cold stage-2 owner | Returning controls on port 3-1 normalized static OFF and reused the board without a replug through a different ownership path from the card loader. [CPU records](../evidence/cpu.jsonl) · [Cold owner checks](../evidence/cold-cpu-static-off.jsonl) |
| Normal and failure endings | Scoped board evidence for returning images. Resident stop implemented and host-checked | Selected GPU, NPU and storage application failures returned to FEL with native retirement verified, seven secondaries OFF and no watchdog reset. Resident reset coverage belongs to the [card boot and recovery records](../designs/card-boot.md). [Failure records](../evidence/failure-return.jsonl) |
| CPU and DSU top operating points | Board-demonstrated in finite returning images | Speed bin 4 runs used CPU-L at 1,794 MHz, CPU-B at 2,002 MHz and DSU at 1,274 MHz. Capacity and recognition results apply only to their recorded inputs. [Operating-point records](../evidence/cpu-top-opp.jsonl) · [Capacity](cpu-topology.md) · [Recognition](mimus-cpu.md) |
| Cacheable EL1 table walks | Default enabled. Board-demonstrated on both CPU types | The forced-walk loop, cluster checksum controls and a 512-frame recognition run passed within their recorded scope. [Table-walk records](../evidence/cpu-table-walks.jsonl) |
| Wait-for-interrupt (WFI) idle and PMU events | Board-demonstrated on CPU0 in finite probes | A single-core image woke from WFI on all 1,000 ticks in one second. The Cortex-A55 Performance Monitoring Unit (PMU) probe verified six events. All-core WFI wake and Cortex-A76 PMU qualification remain open. [Power-state records](../evidence/cpu-power-states.jsonl) · [PMU records](../evidence/cpu-pmu.jsonl) |
| Runtime performance modes and CPU fault capture | Host-checked | Physical mode switches, fault-slot retention across watchdog reset and fault recovery remain open. [Performance modes](../evidence/performance-modes.jsonl) · [Fault capture](../evidence/cpu-fault-reset.jsonl) |

## Open work

1. Run the eight-core workload on the resident image across cold boots. Verify
   core identity, cache visibility, timer and SGI delivery, payload integrity
   and floating-point context on both Cortex-A76 cores, followed by all seven
   park acknowledgments and a reset to FEL.
2. Qualify all-core WFI wake, sustained per-core interrupt and coherence
   workloads, retention, cluster power-down and CPU fault recovery. Track
   scheduler masking and wake timing in [latency status](latency.md).
3. Qualify runtime operating-point switches under load and follow
   [power and thermal status](power-thermal.md) for thermal recovery. Narrow
   the unresolved longer recognition nonreturn before rerunning it.
   [Return and thermal capture records](../evidence/cpu-return-thermal.jsonl)

## Evidence

Board results are records in `docs/evidence/cpu.jsonl`. Add a record with
`tools/evidence.py add`.
