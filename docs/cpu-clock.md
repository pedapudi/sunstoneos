# CPU cluster clocks and voltages use fixed operating points

The CPU clock driver (`include/a733_cpu_clock.h`, `drivers/clock/a733_cpu_clock.c`) moves each CPU clock domain only to rows of the chip's vendor operating-point table, coordinates voltages with the power management integrated circuit (PMIC) provider, and follows the board thermal policy. Every integrated OS image links the driver and runs it from the core 0 thermal task (`apps/os/cpu.c`).

**Status.** Implemented, host-modeled, and exercised on the boards. On port 3-3, standalone returning steps reached the bin-4 top points (`docs/evidence/cpu-top-opp.jsonl`). Integrated OS runs on the boards have reached those top points, exercised bin-4 thermal stepping and recovery (`docs/evidence/power-thermal.jsonl`), and completed a 608 s bare-board soak (`1797210438139215892-8153d0fa`). Physical Performance Monitoring Unit (PMU) cycle timing and unapproved operating points remain open.

The A733 exposes three CPU clock domains supplied by two AXP8191 PMIC outputs.

- **CPU-L** holds the six Cortex-A55 cores (cpu0 through cpu5) and uses PMIC output `DCDC5`.
- **CPU-B** holds the two Cortex-A76 cores (cpu6 and cpu7) and uses PMIC output `DCDC3`.
- **DSU** (DynamIQ Shared Unit) holds the L3 cache and snoop logic. It shares `DCDC5` with CPU-L, so every `DCDC5` voltage must cover both CPU-L and the DSU.

The boot0 firmware leaves CPU-L at 494 MHz (the 26 MHz oscillator times multiplier `N = 38`, divided by 2) and CPU-B at 1014 MHz. Depending on the chip's speed bin, the vendor table permits CPU-L up to 1794 MHz and CPU-B up to 2002 MHz. Rate ratios give an upper bound on CPU speedup because workloads limited by DRAM or the DSU scale by less.

The driver uses the shared [clock registry](clock-leases.md), [rail ledger](power.md), [PMIC provider](pmic-runtime.md), and [thermal policy](thermal.md).

## Registers and rate decoding

Each domain has a phase-locked loop (PLL) control word and a source-selector (mux) and post-divider (`P`) word in the CPU PLL block starting at `0x08870000`.

| Domain | PLL control word | Mux and `P` word | Driver writes |
| --- | --- | --- | --- |
| CPU-L | `0x08871000` | `0x0887101c` | Yes |
| CPU-B | `0x08872000` | `0x0887201c` | Yes |
| DSU | `0x08873000` | `0x0887301c` | Yes |

In the PLL word, bits 31 through 27 are enable, low-dropout regulator (LDO) enable, lock enable, lock status, and output enable. Bit 26 requests a parameter update, and bits 15:8 hold the integer multiplier `N`. In the mux word, bits 26:24 select the clock source and bits 17:16 hold the post-divider exponent `P`. Sources 0 through 2 select the 26 MHz digitally controlled crystal oscillator (DCXO), and source 3 selects the domain's own PLL. On source 3, the configured rate is `DCXO * N / 2^P`, matching the pinned Linux `ccu_nkmp.c` (`1 << p` and `ilog2`). Sources 4 and 5 (`PERI0 2X` and `PLL_CPU_BACK`) are undecoded.

`a733_cpu_clock_report` reads the oscillator, the speed-bin word, and all three domains without writing any register. It reports configured rates. Independent rate measurement uses the PMU cycle counter described below.

## Operating points come from the 26 MHz table columns

The driver embeds the `opp-microvolt-26m-vf*` rows from the pinned `sun60iw2p1-cpu-vf.dtsi` (version V0.9) for CPU-L, CPU-B, and the DSU. The board uses a 26 MHz oscillator, so the 24 MHz table columns do not apply. A zero microvolt entry marks an operating performance point (OPP) unsupported on that speed bin.

