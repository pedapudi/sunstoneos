# Returning DCDC4 observation

Define `BB_SNAPSHOT_DCDC4` when compiling `npu-supply.c` to read the Power Management Integrated Circuit (PMIC) DCDC4 rail through the returning provider documented in [Returning DCDC2 observation](NPU-SUPPLY.md). The macro changes only the rail identifier, task name (`dcdc4-read`), and log labels. The default build observes DCDC2.

The DCDC4 build follows the same lifecycle, timing bounds, and failure rules as the DCDC2 probe (5,160 µs settle wait, 1.5 s session deadline, 2 s returning monitor bound, shared rail token, single snapshot, reap, and `bb_power_park()`). The rail token is a software ledger entry and accesses no GPU hardware, Power Policy Unit (PPU), voltage write, clock write, or DCDC2 register.

Reuse the DCDC2 probe's physical gate, route, pin, interrupt, and exclusive-ownership prerequisites only when the coordinator confirms continuity within the same powered lifetime. Bind the current returning DDR, cache, survey, and recovery records separately for the target board.

## Host classification

After a validated normal return with status 0, require the line `COMPLETE DCDC4 snapshot: reaped and provider parked` and archive the raw and decoded snapshot lines. A GPU-compatible 800 mV programmed configuration satisfies these predicates.

- `page_before == 0`, `chip == 3`, `revision == 0`, and `page_after == 0`.
- Enable register `0x10` bit 3 is set, and selector register `0x15` satisfies `(selector & 0x7f) == 0x1e`.
- Decoded fields report `enabled == 1`, `decoded == 1`, and `programmed_uv == 800000`.

Unmasked bits in the enable and selector bytes may vary across boards. Unexpected register values still return normally for host classification and authorize no voltage write. This observation establishes only the programmed PMIC configuration. Physical rail voltage, analogue settling, GPU power transitions, and GPU identity remain unmeasured.
