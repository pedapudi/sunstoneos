# Native A733 thermal monitoring

The OS thermal service (`apps/os/thermal.c`, linked in every OS image) drives the A733's five physical Thermal Sensor (THS) channels from a single owner task on core 0. Shared Clock Control Unit (CCU) updates go through `apps/os/device-owner.h`, while pure calibration, temperature conversion, and board policy live in `drivers/thermal/a733_thermal.c` (`include/a733_thermal.h`).

**Status.** Implemented, host-tested, and board-exercised for five-channel acquisition, 608 s bare-board soak, and bin-4 passive cooling at a 44 °C test threshold ([status/power-thermal.md](status/power-thermal.md)). Independent physical temperature accuracy, hardware IRQ71 alarm delivery, and production 110 °C critical shutdown remain open ([designs/thermal-management-qualification.md](designs/thermal-management-qualification.md)). View structured records with `tools/evidence.py table thermal`.

| Channel | Sensor location |
| --- | --- |
| 0 | Cortex-A76 cluster (`CPUB`) |
| 1 | Memory controller (`DDR`) |
| 2 | Neural Processing Unit (`NPU`) |
| 3 | Cortex-A55 cluster (`CPUL`) |
| 4 | Graphics Processing Unit (`GPU`) |

Both the A733 manual and vendor thermal driver define these five physical channels. Device-tree zones naming channels 5 through 7 correspond to no hardware and are omitted.

## Calibration uses the A733-specific layout

`a733_thermal_calibrate()` reads three Security ID (SID) shadow words at `0x03006244`, `0x03006248`, and `0x0300624c` (matching `sun60iw2_ths_calibrate` and U-Boot shadow offset `0x200`). Their lowest 72 bits pack six 12-bit fields (factory temperature in tenths of a degree Celsius followed by factory codes for channels 0 through 4). The upper 24 bits of `0x0300624c` hold DVFS speed-bin data and are ignored.

For a 12-bit raw code `r`, `a733_thermal_temperature()` computes temperature in millidegrees Celsius as `-62 * (r - 2822)` when `r > 1769`, and `-59 * (r - 2835)` when `r <= 1769`. For factory temperature `f` in tenths of a degree, each channel's calibration register value is `2048 - trunc((100 * f - temperature(factory_code)) / -62)` with signed truncation toward zero. Missing or erased fields or an out-of-12-bit result refuse initialization before any register write.

The vendor piecewise formula jumps from 62.894 °C at code 1769 to 65.224 °C at code 1770. Hardware alarm thresholds therefore take raw calibrated 12-bit codes (lower codes mean hotter temperatures within each branch, hot codes stay below hysteresis codes, and critical codes stay at or below hot codes). Every board policy trip lies in the `r <= 1769` branch (for example, code 1394 is 85.019 °C, code 1309 is 90.034 °C, and code 970 is 110.035 °C), so the discontinuity never reorders a reading against a policy trip.

## Resource ownership and real clock setup

The thermal owner acquires an exclusive `A733_CLOCK_THS` lease alongside shared `A733_CLOCK_FABRIC`, `A733_CLOCK_REF`, and `A733_CLOCK_OSC` leases (plus `A733_CLOCK_PERI0` when APB1 selects `PERI0`). Shared CCU updates (`CCU+0xfc0` and `CCU+0xfe4`) use `os_owner_update` under the platform register lock, while private THS registers (`0x02522000`) use `os_owner_rd` and `os_owner_wr` without the global lock.

- **Shared `GPADC0_24M` clock (`CCU+0xfc0`).** Both thermal and GPADC (`apps/os/adc.c`) validate `CCU+0xfc0` (A733 manual section 4.1.6.170) with `a733_clock_gpadc24m_valid()` (`include/a733_clock_reference.h`), accepting divider 1 from `SYS_CLK24M` (mux 0, normalized through `PLL_REF`) or direct 24 MHz `DCXO` (mux 1). On board 3-1, `OSC = 0x983fb0f7` and `REF = 0xf8675f00` decode 26 MHz with `N = 96` and `M = 104`, yielding normalized 24 MHz. If boot leaves `GPADC0_24M` gated off, thermal takes `A733_CLOCK_GPADC24M` exclusively, programs the valid 24 MHz source, enables bit 31, and calls `a733_clock_publish_stable()` to downgrade it to shared ownership so `ss_adc_open()` can use it. If boot already left `GPADC0_24M` enabled on a valid source, thermal leases it shared and never writes `CCU+0xfc0`.
- **Sensor initialization.** Startup validates the oscillator, `PLL_REF`, APB1 parent, and APB1 divider (leaving parent and APB1 registers read-only), releases THS reset and opens the THS bus gate at `CCU+0xfe4`, and refuses any inherited enabled sensors or interrupts at `0x02522000`. It writes the five calibration corrections, acquisition control `0x01df002f`, filter 5, and period 28 (matching the A733 vendor driver), clears stale pending bits, installs alarm and critical thresholds (keeping `THS_DATA_INTC` clear), and enables all five sensors last.

## Polling and deferred interrupt service

`ths_read()` in `apps/os/thermal.c` runs every 25 ms or immediately when GIC SPI 39 (INTID 71) notifies the owner task ([designs/thermal-owner-events.md](designs/thermal-owner-events.md)). Without taking the global register lock, it reads data-ready and alarm status, gathers nonzero channel codes, and clears observed pending bits with write-one-to-clear. Channels convert asynchronously, so concurrent conversions can coalesce and a sample can report events with no new data.

In the integrated OS, `os_thermal_irq` masks INTID 71 in the GIC and notifies the thermal task. The task reads and clears THS flags, then rearms INTID 71 after distributor propagation completes within a 100 ms deadline and verifies the enable readback. Hardware alarm and critical flags trigger an immediate read, while the software policy acts on converted readings and reading age.

