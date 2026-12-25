# PMIC register access and service spin timing

**Status.** Implemented and host-tested. Snapshot timing is qualified on port 3-3 under earlier barrier placements (`pmic-access-bb6-run1` through `run4` in [pmic-access.jsonl](../evidence/pmic-access.jsonl)). The current barrier placement (`DSB SY` after every `S_TWI0` `DATA` and `CNTR` store) has host evidence and awaits a bundle-6 and rank-9 rerun. A dedicated board run timing a `DCDC3` selector write through this provider remains open.

The PMIC provider (`drivers/power/a733_pmic.c`) accesses the AXP8191 over `S_TWI0` and supports read snapshots, `DCDC3`/`DCDC4`/`DCDC5` selector writes, and `BLDO5` 1.8 V power-on and power-off ([pmic-runtime.md](../pmic-runtime.md), [radio-vendor-power-sequence.md](radio-vendor-power-sequence.md)). In OS and power-service images, the power service task (`drivers/power/a733_power_domains.c`) spins on the counter between bus polls so a 400 kHz snapshot (252 bit times, 630 µs wire time) finishes in 779 to 796 µs on the board (124% to 126% of wire time), down from 917 µs (146%) on the prior provider. View records with `tools/evidence.py table pmic-access`.

## Six design mechanisms

1. **One counter read per completed bus phase.** `rd()` and `wr()` perform no time reads. `transfer()` reads lock-free `a733_counter_clock_now()` (multiply-high conversion, [performance-architecture.md](../performance-architecture.md) section 2 item 5) once after each completed phase, checks monotonic progress, and records `phase_at` after any write that launches a bus event (`START`, repeated `START`, address, index, data, receive, or `STOP`). A poll that finds a flag still clear returns without reading time again because the previous timestamp is at most two accesses old.
2. **Task and mutex check once per poll.** The native adapter checks `holding`, one acquire load of the I2C lock's retained bit, and the address allowlist on each register access. `a733_task_context_owner_el1()` runs once at `a733_pmic_poll()` entry and inside `enter()` (which also checks the kernel mutex holder), matching section 1.1 of the performance architecture.
3. **Full `STOP` idle qualification.** After a `STOP` write (`0x58`), the provider polls `CNTR` (`+0x0c`) until `M_STP` (bit 4) clears, requires `CNTR == 0x40` (`BUS_EN` alone, because `M_STA` cleared after `START`, `0x58` cleared `INT_FLAG`, and only an error sets `INT_FLAG` after `STOP`, A733 User Manual V1.00 sections 18.11.10.4 and 18.11.10.5), and polls status (`+0x10`) until `0xf8`. U-Boot's `twi_stop()` (`b791be84`, `drivers/i2c/sunxi_i2c.c` lines 469 to 483) polls `0xf8` alone.
4. **Line-control checks at request boundaries.** The provider checks idle line state (`+0x20`) at admission and after the final `STOP`, retaining on mismatch. Another master holding a line after an intermediate `STOP` blocks the next `START`, which the 35 ms phase-stall bound catches.
5. **Phase-start spin calculation.** `a733_pmic_work()` computes `spin_until = max(phase_at + phase_duration, now + bit_time / 4)` in whole microseconds rounded up. The first term overlaps provider CPU overhead with wire time (2 bit times for `START`/repeated `START`/`STOP`, 9 for a byte). The second term spaces re-spins by at least a quarter bit time when `phase_at` truncation causes an early poll. `PMIC_POLLS_PER_STEP` caps polls at 256 per step, and `A733_POWER_PMIC_SPIN_US` caps spinning at 1 ms before yielding for one tick.
6. **Barrier placement.** `drivers/power/a733_pmic_native.c` uses plain `S_TWI0` reads (`a733_mmio_read32`) and completes every `DATA` and `CNTR` store with `DSB SY` (`a733_mmio_write32_dsb_sy_after`) so `DATA` reaches the controller before the dependent `CNTR` trigger, and `CNTR` completes before `phase_at` and status polling. Admission and startup reads of `R_CCU`, `CCU`, `GIC`, and `R_PIO` keep `DSB SY` on both sides. `checks/pmic-tree.py` enforces this placement. No host model simulates independently posted MMIO stores to exercise `DATA`-before-`CNTR` ordering.

## Safety properties