The chip's speed bin comes from the Security ID (SID) eFuse word at `0x0300624c`, matching the vendor `sunxi_get_soc_dvfs` helper. The code is bits 23:16 when nonzero and bits 15:8 otherwise.

| Fuse code | Table column | Driver behavior |
| --- | --- | --- |
| `0x00` | `vf0000` | Uses the all-column conservative envelope |
| `0x01` through `0x06` | `vf0100` through `vf0600` | Uses that column |
| `0x14`, `0x15` | `vf0401`, `vf0501` | Uses that column |
| `0x11`, `0x12` | `vf0101`, `vf0201` | Refused because the table has no such column |
| Any other value | None | Refused |

Because an unprogrammed fuse also reads `0x00`, code 0 uses an envelope that admits a row only when every column supports it, at the highest voltage across columns. On CPU-L, that envelope admits 416, 1014, 1196, and 1404 MHz at 800, 800, 850, and 950 mV.

Every domain defaults to the highest point in its column, and lower points serve as optional modes. [The top operating-point design](designs/cpu-top-opp.md) lists every bin's top points and vendor references. For any admitted point, the driver programs `P = 0` and `N = rate / 26 MHz` at or above 676 MHz, and `P = 1` below 676 MHz, within the vendor `N` bounds of 26 to 84 for CPU-L and 26 to 86 for CPU-B.

## The speed bin bounds the operating points

`a733_cpu_clock_request` admits a target only when it appears in the chip's speed-bin table (`a733_cpu_clock_opps`, bounded above by `a733_cpu_clock_top`). The DSU also follows the vendor `dsufreq` rules below. `struct a733_cpu_clock_config` in [a733_cpu_clock.h](../include/a733_cpu_clock.h) carries only the owner token for clock and rail leases because the hardware table itself bounds admitted rates.

At startup, `apps/os/cpu.c` configures the driver once and delegates to the performance-mode service when the bin defines performance modes ([performance-modes.md](performance-modes.md)). When a chip's fuse code has no table column, the driver inspects and reports rates without changing clocks or voltages. As a second check, `a733_cpu_clock_write_allowed` rejects any PLL write whose `N` field exceeds the domain's top row, and the PMIC provider validates every voltage selector byte before bus transmission.

## The thermal policy selects operating points

`a733_cpu_clock_init` binds the driver to an already initialized [thermal policy](thermal.md). The driver reads the policy's published thermal level and sensor-seen bitmask. Any clock request requires a valid reading from the domain's own sensor (`CPUL` for CPU-L and the DSU, `CPUB` for CPU-B). Because the policy starts at `NORMAL` before the first sample arrives, this rule holds unmeasured clusters at their boot rates.

With a valid reading, `NORMAL` admits the bin's full table. `THROTTLE` admits only cluster points at or below 1014 MHz and DSU points at or below 780 MHz, each rated at 800 mV in every bin. `CRITICAL` refuses every raise or normal transition and latches permanently in the driver.

On bin 4, once each domain has an applied point, the driver coordinates stepped cooling across all three domains. At the first passive trip, it caps CPU-L, CPU-B, and the DSU at 1196, 1404, and 910 MHz. At the deeper cooling stage, it caps both clusters at 1014 MHz and lowers the DSU to 598 MHz (the fastest supported row at or below the vendor three-quarters ratio of 754 MHz). Every stepped cooling point runs at 800 mV on bin 4, and any domain already below its cap remains there.

Coordination preserves three hardware invariants during every step.

- **DSU ratio and floor.** The driver lowers the DSU before lowering any cluster that would leave the DSU above three quarters of the faster cluster. While CPU-B runs at or above 1488 MHz, the DSU remains at or above 910 MHz.
- **Shared `DCDC5` voltage.** Every CPU-L voltage calculation covers both CPU-L and the current DSU point.
- **Voltage and frequency order.** Lowering changes frequency first and voltage second. Raising confirms the higher PMIC selector and completes the ramp wait before changing frequency. If a fresh hot reading arrives during a raise before the mux switches, the driver cancels the clock raise and settles the rail for the unchanged rate.

