# Power, clocks and thermal management

**Status: implemented and host-checked.** Board demonstrations cover specific
PMIC selector reads and writes, PCK600 domain adoption, finite thermal
acquisition, CPU cooling and recovery, and separate GPU and NPU clock
changes. Production protection and combined switching remain open.

## Capabilities

| Capability | Status | Scope | Evidence or design |
| --- | --- | --- | --- |
| PMIC provider and rail leases | Host-checked with returning board observations | The S_TWI0 owner serializes transactions and borrows rail leases until clients collect their results. Enabled DCDC1 at 3.3 V, DCDC2 at 800 mV and CLDO3 at 1.8 V have selector readbacks. | [PMIC](../pmic-runtime.md), [access records](../evidence/pmic-access.jsonl) |
| Shared clocks, resets and power domains | Host-checked with board adoption | The PCK600 owner verifies and pins each supply before publishing ON. Board records cover supply snapshots and adoption of display domain 1 already ON. Adoption leaves policy untouched. A commanded OFF must reach status before the owner releases the pin. | [Power domains](../power-domains.md), [domain records](../evidence/power-domains.jsonl) |
| Finite thermal acquisition and normal return | Board-demonstrated | Both boards return from finite acquisition. The thermal owner samples all five factory-calibrated channels every 25 ms and on alarm or critical IRQ notification. Data-ready IRQ remains disabled. | [Thermal monitoring](../thermal.md), [thermal owner records](../evidence/thermal-owner-events.jsonl) |
| One minute of mixed CPU, GPU and NPU load | Board-demonstrated at NORMAL | All five channels stayed fresh in 481 records including one immediately before the window. CPU-L peaked at 54.374 °C. The CPU owner reported top points at application entry and exit and boot rates at return. | [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Vulkan rendering with NPU speech inference | Board-demonstrated at NORMAL | Port 3-3 recorded 758 fresh rows in 94.654 s. Sensor peaks were 46.9 °C on CPU-B, 47.1 °C on DDR, 49.2 °C on NPU, 47.2 °C on CPU-L and 46.9 °C on GPU. All 21,600 frames and 10,800 inferences matched. | [Record](../evidence/gpu-vulkan-on-board.jsonl) `1797958268248691137-d95583cd` |
| CPU cooling between Vulkan draw pairs | Board-demonstrated at a 44 °C test trip | On 3-3 CPU-L reached 44.082 °C. The CPU owner reported 1196, 1404 and 910 MHz for CPU-L, CPU-B and DSU. The NPU completed one matching inference under throttling. The application resumed rendering after all three rates returned to their top points. | [Cooling record](../evidence/gpu-vulkan-on-board.jsonl) `1797967938495681619-e7e0ee5b` |
| CPU cooling during Vulkan admission | Board-demonstrated at a 44 °C test trip | On 3-3 CPU-L was at 44.144 °C on entry and 41.168 °C at successful return. The NPU completed a matching inference under throttling. After both fences the CPU owner reported 1794, 2002 and 1274 MHz for CPU-L, CPU-B and DSU. | [Admission record](../evidence/gpu-vulkan-on-board.jsonl) `1797969251142204379-9dc42682` |
| Bin-4 CPU thermal step and recovery | Board-demonstrated with a lowered trip | Six workers trigger the 44 °C test trip on port 3-3. CPU-L, CPU-B and DSU reach 1196, 1404 and 910 MHz with both rails at programmed 800 mV in 25.001 ms after the trip sample. Cooling restores the top clocks in 24.999 ms after the trip clears. | [Power and thermal records](../evidence/power-thermal.jsonl), [clock order](../cpu-clock.md#the-thermal-policy-selects-operating-points) |
| CPU cooling with both accelerator queues open | Board-demonstrated at a 44 °C test trip | On port 3-1 the GPU refused new submissions and drained its three accepted jobs. The NPU continued through the CPU step. Both queues produced correct fresh outputs after recovery. [Protocol](../designs/concurrent-accel.md#passive-cooling-with-live-queues) · `1797901869964017559-fc9069d8` |
| NPU rate changes between jobs | Board-demonstrated on 3-1 | After local stops the synchronous service restarted at 492 and 852 MHz with DCDC2 set to 800 mV. All 40 results matched. | [Control and comparison](../designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops) |
| Cooling requests | Host-checked | The `thermal/policy` row in `sensors` reports sensor freshness and time spent requesting each cooling stage. Use `clocks` to check actual rates. | [Observation guide](../designs/thermal-owner-events.md#observing-cooling-during-a-workload) |
| Thermal floor and critical stop | Host-checked | The bin-4 floor is 1014 MHz per CPU cluster and 598 MHz for the DSU. The OS uses 90 °C CPU passive and 110 °C critical trips. The bare-board CPU soak on port 3-1 used the top points for 608 s, reached 65.2 °C and triggered no trip. | [Thermal qualification](../designs/thermal-management-qualification.md), [soak](../thermal.md) |
| CPU top points and rail normalization | Board-demonstrated | DCDC5 reads 1000 mV at 1794 MHz for CPU-L and 1274 MHz for the DSU. DCDC3 reads 1050 mV at 2002 MHz for CPU-B. Guarded development runs normalize both selectors to 800 mV at verified boot clocks before launch and after validated normal return. | [Top points](../designs/cpu-top-opp.md), [top-point records](../evidence/cpu-top-opp.jsonl) |
| Processor performance modes | Separate board runs for each accelerator | On bin 4 the OS boots High. The GPU starts at 1008 MHz and 960 mV, and the NPU starts at 852 MHz and 800 mV. The live GPU reached 600 MHz and 800 mV and returned to High. The NPU restarted at 492 MHz and then 852 MHz across local stops. | [Performance modes](../performance-modes.md), [GPU](gpu.md), [NPU](npu.md), [mode records](../evidence/performance-modes.jsonl) |

The bin-4 boot switch requests the CPU top points once all five sensors have
valid readings at NORMAL. The boot request expires after a 500 ms admission
window. The GPU and NPU select their startup rates independently
when their services open. USB0 operation 8 exposes runtime mode requests on
supported bins. A live GPU transition requires firmware idle and exclusive
DCDC4 authority. An NPU transition requires local stop while the NPU owner
retains the PLL and power resources. A completed transition can leave a block
at its new point if a later block fails. Thermal interruption ends the
remaining sequence and invalidates the readback. [OS service](../os-image.md#performance-mode-service-usb0-operation-8)

In production, CPU and GPU passive trips first select intermediate CPU points
on managed bin-4 chips. At 100 °C on those channels, at 85 °C on the DDR
channel, or with readings older than one second, the policy selects the floor.
The floor stays active until all passive and stale conditions clear. A
critical sample or loss of a channel for more than five seconds requests a
stop to FEL. During halt the CPU clocks have already closed. The
[linked OS check](../../checks/os-cpu-return-services.py) exercises sensor
loss in that state and verifies the reading survives through orderly
sensor shutdown. GPU queue admission is reduced during throttling. An open NPU
can continue with fresh readings at THROTTLE. Its admission expires with
the readings and a critical stop requests terminal local stop. The
[supervisor check](../../checks/os-stop-supervise.c) verifies that a
critical trip overrides a card reboot during owner shutdown or core parking.
The watchdog fallback and reset target follow the same decision.
[Thermal policy](../thermal.md), [OS owner](../../apps/os/thermal.c)

## Open work

1. Qualify sensor accuracy and IRQ71 delivery, then use a reviewed lower
   critical trip to demonstrate bounded workload retirement and board return.
   Floor transitions, thermal equilibrium and production thresholds remain open.
2. Verify safe retirement and recovery after faults under application load.
   Physical rail voltage and settling need independent measurements.
3. Observe fitted PMIC identity and BLDO5, and verify radio supply routing.
   Resolve DCDC8 and DCDC9 selectors 88–127, which stay raw because the
   pinned Linux and U-Boot sources disagree.

## Management processor

E902 management firmware does not run in the native boot package. The
read-only remote-writer check requires documented E902 gate state and checks
the predecessor start indicator before granting admission. Physical E902 stop
and write drain remain unqualified. The vendor firmware's APBS0, S_TWI0,
PL0/PL1, RTC and SRAM accesses conflict with current OS owners. An owned
interrupt-driven mailbox loopback with the remote core's writable memory
excluded is the first management milestone. System suspend and resume require
shared-resource handoff and qualified wake and recovery. The remote-writer
mask reserves the former OR100 bit because the A733 has no OR100.
[Qualification plan](../designs/thermal-management-qualification.md),
[remote writers](../remote-writers.md)

## Evidence

Board results are records in `docs/evidence/power-thermal.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
3 records in `docs/evidence/power-thermal.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1796969886282485097-c145b121` | 2026-12-11 | 3-3 | `b034a289fe5b` | failure-return | failed | run_total 24.21 s, cpul_passive_sample 45.694 °C, heat_to_intermediate 900001 µs, cooldown_to_top 199999 µs |
| `1796970039116411798-79176c1b` | 2026-12-11 | 3-3 | `95a62db327a2` | returned | passed | run_total 20.503 s, cpul_start 37.51 °C, cpul_passive_sample 45.074 °C, cpul_cleared 41.23 °C, pass_to_intermediate 25001 µs, heat_to_intermediate 800001 µs, cleared_to_top 24999 µs, cooldown_to_top 199999 µs, middle_cpu_l 1196 MHz, middle_cpu_b 1404 MHz, middle_dsu 910 MHz, middle_dcdc5 800 mV, middle_dcdc3 800 mV, checked_matrices 586342, max_pll_park 300 µs |
| `1797901869964017559-fc9069d8` | 2026-12-21 | 3-1 | `63a01050a6fc` | returned | passed | run_total 26.759 s, cpu_b_passive 44.082 °C, gpu_drained 3 jobs, npu_between_marks 2793 jobs, refusal_to_step 35.735 ms, refusal_to_recovery 129.723 ms, replay_gpu 752 jobs, replay_npu 16756 jobs, replay 100 ms, checked_sweeps 5967 |
<!-- evidence-table:end -->