- **Ownership and revocation.** The provider object try-lock, poll entry task check, and I2C mutex protect `S_TWI0`. Every poll entry and each further phase execute one acquire load of the [power-authority](../power.md) state word, and every register access checks the lock's retained bit.
- **Admission deadline against 35 ms bus-stall bound.** Request admission runs at most 8 reads (startup runs about 24) before checking the caller's `deadline`. An expired request fails before touching the bus. Once admitted, `transfer()` runs to completion regardless of the client's deadline so a late client cannot fault the provider for other clients. Every waiting bus phase is bounded by `A733_PMIC_PHASE_STALL_US` (35 ms, SMBus `tTIMEOUT,MAX`) from `phase_at`.
- **Hardware fault containment.** On any transfer fault or 35 ms stall, the provider task latches `A733_POWER_PROVIDER_FAULT`, gives back the `S_TWI0` mutex so other tasks do not deadlock, and clears `S_TWI0` gate (bit 0) then reset (bit 16) in `R_CCU+0x19c` under the platform register lock (`A733_PMIC_CONTAIN_US = 2000 us`), leaving PMIC outputs at their last latched value ([pmic-runtime.md](../pmic-runtime.md)).
- **Why spinning is used.** `S_TWI0` GIC SPI 203 is unqualified, and a 400 kHz byte takes 22.5 µs, well below one 1 ms scheduler tick. Clients on other cores observe `BUSY` only during a short poll.

## Qualified figures

Wire-time percentages use 630 µs for a 6-byte snapshot (252 bit times at 400 kHz) and 812.5 µs for an 8-byte selector write (325 bit times). Because the software model rounds each byte to 23 µs, its snapshot wire time is 642 µs.

| Figure | Measured value | Record in `pmic-access.jsonl` |
| --- | --- | --- |
| Snapshot step on port 3-3 (median, first step) | 779 to 796 µs (124% to 126%), 807 to 824 µs first step | `pmic-access-bb6-run1` to `run4` |
| Prior provider on port 3-3 (median, first step) | 917 µs (146%), 941 µs first step | `pmic-access-bb6-base-provider` |
| Host model counts (snapshot, selector write) | 200 accesses and 137 time reads, 255 accesses and 174 time reads | `pmic-access-host-budgets` |
| Modeled snapshot step (200 ns/access, board costs) | 685 µs (109% of 642 µs), 739 µs at board costs | `pmic-access-host-budgets`, `pmic-access-model-at-measured-costs` |
| Provisional acceptance bound (bundle 6 conditions) | Median at most 1,268 permille of measured wire time (799 µs nominal), first step plus 40 µs (839 µs) | `pmic-access-bound-selection` |
| Board access costs (`S_TWI0` read with `DSB SY` pair, plain write, time read, flag-clear poll) | 418.5 ns (plain read about 378 ns), 198 ns (fenced write about 325 ns), 144.4 ns, 1,176 ns | `pmic-access-bb6-run2`, `pmic-access-bb6-run4-plain-data` |
| Rank 9 native USB image (prior barrier placement) | Passed with four supply snapshots | `pmic-access-requalification` |

The 1,268-permille bound is an empirical limit chosen from bundle 6 at CPU-L 494 MHz with trace instrumentation, so changing clock speed, bus rate, or instrumentation requires reassessment. Reaching 110% of wire time (693 µs) is impossible with serial per-phase polling because rounded wire spins already consume 642 µs and even zero software cost gives 712 µs (113%) with `DSB SY` pairs or 694 µs with plain `DATA` stores. Only the `TWI_DRV` packet engine can reduce serial register accesses enough to reach 110%.

## Host checks and bundle instrumentation

- `checks/power-domains-service.c` models independent read, write, poll, and time costs (`--board-costs` asserts modeled board-cost steps).
- `checks/a733-pmic.c` exercises phase flags, late or missing `0xf8` after `STOP`, non-`0x40` `CNTR`, line-control checks, and stall/deadline bounds.
- `checks/pmic-tree.py` enforces adapter call boundaries (`a733_pmic_native_bind()`, `a733_pmic_now()`, `a733_pmic_outside()` for consumers) and barrier placement.
- Bundle 6 (`apps/board-bundles-power/bundle6.c`, `power.c`, `trace.c`) runs 32 snapshots of `DCDC2` and `DCDC4` with access windows and enforces the 1,268-permille limit (`pmic-access-bundle6-method`). `checks/board-bundles-apps.py --complete-window` adds diagnostic timing (+12 µs per step). `apps/usb-returning/build.py --base-monitor` builds the rank 9 image.

## Limitations and open work

1. **Board timing of a `DCDC3` selector write.** Target is at most two steps with one tick wait under approved board-bundle entry conditions ([board-bundles-next.md](board-bundles-next.md)).
2. **Requalify current `DATA`/`CNTR` barrier placement.** Rerun bundle 6 and rank 9 native USB on the current `a733_mmio_write32_dsb_sy_after` placement.
3. **Unmeasured outside-poll overhead.** Roughly 38 µs per board step occurs outside completing polls (admission locks, first `START`, final line-control read, publication).
4. **Undesigned future optimizations.** `Device-nGnRE` mapping for `S_TWI0` ([shared-helpers.md](../shared-helpers.md)), the `TWI_DRV` packet engine at `+0x200` (required for 110% wire time), status-only completion polling (up to 16 µs saved per snapshot, undocumented while on the wire), and raw-counter spin resolution remain undesigned and unqualified.
5. **Bundle 7 freeze.** `apps/board-bundles-power/bundle7.c` runs on its frozen provider or is refrozen after a passing bundle 6 rerun.