The driver saves each domain's pre-throttle rate and restores it when cooling clears, raising the DSU to at least 910 MHz before restoring CPU-B above 1488 MHz (stepping CPU-B through 1404 MHz first if CPU-L is low).

For inherited rates read at startup, the driver admits thermal lowering only when the inherited point is an exact supported row for the chip's bin, with valid oscillator, locked PLL, clear modulation enables, and sufficient observed rail voltage. Unsupported boot rates such as 494 MHz remain readable without becoming eligible for automatic transitions. Inherited thermal transitions never write a PMIC selector, and a refused throttle lowering is attempted at most once per thermal episode.

## A stop closes every raised domain to 800 mV

When the OS stops, or when the thermal service faults and sets `no_temperature` in the clock registry, the owner calls `a733_cpu_clock_close`. Without live temperature readings, nothing could step down hot clusters, and returning images hand control back to boot ROM code that leaves CPU-B and PMIC rails as the previous image left them.

Calling `a733_cpu_clock_close` latches closing mode, refuses new requests, stops automatic thermal work, and allows an in-flight lowering to finish while cancelling any in-flight raise. Once idle, each call reads live rates and performs one lowering step for any domain raised above boot state.

- CPU-B and CPU-L lower to 1014 MHz (800 mV in every bin).
- A DSU above boot0's 780 MHz lowers to `a733_cpu_clock_dsu_top(bin, 1014, 1014)` (598 MHz on bin 4) so the cluster lowerings stay within the vendor three-quarters cap. A DSU already at or below 780 MHz stays unchanged.

To satisfy the vendor `dsufreq` constraints at every intermediate step (`sunxi-dsufreq.c` lines 284 to 291 and 316 to 323), the close lowers CPU-B first when the current DSU fits under the resulting cap, otherwise lowers the DSU first (stepping CPU-B through 1404 MHz first if CPU-B is at or above 1488 MHz and the DSU must go below 910 MHz), and lowers CPU-L last. From bin-4 top points (1794, 2002, and 1274 MHz), closing takes three clock steps (CPU-B, DSU to 598 MHz, CPU-L) and two rail writes.

After lowering clocks, the close settles each rail whose confirmed voltage exceeds the voltage its final rate needs, returning both rails to 800 mV even when a prior image or expired raise left a rail elevated. A rail already at 800 mV gets no write. Closing is permitted at every thermal level, including `CRITICAL`, because lowering only reduces heat. Every close step must succeed. Any expired or refused step faults the clock owner so the OS does not return with a rail in an unknown state.

## A transition orders voltage and frequency

One owner task advances the state machine through `a733_cpu_clock_poll` or `a733_cpu_clock_burst`. Each poll does one bounded step and spins for at most 20 µs. `a733_cpu_clock_burst` loops while a cluster is parked on the oscillator, up to a time budget and poll cap, so a fast lock finishes inside one owner pass and the cluster does not stay on 26 MHz across ticks.