## A fixed board policy throttles and stops work

`a733_thermal_policy_update()` runs after every THS read and publishes one of three levels (`A733_THERMAL_NORMAL`, `A733_THERMAL_THROTTLE`, or `A733_THERMAL_CRITICAL`).

- **`NORMAL`.** No passive trip, staleness, or critical condition holds. Until all five channels report a valid sample (`seen == 0x1f`), the OS keeps workloads restricted.
- **`THROTTLE`.** Any passive trip is active, or any channel's last valid sample is older than 1 s (`A733_THERMAL_STALE_US`, matching the vendor zone polling delay). On a managed bin-4 chip, a CPU or GPU passive trip selects intermediate cooling (`STEP`, 1196/1404/910 MHz), reaching halfway between passive and effective critical selects minimum cooling (`FLOOR`, 1014/1014/598 MHz), and a DDR trip or stale reading selects `FLOOR` immediately until every trip and stale condition clears ([cpu-clock.md](cpu-clock.md#the-thermal-policy-selects-operating-points)).
- **`CRITICAL`.** Any channel reaches its critical trip, goes more than 5 s without a valid sample (`A733_THERMAL_LOST_US`), or fails supervision (controller fault, replayed sequence, or backward time). `CRITICAL` latches for the rest of the boot.

| Channel | Passive trip | Hysteresis | Critical trip |
| --- | --- | --- | --- |
| 0 (`CPUB`) | 90 °C | 2 °C | 110 °C |
| 1 (`DDR`) | 85 °C | 2 °C | 110 °C |
| 2 (`NPU`) | None | None | 110 °C |
| 3 (`CPUL`) | 90 °C | 2 °C | 110 °C |
| 4 (`GPU`) | 90 °C | 3.304 °C | 110 °C |

Trips match `thermal-zones` in pinned `sun60iw2p1.dtsi` with two board-specific choices. First, `DDR` adds an 85 °C passive trip because JEDEC LPDDR5 standard refresh covers up to 85 °C die temperature and no decoded boot0 setting shows derated refresh (the THS `DDR` channel sits near the memory controller with an unknown offset from the DRAM die). Second, `GPU` uses a 3.304 °C hysteresis band (56 sensor codes, clearing below 86.696 °C) to cover the largest single-sample reversal observed on hardware (3.286 °C across 3,591 readings in 187 runs, [storage.jsonl](evidence/storage.jsonl)).

Test images may lower CPU trips before the first update via `SUNSTONE_THERMAL_TEST_CRITICAL_MC` (`a733_thermal_policy_cpu_limit`) or `a733_thermal_policy_cpu_passive`, and can never raise the critical limit above 110 °C. On port 3-1, a 608 s bare-board soak with six cores at bin-4 top points (1794, 2002, and 1274 MHz) rose from 38.7 °C to 65.2 °C on CPU and 60.8 °C on DDR without reaching a passive trip (`1797210438139215892-8153d0fa`, `apps/thermal-perf`, 2026-12-13). Board demonstrations of passive cooling therefore lower the CPU passive threshold to 44 °C ([designs/concurrent-accel.md](designs/concurrent-accel.md#passive-cooling-with-live-queues)).

Other tasks read `a733_thermal_policy_seen()` and `a733_thermal_policy_level()`. Because updates publish `seen` after `level`, reading `seen` then `level` observes at least the level produced by those readings. On `CRITICAL`, the `notify` callback revokes accelerator admission, requests NPU local stop, initiates OS stop to FEL, and steps the CPU clock close (returning 1 when issued, 0 to retry on the next update, or another value to latch an uncertain outcome).

## Fault containment ends sensor service and blocks clock raises

If startup, reading, GIC rearm, or stop verification fails, `apps/os/thermal.c` runs `ths_contain()` and fault handling.

- It publishes `CRITICAL` load state, requests NPU stop, masks INTID 71, gates THS and asserts THS reset in `CCU+0xfe4` (bit 0 then bit 16), and closes `GPADC0_24M` (`CCU+0xfc0` bit 31) only if thermal still holds it exclusively before publication.
- It calls `a733_clock_retain()` to free the THS clock token while setting `no_temperature` in the [clock registry](clock-leases.md). That flag blocks every clock raise and triggers `apps/os/cpu.c` to lower CPU clocks back to boot points.
- Outside a system stop, the OS keeps running under those restrictions. Inside a system stop, an uncontained thermal fault counts as a failed close.

## References and host validation

Primary references are the [A733 vendor thermal driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/thermal/sunxi_thermal.c) (mainline [sun8i_thermal.c](https://github.com/torvalds/linux/blob/master/drivers/thermal/sun8i_thermal.c) lacks A733 calibration) and A733 User Manual V1.00 chapter 7 and sections 4.1.6.170 through 4.1.6.172 (PDF SHA-256 `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`, cached manifests in `~/.cache/sunstoneos/sources/thermal/sources.json`).

- `checks/thermal-policy.c` runs the real policy under AddressSanitizer and UndefinedBehaviorSanitizer across every passive trip and hysteresis (including DDR code 1395 at 84.96 °C, 1394 at 85.02 °C, 1428 at 83.01 °C, 1429 at 82.95 °C, and critical code 970), staleness recovery, 5 s loss, repeated or uncertain stop requests, and `seen`/`level` ordering.
- Archived controller, calibration, normalized-24 MHz adoption, and mutex-contention batches live in [thermal.jsonl](evidence/thermal.jsonl) and `~/.cache/sunstoneos/evidence/thermal-20261016/batch1/` (8,748 bytes text/rodata, 0 static writable bytes, 240-byte max direct stack frame).
