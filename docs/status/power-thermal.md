# Power, clocks and thermal management

**Status: implemented.**

Shared clock and reset leases, the rail ledger, PMIC provider, power-domain owner and processor thermal policy have focused software evidence. Processor lifecycle and thermal protection need physical qualification.

**Board-qualified scope:** Returning PMIC reads establish programmed selectors,
including enabled DCDC1 at 3.3 V, DCDC2 at 800 mV and CLDO3 at 1.8 V.
The domain owner verifies supplies and adopts domain 1 already ON. Finite
thermal acquisition and normal return pass on both boards. Development runs
normalize CPU rails to 800 mV at verified boot clocks before guarded launch and
after validated normal return. Selector readback does not measure analog voltage.

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| PMIC provider and rail ledger | qualified on the board (selector reads) | DCDC1 3.3 V, DCDC2 800 mV, CLDO3 1.8 V | [PMIC](../pmic-runtime.md) |
| Power-domain owner | qualified on the board | Domain 1 adopted ON | [power domains](../power-domains.md) |
| Finite thermal acquisition and normal return | qualified on the board | Both boards | [thermal](../thermal.md) |
| Bin-4 thermal step and recovery | qualified on the board at a 44 °C CPU passive trip | Six compute workers heat the CPU. Clocks reach 1196/1404/910 MHz at 800 mV on both rails, 25.001 ms after the passive reading. Cooling restores the three top clocks 24.999 ms after the trip clears. | `1796970039116411798-79176c1b`, [thermal clock order](../cpu-clock.md#the-thermal-policy-selects-operating-points) |
| Thermal floor and critical shutdown | host-tested | CPU floor 1014 MHz, DSU floor 598 MHz. Sessions use the vendor trips (CPU passive 90 °C, critical 110 °C); a 608 s six-core soak at the top points peaked at 65.2 °C with no trip. | [Thermal qualification](../designs/thermal-management-qualification.md), [capture](../designs/cpu-return-thermal.md) |
| CPU rails at the top points | qualified on the board | DCDC3 1050 mV, DCDC5 1000 mV, lowered to 800 mV by the rail helper | [top points](../designs/cpu-top-opp.md); [records](../evidence/cpu-top-opp.jsonl) |
| Performance modes | host-tested | 3 CPU requests and 2 PMIC writes per switch | [design](../designs/performance-modes.md); [records](../evidence/performance-modes.jsonl) |
| Management processor (E902), suspend and resume | open | Blocked by firmware and shared-resource ownership | [qualification plan](../designs/thermal-management-qualification.md) |

## Open work

1. Measure thermal accuracy, IRQ delivery, the production passive and critical trips, floor transitions, and concurrent CPU, GPU and NPU heat.
2. Observe the fitted PMIC identity, BLDO5, radio supply routing, and analog voltage and settling.
3. Resolve DCDC8 and DCDC9 selectors 88-127, which stay raw because the pinned Linux and U-Boot sources disagree.

## Management processor

**Board-qualified scope:** None.

E902 management-core control, mailbox services and sleep and wake are blocked by firmware and shared-resource ownership. Read-only remote-writer accounting is implemented; omitting SCP firmware does not prove shutdown or bus drain. The OR100 mask bit is reserved because that processor is absent on A733. See [PMIC](../pmic-runtime.md), [power domains](../power-domains.md), [thermal](../thermal.md), [performance modes](../performance-modes.md) and [remote writers](../remote-writers.md).

## Evidence

Board results are records in `docs/evidence/power-thermal.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-power-thermal-20261101.md).

<!-- evidence-table:begin -->
2 records in `docs/evidence/power-thermal.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1796969886282485097-c145b121` | 2026-12-11 | 3-3 | `b034a289fe5b` | failure-return | failed | run_total 24.21 s, cpul_passive_sample 45.694 °C, heat_to_intermediate 900001 µs, cooldown_to_top 199999 µs |
| `1796970039116411798-79176c1b` | 2026-12-11 | 3-3 | `95a62db327a2` | returned | passed | run_total 20.503 s, cpul_start 37.51 °C, cpul_passive_sample 45.074 °C, cpul_cleared 41.23 °C, pass_to_intermediate 25001 µs, heat_to_intermediate 800001 µs, cleared_to_top 24999 µs, cooldown_to_top 199999 µs, middle_cpu_l 1196 MHz, middle_cpu_b 1404 MHz, middle_dsu 910 MHz, middle_dcdc5 800 mV, middle_dcdc3 800 mV, checked_matrices 586342, max_pll_park 300 µs |
<!-- evidence-table:end -->