1. **Acquire leases.** Acquire the domain's clock scope exclusively. CPU-L also acquires the DSU scope shared, and the DSU acquires both cluster scopes shared. Then acquire the cluster's rail exclusively in the rail ledger.
2. **Validate hardware state.** Confirm a stable 26 MHz oscillator, a mapped speed bin, an enabled and locked PLL with `UPDATE` clear, the mux selecting the PLL, `N` within bounds, and all pattern and linear frequency modulation (LFM) enables clear. For CPU-L, confirm the DSU rate decodes to a supported row.
3. **Read rail and compute target voltage.** Submit a PMIC snapshot and verify the output is enabled with a decodable selector. Compute the target voltage from the target row, taking the maximum with the current DSU voltage when changing CPU-L.
4. **Raise voltage first.** When raising frequency and the target voltage exceeds the present voltage, write the new PMIC selector and wait `ceil(|delta_uV| / 250 uV/us)` rounded up to whole milliseconds, matching `axp2101-regulator.c` lines 383 to 409 (every raise up to 250 mV waits 1 ms). The DSU never writes a rail selector and refuses any point that `DCDC5` does not already cover.
5. **Recheck thermal policy and deadline.** Recheck the thermal level before the first clock write. If a fresh `THROTTLE` or `CRITICAL` now refuses the target, keep the old clock and confirmed higher voltage, release both leases, and make no rollback write. Verify at least 90 ms remain before the caller's deadline (10 ms update bound, 70 ms lock bound, and 10 ms poll margin). Otherwise end `EXPIRED` before touching the PLL or mux.
6. **Park, reprogram, and qualify lock.** Park the mux on the 26 MHz DCXO and wait at least 20 µs. Write `N` and wait at least 20 µs (matching boot0 offsets `0x2114` to `0x21b4`). Set `UPDATE` (bit 26) and poll up to 10 ms for it to clear, then read back `N` (the A733 User Manual V1.00, section 5.1.4.2, pages 244 to 246, SHA-256 `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`, allows the old `N` to remain visible until `UPDATE` clears). Poll `LOCK` up to 70 ms until three consecutive set reads occur at least 3 µs apart, then wait 20 µs. Write `P`, reselect the PLL in the mux, wait 20 µs, and verify that the final words decode to the target rate.
7. **Lower voltage last and release.** When lowering frequency, write the lower PMIC selector after the clock completes and wait the same ramp delay. Release both leases.

**Two-sided timing for waits and lock reads.** Because the monotonic counter returns whole microseconds, a 20 µs wait spins until the sample exceeds the start sample by 21 µs, and the 3 µs gap between counted `LOCK` reads requires the poll-entry timestamp to exceed the previous counted post-read timestamp by 4 µs. Checking both before and after each MMIO read prevents preemption from making two closely spaced reads appear 3 µs apart. Any clear `LOCK` sample resets the count to zero.

**Why modulation enables are refused.** The pinned Linux driver enables triangular pattern and LFM bits at probe (`PAT0` bits 29 and 30 at `PLL + 0x4`, `PAT1` bit 31 at `PLL + 0x8`, and `LFM` bit 31 at `PLL + 0x18`) and updates `N` live. With LFM active, `N` alone does not define the instantaneous frequency and `LOCK` can assert before the ramp ends, risking a voltage drop while the cluster still runs fast. This driver refuses any domain with those bits set and uses boot0's DCXO-park sequence instead. On port 3-3, bundle 14 read all modulation bits clear after boot0.

**Read-only inspection.** `a733_cpu_clock_inspect` reads the leases, clock report, modulation words, and one PMIC snapshot without writing any clock or PMIC register. It records supported inherited rates for thermal control.

## The integrated OS image owns the driver in its thermal task

The core 0 thermal task is the sole caller of the driver (`apps/os/cpu.c`). Before the scheduler starts, `os_cpu_admit` calls `a733_cpu_clock_report` once and refuses startup only on a failed register read. In each thermal-task pass, the thermal sensor step runs first and the CPU clock burst (`200 us` budget) runs second.

1. The owner inspects CPU-L and CPU-B with the PMIC owner's supervision window (`os_task_rows[BOARD_SERVICE_PMIC].window_us`, 1 s) as the deadline.
2. In a bin with performance modes, `apps/os/perf.c` performs the boot raise to the high mode and serves runtime mode changes. In any other mapped bin, `apps/os/cpu.c` requests CPU-B, CPU-L, and the DSU in order once each domain's sensor has a valid reading, with a 120 ms deadline per request. Automatic thermal transitions use a 500 ms deadline.
3. The register write adapter `clock_write` executes `a733_mmio_dsb_sy()` after every clock register write (both PLL and mux writes) so writes reach the peripheral before settling waits begin.
4. `os_cpu_clock_line` formats the atomic 64-bit publication record (`CLOCK` line) with applied CPU-L and CPU-B rates, rail voltages, transition count, DSU rate, speed-bin word, modulation bits, and longest parked interval.
5. After a returning run, `apps/os/cpu-return-host.py` decodes the published clock state (`cpu_clock`) and final confirmed `DCDC5` and `DCDC3` readbacks (`os_cpu_return_rail_uv`).

