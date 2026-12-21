# CPU topology queries and measured maximum capacity

**Status.** The optional topology API is implemented and host-checked. The
default OS boots six Cortex-A55 and two Cortex-A76 cores with the API
disabled. [Build selection](../../cmake/sunstone-os-core.cmake) ·
[CPU startup](cpu.md)

## Build selection and application API

Set `SUNSTONE_A733_CPU_TOPOLOGY=ON` to capture identity and cache geometry
on each core at EL1 before scheduling. The query wrappers validate the
immutable table and compare each admitted core's observed affinity and CPU
part with that table. An incomplete snapshot can be retried. An identity
mismatch invalidates topology queries. With the option off, the topology
and split calls return `SS_TOPOLOGY_UNCALIBRATED` with zero counts.
`ss_cpu_observations()` returns zero.
[EL1 capture point](../../platform/a733-smp-cached/continue.c) ·
[Application wrappers](../../runtime/cpu_topology_app.c) ·
[Host cases](../../checks/scheduler-topology-app.c)

`ss_cpu_topology_info()` and `ss_cpu_topology()` copy board policy metadata
and per-core records. The board's admitted and observed masks describe the
hardware available at boot. Actual task placement is constrained by the
image's service and application affinity rules. The scheduler does not use
the capacity table to select a core. [Application API](../../include/sunstone_app.h) ·
[Placement](../../include/a733_smp_placement.h) ·
[Topology design](../designs/scheduler-partitioned.md#cpu-topology-is-immutable-data-observed-operating-state-is-separate)

`ss_work_split_max()` divides work over the caller's CPU mask using the
measured maximum integer weights, 285 per A55 and 1024 per A76. The helper
copies ranges into caller-provided storage and requires enough space for
all selected CPUs. Callers must supply a mask they can actually schedule
and verify the operating state when interpreting the weights.
`ss_work_split()` needs effective-capacity data at the current operating
point. The A733 snapshot supplies no such data and reports an uncalibrated
split for valid input with sufficient storage.
[Calibration table](../../platform/a733/cpu_topology.c) ·
[Split implementation](../../kernel/scheduler/topology.c)

## Capabilities

| Capability | Evidence | Scope |
| --- | --- | --- |
| Identity, cache geometry and LSE atomics | Board-demonstrated on port 3-1 | A dedicated hardware-facts probe read architectural registers on all eight cores. [Hardware facts](../hardware/a733-facts.md#cpu-identity-every-core-read-at-el1) |
| Maximum integer and NEON capacity | Board calibration on port 3-1 with a result mismatch | The [capacity decoder](../../apps/scheduler-capacity/host.py) accepts the captured payload from `1793576407894634321-03a919d6`. It validates seven samples of each kernel per core and reports A76-to-A55 ratios of 3.589 for integer and 4.093 for NEON. The runner recorded a result mismatch against its expectation despite normal return. [Capacity records](../evidence/cpu-topology.jsonl) |
| Maximum-weight work split | Board-demonstrated on port 3-1 | Three paired trials over eight cores preserved exact work and reduced median completion from 43.090 to 26.777 ms. The operating points were CPU-L 1794 MHz at 1000 mV, CPU-B 2002 MHz at 1050 mV and DSU 1274 MHz on bin 4. Entry `1793577150613173047-15e57e89` used a returning OS image and verified seven secondaries OFF and restored DRAM. [Capacity records](../evidence/cpu-topology.jsonl) |
| Effective capacity, energy and topology-driven placement | Open | The table supplies maximum integer capacity at one operating point. No measured effective-capacity or energy data is published. |

## Open work

1. Repeat per-core calibration and the weighted split on an opt-in resident
   image. Verify complete per-core boot observations in the application
   report, exact workload output and current clock readings. The storage
   write test's former returning image reported no observations. Its record
   does not identify the topology option used.
2. Measure application-specific weights before using capacity for placement.
   The fixed-work maximum weights represent integer work. NEON throughput,
   lower operating points, throttling and concurrent memory traffic can
   change the relative throughput. Energy-aware placement needs its own
   per-core measurements.

## Evidence

Board results with a queue entry are records in `docs/evidence/cpu-topology.jsonl`.
Add a record with `tools/evidence.py add`.

<!-- evidence-table:begin -->
3 records in `docs/evidence/cpu-topology.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `cpu-topology-cpu-return-observation-missing` |  |  | `` | returned | failed |  |
| `1793576407894634321-03a919d6` | 2026-11-01 | 3-1 | `8d341cfc3f36` | result-mismatch | failed | run_total 120.97 s |
| `1793577150613173047-15e57e89` | 2026-11-01 | 3-1 | `37d659bd2dc9` | returned | passed | run_total 121.342 s |
<!-- evidence-table:end -->
