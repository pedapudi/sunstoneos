# CPU topology queries and measured maximum capacity

**Status.** The optional topology query API is implemented and host-checked.
The default OS boots six Cortex-A55 cores and two Cortex-A76 cores with this
API disabled. [Build selection](../../cmake/sunstone-os-core.cmake) ·
[CPU startup](cpu.md)

## Build selection and application API

Configure with `-DSUNSTONE_A733_CPU_TOPOLOGY=ON` to record each core's
architectural identity and cache geometry at EL1 (kernel privilege) before
scheduling starts. On the first query, the runtime validates the compiled
topology table against each admitted core's observed affinity (`MPIDR_EL1`) and
CPU part number (`MIDR_EL1`). An incomplete boot snapshot can be retried, while
an identity mismatch permanently rejects topology queries. When the build
option is off, the topology and work-split calls return
`SS_TOPOLOGY_UNCALIBRATED` with zero counts, and `ss_cpu_observations()`
returns zero.
[EL1 capture point](../../platform/a733-smp-cached/continue.c) ·
[Application wrappers](../../runtime/cpu_topology_app.c) ·
[Host cases](../../checks/scheduler-topology-app.c)

`ss_cpu_topology_info()` and `ss_cpu_topology()` copy board policy metadata
and per-core records into caller-supplied buffers. The admitted and observed
masks report hardware present at boot, while actual task placement stays bounded
by the image's service and application affinity rules. The scheduler makes no
placement decisions from the capacity table.
[Application API](../../include/sunstone_app.h) ·
[Placement](../../include/a733_smp_placement.h) ·
[Topology design](../designs/scheduler-partitioned.md#cpu-topology-is-immutable-data-observed-operating-state-is-separate)

`ss_work_split_max()` partitions a unit count across the caller's CPU mask
using measured maximum integer weights of 285 per Cortex-A55 and 1,024 per
Cortex-A76. The caller provides output storage large enough for every selected
CPU, supplies a mask it is permitted to schedule and verifies the live
operating point when relying on those weights. `ss_work_split()` requires
effective capacity at the current operating point. Because the A733 table
publishes no live effective-capacity data, `ss_work_split()` returns
`SS_TOPOLOGY_UNCALIBRATED` for valid inputs.
[Calibration table](../../platform/a733/cpu_topology.c) ·
[Split implementation](../../kernel/scheduler/topology.c)

## Capabilities

| Capability | Evidence | Scope |
| --- | --- | --- |
| Identity, cache geometry and Large System Extensions (LSE) atomics | Board-demonstrated on port 3-1 | The hardware-facts probe read architectural registers on all eight cores. [Hardware facts](../hardware/a733-facts.md#cpu-identity-every-core-read-at-el1) |
| Maximum integer and NEON capacity | Board calibration on port 3-1 with a runner result mismatch | The [capacity decoder](../../apps/scheduler-capacity/host.py) accepts the payload from `1793576407894634321-03a919d6`, validates seven samples per kernel on each core and reports Cortex-A76 to Cortex-A55 ratios of 3.589 (integer) and 4.093 (NEON). The runner marked a result mismatch despite normal return. [Capacity records](../evidence/cpu-topology.jsonl) |
| Maximum-weight work split | Board-demonstrated on port 3-1 | Across three paired eight-core trials on speed bin 4 (CPU-L 1,794 MHz at 1,000 mV, CPU-B 2,002 MHz at 1,050 mV, DSU 1,274 MHz), proportional weights preserved exact work and lowered median completion from 43.090 ms to 26.777 ms. Entry `1793577150613173047-15e57e89` ran on a returning image with seven secondaries OFF and DRAM restored. [Capacity records](../evidence/cpu-topology.jsonl) |
| Effective capacity, energy and topology-driven placement | Open | The table supplies maximum integer weights at one operating point only. No effective-capacity or per-core energy data is published. |

## Open work

1. Repeat per-core calibration and the weighted split on an opt-in resident
   image, verifying complete per-core boot observations, exact workload output
   and live clock readings. A former returning storage-write run reported zero
   observations, and its record omitted which topology build option was set.
2. Measure workload-specific weights before using capacity data for placement.
   The maximum weights reflect fixed integer work, while NEON code, lower
   clocks, thermal throttling and memory contention shift relative throughput.
   Energy-aware placement needs separate per-core power measurements.

## Evidence

Board results with a queue entry are records in `docs/evidence/cpu-topology.jsonl`.
Add a record with `tools/evidence.py add`.