## Failure handling keeps ownership after any write

Refusals in steps 1 through 3 (including a disabled rail or an undecodable selector) release both leases and return `REFUSED`. A deadline reached before the PLL or mux is written returns `EXPIRED` with both leases released, leaving at most a confirmed higher voltage on the rail.

Any failed register read, PMIC provider fault, stuck `UPDATE`, `LOCK` timeout, readback mismatch, or rejected PMIC write returns `RETAINED`. Inside `fault_at`, the driver marks itself failed, notifies `a733_cpu_clock_retained_note` with diagnostic state, and calls `a733_rail_retain` and `a733_clock_retain` to give back only its own lease tokens while keeping shared managers usable for other devices. In `apps/os/cpu.c`, `clock_quiesce` registers with `OS_QUIESCE_DEVICE_ONLY`, so a CPU clock fault leaves clocks at their last good setting (or parked on the 26 MHz oscillator after a PLL fault), records the fault, and lets the rest of the OS continue running.

## Cycle timing names the clock that ran the work

Configured rates do not prove what frequency a workload executed at. At EL1, `a733_cpu_cycles_enable` configures the calling core's PMU cycle counter (`PMCR_EL0.E = 1`, `LC = 1`, `D = 0`, `PMCCFILTR_EL0 = 0` so EL0, EL1, and EL3 all count) without resetting any counter. `a733_cpu_cycles_sample` masks IRQs, reads `PMCCNTR_EL0`, `CNTPCT_EL0`, `MIDR_EL1`, and `MPIDR_EL1`, and restores IRQ masking.

`a733_cpu_clock_timing` computes the measured frequency `cycles * counter_rate / ticks` from two samples taken on the same core (checking Cortex-A55 on cores 0 through 5 and Cortex-A76 on cores 6 and 7) over an interval up to `2^64 / counter_rate` ticks (about 8.9 hours at 24 MHz). Because `PMCCNTR_EL0` stops during Wait For Interrupt (`WFI`), the measured rate equals the clock only while the core stays busy and is a lower bound otherwise. Whether boot firmware permits EL1 PMU access without trapping on `MDCR_EL3.TPM` or `MDCR_EL2.TPM` has not been tested on a board.

## Validation and board evidence

- **Host table and model check.** `checks/cpu-clock-check.py OUTPUT` cross-checks all tables, fuse maps, PLL fields, wait bounds, PMIC profiles, and thermal channel mappings against the pinned vendor sources, builds `checks/cpu-clock-model.c` with AddressSanitizer and UndefinedBehaviorSanitizer, and runs the native cycle-counter object under Unicorn AArch64 emulation. Focused flags `--late-policy-only`, `--lock-timing-only`, `--close-update-only`, and `--n-stage-only` target late thermal refusals before mux writes, two-sided `LOCK` preemption, staged `N` visibility during close, and the 20 µs `N`-to-`UPDATE` settle.
- **Native OS adapter check.** `checks/os-cpu-clock-native.py --build BUILD --output OUTPUT` emulates the compiled OS register adapter to verify admission, all 17 allowed reads, 6 allowed writes, completion barriers, and address/owner refusals.
- **Board evidence.** Board queue entries `1793512930164628324-8c5d13f4` and `1793513153733329412-dfa025f8` diagnosed an early close mismatch where `N` stayed 77 until the 20 µs `N`-to-`UPDATE` settle and write completion barriers were added. Entry `1793513595977482947-679bf1ea` (image SHA-256 `ad25bc86d87130038dfafddae2a63250c694e2db7f375d4d01371967d978c4cf`) then passed all eight 4096-round reliability workers and clean close on port 3-3. Subsequent OS thermal stepping, 608 s soak, and top-OPP runs are recorded in [power-thermal.jsonl](evidence/power-thermal.jsonl) and [cpu-top-opp.jsonl](evidence/cpu-top-opp.jsonl) (`tools/evidence.py table power-thermal` and `tools/evidence.py table cpu-top-opp`).
