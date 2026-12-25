# Design for one supply-rail owner and one power-domain owner

Status is implemented and host-tested for the power-authority state word, rail
ledger, lock-free time reads, PMIC provider, and seven-domain PCK600 owner.
Board qualification covers PMIC snapshots, CPU/GPU/NPU operating-point changes,
and selected domain adoption. Full transition timing and bus-master exclusion
remain open. Section numbers cite
[docs/performance-architecture.md](../performance-architecture.md). Host
measurements live in [docs/evidence/power-authority.jsonl](../evidence/power-authority.jsonl)
(`tools/evidence.py table power-authority`).

## Single-owner decomposition

SunstoneOS assigns every AXP8191 and PCK600 resource to one software owner.

- **Power-authority state word** ([power.md](../power.md#one-state-word-carries-power-readiness-and-revocation)).
  One 64-byte atomic word embedded in the rail ledger carries PMIC readiness,
  once-per-boot supply verification bits, global transport/clock/ledger fault
  bits, and fault bits for PCK600 domains 0, 1, 2, 3, 4, 5, and 10.
- **Rail ledger** ([rail-leases.md](../rail-leases.md)). Tracks shared and
  exclusive leases over 15 active rails (plus `DC1SW1`/`DC1SW2` aliases of
  `DCDC1`) in constant-time indexed 64-byte slots, manages 10 PMIC borrow slots
  and power-domain row pins, and isolates single-holder faults via
  `a733_rail_retain`.
- **PMIC provider** ([pmic-runtime.md](../pmic-runtime.md)). Owns `S_TWI0`
  (`0x07083000`, `PL0`/`PL1`, GIC INTID 235 / SPI 203). Exclusive rail tokens
  authorize selector writes only on `DCDC3`, `DCDC4`, and `DCDC5` plus power-on
  and power-off on `BLDO5`.
- **Power-domain owner** ([power-domains.md](../power-domains.md),
  [designs/power-domains.md](power-domains.md)). Owns PCK600 domains 0, 1, 2,
  3, 4, 5, and 10 and runs the OS `board-pmic` service task.

## Key performance and safety invariants

- **Lock-free time reads.** [counter_clock.c](../../platform/a733/counter_clock.c)
  reads `CNTPCT_EL0` with `ISB`, a dependent load, and multiply-high scaling
  without any lock (section 1.7). The native PMIC adapter calls
  `a733_counter_clock_now` directly, and the provider's monotonic check faults
  on backward time.
- **Single mutex-holder check per bus entry.** `a733_pmic_native.c` checks the
  provider task and FreeRTOS mutex holder once in `enter()` and tracks
  `holding` until `leave()`. Per-access functions check `holding` and the
  atomic lock word without entering a kernel critical section.
- **Per-phase revocation and fault containment.** Before each bus phase, the
  provider makes one acquire load of `A733_POWER_PMIC_TRANSFER` (6 instructions,
  section 1.1). On provider fault, `contain()` releases the I²C mutex through
  `a733_platform_lock_retain` and clears `S_TWI0` gate (bit 0) and reset
  (bit 16) in `R_CCU+0x19c` so other buses (`S_TWI1`, `TWI11`) stay usable.
- **Barrier placement.** `a733_pmic_native.c` performs plain `S_TWI0` reads,
  `DSB SY` after every `DATA` and `CNTR` write, and `DSB SY` on both sides of
  non-TWI reads ([pmic-access.md](pmic-access.md)).
- **Static tree invariants.** `checks/pmic-tree.py` rejects PSCI `CPU_OFF` or
  suspend identifiers, selector writes outside the approved rails and writers,
  INTID 235 references outside `drivers/power/`, per-access task or mutex
  checks, and direct `pmic_bus_ops` access outside the provider and bundle
  forwarders.

## Qualified host figures

`checks/rail-leases-cost.py --limits` verifies constant-time costs across small
and full holder tables (record `power-authority-host-measurements`).

| Metric | Measured | Budget |
| --- | --- | --- |
| Rail status (one-rail token) | 41 instructions, 2 lines | At most 60 instructions, 3 lines |
| Clock token status | 49–52 instructions, 2 lines | At most 54 instructions (`CLOCK_STATUS_BUDGET`) |
| Rail acquire, poll, and release | 376–380 instructions | At most 450 instructions |
| Authority check per PMIC transaction | 6 instructions, 1 acquire load | At most 6 instructions |
| Ledger storage | 704 B + 64 B per holder | At most 1,632 B base struct |
| Counter-clock lock acquisitions per snapshot | 0 (down from 590) | At most 2 |

## Limitations and open work

1. **Admission setup reads.** Admission rereads the `S_TWI0` clock route and
   divisor (25 reads per snapshot against a 21-read target) to preserve drift
   detection required by `checks/a733-clock-reference-pmic.c`.
2. **Requester wake notifications.** PMIC submitters poll `a733_pmic_result`
   once per tick without blocking on a dedicated task notification index.
3. **TWI packet engine.** Byte-phase polling stays until measured CPU voltage
   changes exceed 10 per second or the `TWI_DRV` packet engine (DMA request 47,
   INTID 235) is designed and board-qualified.
4. **Remaining board evidence.** Record `power-authority-board-evidence-required`
   lists measured `S_TWI0` SCL rate, `DCDC2`–`DCDC5` stability across PSCI
   `CPU_ON` with bus capture, PCK600 transition times, USB0 and audio latency
   during PMIC traffic, PMU cycle counts for lease status on A55 and A76 cores,
   and schematic confirmation of the `DE_SYS` supply.
