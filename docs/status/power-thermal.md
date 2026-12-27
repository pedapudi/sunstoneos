# Power, clocks, and thermal management

Status is implemented and host-checked. Board demonstrations cover PMIC
selector reads and writes, PCK600 domain adoption, finite thermal acquisition,
CPU cooling, alarm delivery, a lowered CPU stop and separate GPU and NPU clock changes. Production
thermal protection, combined switching under load, and management-core handoff
remain open.

## Capabilities

| Capability | Status | Scope | Evidence or design |
| --- | --- | --- | --- |
| PMIC provider and rail leases | Host-checked with returning board observations | `S_TWI0` owner serializes transactions and borrows rail leases until reap. Selector readbacks cover enabled `DCDC1` (3.3 V), `DCDC2` (800 mV), and `CLDO3` (1.8 V). | [PMIC](../pmic-runtime.md), [access records](../evidence/pmic-access.jsonl) |
| Shared clocks, resets, and power domains | Host-checked with board adoption | PCK600 owner verifies and pins supplies before publishing ON across domains 0, 1, 2, 3, 4, 5, and 10. Board records cover supply snapshots and read-only adoption of domain 1. | [Power domains](../power-domains.md), [domain records](../evidence/power-domains.jsonl) |
| Finite thermal acquisition and normal return | Board-demonstrated | Both boards return from finite acquisition. The thermal owner samples all five factory-calibrated channels every 25 ms. The interrupt path remains unverified. Production disables data-ready interrupts. | [Thermal monitoring](../thermal.md), [owner records](../evidence/thermal-owner-events.jsonl) |
| One minute of mixed CPU, GPU, and NPU load | Board-demonstrated at NORMAL | All five channels stayed fresh across 481 records, with CPU-L peaking at 54.374 °C. CPU owner reported top points across application execution and boot rates at return. | [Latency record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Vulkan rendering with NPU speech inference | Board-demonstrated at NORMAL | Port 3-3 recorded 758 fresh rows in 94.654 s (peaks of CPU-B 46.9 °C, DDR 47.1 °C, NPU 49.2 °C, CPU-L 47.2 °C, and GPU 46.9 °C). All 21,600 frames and 10,800 inferences matched. | [Vulkan record](../evidence/gpu-vulkan-on-board.jsonl) `1797958268248691137-d95583cd` |
| CPU cooling between Vulkan draw pairs | Board-demonstrated at 44 °C test trip | On port 3-3 CPU-L reached 44.082 °C, CPU domains stepped to 1196, 1404, and 910 MHz, NPU finished one matching inference under throttling, and rendering resumed after top points returned. | [Cooling record](../evidence/gpu-vulkan-on-board.jsonl) `1797967938495681619-e7e0ee5b` |
| CPU cooling during Vulkan admission | Board-demonstrated at 44 °C test trip | On port 3-3 CPU-L entered at 44.144 °C and returned at 41.168 °C while NPU finished a matching inference and CPU domains restored 1794, 2002, and 1274 MHz. | [Admission record](../evidence/gpu-vulkan-on-board.jsonl) `1797969251142204379-9dc42682` |
| Bin-4 CPU thermal step and recovery | Board-demonstrated with lowered trip | Six workers crossed the 44 °C trip on port 3-3. CPU-L, CPU-B, and DSU reached 1196, 1404, and 910 MHz (both rails 800 mV) in 25.001 ms and restored top clocks in 24.999 ms after clear. | [Power-thermal records](../evidence/power-thermal.jsonl) `1796970039116411798-79176c1b` |
| CPU cooling with both accelerator queues open | Board-demonstrated at 44 °C test trip | On port 3-1 GPU refused new submissions and drained three accepted jobs while NPU continued through the CPU step. Both queues produced exact outputs after recovery. | [Protocol](../designs/concurrent-accel.md#passive-cooling-with-live-queues), `1797901869964017559-fc9069d8` |
| NPU rate changes between jobs | Board-demonstrated on 3-1 | Across local stops the synchronous NPU service restarted at 492 and 852 MHz (`DCDC2` 800 mV). All 40 outputs matched. | [NPU lifecycle](../designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops) |
| Cooling telemetry | Host-checked | `thermal/policy` in `sensors` reports channel freshness and elapsed step and floor request times. `clocks` reports applied rates. | [Observation guide](../designs/thermal-owner-events.md#observing-cooling-during-a-workload) |
| Thermal floor, critical stop, and 608 s soak | Host-checked and bare-board soak | Bin-4 floor is 1014, 1014, and 598 MHz. Production trips are 90 °C CPU/GPU passive, 85 °C DDR passive, and 110 °C critical. A 608 s bare-board soak on 3-1 peaked at 65.2 °C with no trip. | [Thermal](../thermal.md), [qualification](../designs/thermal-management-qualification.md) |
| CPU top points and rail normalization | Board-demonstrated | `DCDC5` reads 1000 mV at 1794/1274 MHz and `DCDC3` reads 1050 mV at 2002 MHz. Guarded runs normalize both selectors to 800 mV at boot clocks before launch and after return. | [Top points](../designs/cpu-top-opp.md), [records](../evidence/cpu-top-opp.jsonl) |
| Processor performance modes | Separate board runs per accelerator | Bin 4 boots High (GPU 1008 MHz at 960 mV, NPU 852 MHz at 800 mV). Live GPU switched to 600 MHz at 800 mV and back. NPU switched between 492 and 852 MHz across local stops. | [Performance modes](../performance-modes.md), [records](../evidence/performance-modes.jsonl) |

Runtime mode and thermal coordination details live in
[performance-modes.md](../performance-modes.md),
[thermal.md](../thermal.md), and [cpu-clock.md](../cpu-clock.md). Host checks
`checks/os-cpu-return-services.py` and `checks/os-stop-supervise.c` cover
sensor loss after halt and critical trips during halt, reboot and core parking.
When a trip interrupts halt, the supervisor waits for modeled DMA and CPU
clock retirement before it authorizes sensor shutdown.

On 3-1, arming data ready before conversion delivered interrupt 71.
With data ready then disabled, CPU-B crossed a fixed alarm threshold
from code 2257 to 2221 through 2230. Only the hot source was pending.
The owner restored the limits and rearmed a quiet line. Earlier checks
had started with the temperature already above the test threshold.

In a separate RAM diagnostic the software CPU limit matched the first
fresh CPU-B sample during activity (30.566 °C). The [retained records](../evidence/thermal-owner-events.jsonl)
showed thermal stop `0x6005` on core 0, no overrun or unparked core and
a requested USB recovery with WDT0 disarmed. The runner labels any
such pre-capture reset `watchdog-reset`. Hardware limits stayed unchanged.

## Open work

1. Verify shutdown with active GPU and NPU work. Physical sensor accuracy,
   release interrupts, sustained thermal equilibrium and production trips
   remain open.
2. Verify safe fault retirement and recovery under concurrent application load,
   and measure physical rail voltage and settling time.
3. Observe fitted PMIC identity and `BLDO5`, verify radio supply routing, and
   resolve the `DCDC8`/`DCDC9` selector disagreement above code 87
   ([pmic-reference-reconciliation.md](../designs/pmic-reference-reconciliation.md)).

## Management processor

E902 management firmware does not run in the native boot package. The
read-only remote-writer check requires documented E902 gate state and verifies
the predecessor start indicator before admission. Physical E902 stop and write
drain remain unqualified. Because vendor E902 firmware touches `APBS0`,
`S_TWI0`, `PL0`/`PL1`, RTC breadcrumb words, and SRAM used by current OS
owners, the first management milestone is an owned interrupt-driven mailbox
loopback with remote-core writable memory excluded. System suspend and resume
wait for shared-resource handoff and a design panel. The former OR100 bit in
the remote-writer mask stays reserved because the A733 has no OR100. See
[thermal-management-qualification.md](../designs/thermal-management-qualification.md)
and [remote-writers.md](../remote-writers.md).

## Evidence

Board results live in `docs/evidence/power-thermal.jsonl`. View the table with
`tools/evidence.py table power-thermal` and add records with
`tools/evidence.py add`.
