# Design for default vendor top operating points on CPU clusters and DSU

**Status.** Implemented and host-modeled across both clusters and the DynamIQ Shared Unit (DSU). Returning steps 1 through 6 are qualified on port 3-3 (CPU-B 2002 MHz, CPU-L 1794 MHz, DSU 1274 MHz under an eight-core load, [cpu-top-opp.jsonl](../evidence/cpu-top-opp.jsonl)). Integrated OS boots have also reached bin-4 top points and stepped under load ([power-thermal.jsonl](../evidence/power-thermal.jsonl)). Combined workload qualification and fatal-outcome rail recovery remain open.

Every hardware block defaults to the vendor's highest operating point for the chip's speed bin, with lower points as optional modes ([AGENTS.md](../../AGENTS.md)). This design derives those operating points and the vendor rate-change sequence from pinned references, compares them with [the CPU clock driver](../cpu-clock.md), and summarizes board qualification. For OS core placement and owner integration, see [cpu-a76-dvfs.md](cpu-a76-dvfs.md). For runtime High and Low mode switching, see [performance-modes.md](performance-modes.md). Inspect evidence records with `tools/evidence.py table cpu-top-opp`.

## References

Citations refer to the pinned board kernel (`linux-orangepi` `2ac08e8c`) unless noted otherwise. Pinned copies, SHA-256 digests, and URLs live in `~/.cache/sunstoneos/evidence/reference-backsolve-20261025/cpu/sources.json`, and `checks/cpu-clock-check.py` verifies each file it parses against the kernel Git tree.

- `arch/arm64/boot/dts/allwinner/sun60iw2p1-cpu-vf.dtsi` V0.9 (SHA-256 `d5535630…`) defines the operating-point tables and speed-bin map.
- `arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi` and `sun60i-a733-orangepi-zero3w.dts` bind CPU-L (`cpu0`) and the DSU (`dsufreq`) to `reg_dcdc5` and CPU-B (`cpu6`) to `reg_dcdc3`.
- `bsp/drivers/cpufreq/sun50i-cpufreq-nvmem.c`, `cpufreq-dt.c`, and `drivers/opp/core.c` select the bin column and order voltage against frequency.
- `bsp/drivers/clk/sunxi-ng/ccu-sun60iw2-cpupll.c`, `ccu_nkmp.c`, and `ccu_common.c` define PLL bitfields, update polling, and three-sample lock qualification.
- `bsp/drivers/dsufreq/sunxi-dsufreq.c` enforces the DSU ratio and floor rules.
- `bsp/drivers/power/regulator/axp2101-regulator.c` and `u-boot` `b791be84` `pmu_axp8191.c` define AXP8191 `DCDC3` and `DCDC5` voltage steps and settle rounding.
- Board kernel configuration (`orangepi-build` `a95129bf` `external/config/kernel/linux-sun60iw2-current-a733.config`, SHA-256 `ae50f80a…`) records which drivers the shipped Linux kernel builds.
- `boot0_sdcard_orangepizero3w.fex` (SHA-256 `829ea8e3…`), documented in [reference-backsolve-cpu.md](../reference-backsolve-cpu.md#dvfs-raises-voltage-before-frequency), provides the only vendor precedent for parking a CPU mux on the oscillator.

## Vendor top operating points by speed bin

The vendor `cpufreq` and `dsufreq` drivers read the SID eFuse word at `0x0300624c`, map the code through `vf_mapping_table`, and select column `26m-vf%04x` for the 26 MHz oscillator. Zero-microvolt rows are unusable because the regulator range is 500 to 1540 mV. Both test boards read code `0x04` (`26m-vf0400`, word `0x496` on port 3-3 and `0x495` on port 3-1).

On bin `vf0400` at 26 MHz, the table rows (`sun60iw2p1-cpu-vf.dtsi`) give these points.

| Domain and rail | Admitted points (MHz at mV) | Top point | Top at 800 mV |
| --- | --- | --- | --- |
| CPU-L, `DCDC5` | 416, 780, 1014, 1196 at 800. 1404 at 840. 1508 at 880. 1612 at 920. 1716 at 960. 1794 at 1000 | **1794 MHz at 1000 mV** (`:599`, `:615`) | 1196 MHz (`:438`, `:454`) |
| CPU-B, `DCDC3` | 416, 780, 1014, 1196, 1404 at 800. 1508 at 820. 1612 at 840. 1716 at 870. 1794 at 920. 1898 at 970. 1950 at 1000. 2002 at 1050 | **2002 MHz at 1050 mV** (`:1340`, `:1356`) | 1404 MHz (`:1110`, `:1126`) |
| DSU, `DCDC5` | 312, 598, 780, 910 at 800. 1066 at 840. 1144 at 880. 1222 at 920. 1248 at 960. 1274 at 1000 | **1274 MHz at 1000 mV** (`:1989`, `:2005`) | 910 MHz (`:1851`, `:1867`) |

Across all nine vendor columns, applying the `dsufreq` rule with both clusters at their top points yields the following maxima. Code 0 uses the all-column conservative envelope ([cpu-clock.md](../cpu-clock.md)).

| Column | CPU-L top (MHz at mV) | CPU-B top (MHz at mV) | DSU top (MHz at mV) | Highest at 800 mV (CPU-L, CPU-B, DSU) |
| --- | --- | --- | --- | --- |
| `vf0000` | 1794 at 1000 | 1976 at 1050 | 1352 at 1000 | 1404, 1508, 1066 |
| `vf0100` | 1612 at 1050 | 1794 at 1050 | 1222 at 1050 | 1092, 1300, 832 |
| `vf0200` | 1794 at 1050 | 2002 at 1050 | 1274 at 1050 | 1300, 1508, 988 |
| `vf0300` | 1404 at 860 | 1612 at 900 | 1066 at 860 | 1196, 1196, 780 |
| `vf0400` | 1794 at 1000 | 2002 at 1050 | 1274 at 1000 | 1196, 1404, 910 |
| `vf0500` | 1794 at 950 | 2002 at 1000 | 1274 at 950 | 1404, 1508, 1066 |
| `vf0600` | 1404 at 840 | 1612 at 850 | 1066 at 840 | 1196, 1508, 910 |
| `vf0401` | 1794 at 950 | 2002 at 1000 | 1274 at 950 | 1404, 1508, 1066 |
| `vf0501` | 1794 at 900 | 2002 at 960 | 1274 at 900 | 1404, 1508, 1066 |

The shipped Orange Pi kernel enables `CONFIG_AW_CPUFREQ_DT=y` and `CONFIG_ARM_AW_SUN50I_CPUFREQ_NVMEM=y` under `schedutil` with no frequency clamp, reaching both cluster tops under load. It leaves `CONFIG_AW_SUNXI_DSUFREQ` unset, keeping the DSU at boot firmware's 494 MHz. SunstoneOS adopts Allwinner's DSU table and `dsufreq` rule as the default.

## The driver and the vendor sequence

AXP8191 `DCDC3` (`0x14`) and `DCDC5` (`0x16`) encode voltage in bits 6:0 as 500 mV plus 10 mV per step up to `0x46` and 20 mV per step above it, preserving bit 7 (which reads set on port 3-3, giving `0x9e` for 800 mV, `0xb2` for 1000 mV, and `0xb7` for 1050 mV). The vendor `dsufreq` driver caps the DSU at three quarters of the faster cluster rounded down to a multiple of 26 MHz, keeps its voltage within CPU-L's `DCDC5` point, and holds the DSU at or above 910 MHz (the fastest 800 mV DSU row on `vf0400`) whenever CPU-B runs at or above 1488 MHz. On `vf0400` tops, `min(1482, 1274) = 1274 MHz`.

| Step | Vendor reference | SunstoneOS driver (`a733_cpu_clock.c`) |
| --- | --- | --- |
| Table column | `26m-vf%04x` from SID code | Identical |
| Voltage order | Raise voltage before clock, lower voltage after clock (`drivers/opp/core.c`) | Identical |
| Voltage settle | `ceil(\|delta_uV\| / 250)` rounded up to whole ms (`axp2101-regulator.c`) | Identical |
| PLL lock check | Three `LOCK` reads 3 µs apart, then 20 µs (`CONFIG_AW_STANDARD_CCU=y`) | Identical, using two-sided timestamps and a 70 ms fault bound |
| PLL reprogram | Kernel updates `N` live with LFM enabled. Boot0 parks mux on DCXO | Parks mux on DCXO with PLL output left enabled, plus 20 µs `N`-to-`UPDATE` settle |
| Mux settle | 20 µs after each switch (boot0) | 20 µs |
| Divider `P` order | Kernel grows `P` before `N` and shrinks `P` after `UPDATE` | Writes `P` while parked on DCXO so no consumer sees an intermediate rate |
| Modulation bits | Kernel enables pattern and LFM at probe | Refused when set |
| DSU coordination | Lowered before cluster drop, raised after cluster rise, no voltage write | Driver enforces ratio cap and `DCDC5` ceiling without voltage writes. Owner sequences DSU steps around cluster changes |
| Thermal cooling | Passive trips at 70 °C and 90 °C, critical at 110 °C | Board policy throttles at 90 °C and stops at 110 °C. Bin-4 steps to 1196/1404/910 MHz then 1014/1014/598 MHz |

Parking a running cluster on the oscillator is the one deliberate divergence from Linux, taken from boot0 so `N` alone determines the frequency without LFM. In the host model (`cpu-top-opp-host-budgets` in `checks/cpu-clock-model.c`), one frequency change performs 5 clock register writes, reaching all three bin-4 top points takes 15 clock writes and 2 PMIC writes, and a raise with a 20 µs modeled lock stays parked for 69 µs.

## Default startup raise order

An OS image owning CPU clocks raises domains in vendor order once each domain's sensor reports a valid sample.

1. Raise `DCDC3` to CPU-B's top voltage (`0xb7`, 1050 mV on `vf0400`), wait 1 ms, then set CPU-B to its top rate (2002 MHz, `N = 77`).
2. Raise `DCDC5` to CPU-L's top voltage (`0xb2`, 1000 mV on `vf0400`), wait 1 ms, then set CPU-L to its top rate (1794 MHz, `N = 69`).
3. Set the DSU to `a733_cpu_clock_dsu_top` (1274 MHz, `N = 49` on `vf0400`) with no voltage write.

At shutdown or thermal fault, `a733_cpu_clock_close` reverses the sequence and settles both rails to 800 mV ([cpu-clock.md](../cpu-clock.md#a-stop-closes-every-raised-domain-to-800-mv)).

## Invariants for CPU-B across a ROM return

The FEL boot ROM (`a8e31821…`, [boot-rom-and-boot0.md](../vendor-firmware/boot-rom-and-boot0.md)) reprograms CPU-L and the DSU to `N = 38` on return but never writes `0x08872000` (CPU-B). CPU-B's 1014 MHz boot state (`0xf8802700`, `N = 39`) comes from boot0 once per power cycle, and PMIC rails retain their last written voltage across ROM returns. Four operational rules keep ROM returns safe.

- Every returning image that raises CPU-B lowers it to 1014 MHz before returning cleanly.
- Only a failed run can return with CPU-B raised, in which case `DCDC3` remains at or above that point's voltage because voltage always rises first, and that outcome requires a power cycle.
- Paths that lower `DCDC3` directly (such as step images and board bundle 33) check for boot clock words and hold the CPU-B clock lease while writing `DCDC3`. The driver itself lowers `DCDC3` only after lowering CPU-B or during a settle matched to CPU-B's current rate. Inside the OS, `os_cpu_admit` (`apps/os/cpu.c`) reads the inherited clock tree as a starting point and refuses only a failed register read, because the driver can safely move from any decodable PLL rate to a table point.
- For returning images that link the CPU-return entry guard, `tools/dev-run.py` runs the rail-return helper (board bundle 33, `checks/cpu-rails-return.c`, `checks/os-cpu-return-rails.py`) before launch and after normal return to settle `DCDC3` and `DCDC5` back to 800 mV if elevated.

## Board qualification of steps 1 through 6

Standalone returning CPU0 images on the bundle-15 provider path ([board-bundles-next.md](board-bundles-next.md)) verified each transition step on port 3-3 on 2026-10-25, reading all five thermal sensors before and after each change and halting at 70 °C. Step 6 ran an eight-core workload that relocked all three domains at EL3 before releasing secondary cores (its temporary relock code has since been removed because the OS now drives clocks through `a733_cpu_clock.c`).

| Step | Change tested | Port 3-3 result | Record in `cpu-top-opp.jsonl` |
| --- | --- | --- | --- |
| 1 | CPU-B 1014 → 1404 → 1014 MHz at 800 mV, cores 6 and 7 off | Longest park 59 µs, `DCDC3` stayed 800 mV, 39.7 °C | `cpu-top-opp-step1` |
| 2 to 5 | CPU-L 494 → 1196 MHz, DSU 780 MHz, `DCDC3` 800 ↔ 1050 mV, CPU-B 2002 MHz, `DCDC5` 1000 mV, CPU-L 1794 MHz, DSU 1274 MHz | All clock words matched predictions, hottest sensor 42 °C | `cpu-top-opp-steps2-5` |
| 6 | Eight-core workload at 2002, 1794, and 1274 MHz | 32 rounds per core, relock parks 55, 70, and 69 µs, CPU-B lowered in 54 µs, 37.1 °C | `cpu-top-opp-step6-run` |
| 6 | Per-core background progress against boot rates | 3.85x on A55 cores, 2.06x on A76 cores (1.10 to 1.12 iterations per cycle A76/A55) | `cpu-top-opp-step6-background` |

A separate compute benchmark at the top points measured 3.22x integer work and 3.67x NEON work per cycle on Cortex-A76 relative to Cortex-A55 ([status/cpu-topology.md](../status/cpu-topology.md)).

## Limitations and open work

- **No board run of fatal-outcome rail recovery.** Running the rail-return helper after a fatal or deadline return remains untested on hardware.
- **Board coverage across ROM returns.** Returning to the boot ROM with CPU-L raised above 494 MHz answered on port 3-3 after steps 2 and 5, leaving `DCDC5` at 1000 mV until power removal. No second board has run that sequence.
- **Integrated top-point application parity and sustained thermal qualification.** Standalone steps 1 through 6 and later OS thermal/soak runs ([power-thermal.jsonl](../evidence/power-thermal.jsonl)) established clock transitions on the boards, while end-to-end top-point application timing (predicted near 1.20 s against 2.10 s at boot rates) and sustained multi-accelerator thermal equilibrium remain open ([cpu-a76-dvfs.md](cpu-a76-dvfs.md), [thermal-management-qualification.md](thermal-management-qualification.md)).
