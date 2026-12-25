# Design for Cortex-A76 placement, OS CPU clock ownership, and in-line SGIs

**Status.** Implemented, host-modeled, and emulated. Integrated OS images linking this placement, in-line software-generated interrupts (SGIs), and CPU clock driver have run on the boards for thermal stepping and soak qualification ([power-thermal.jsonl](../evidence/power-thermal.jsonl)), while the specific A76 recognition baseline and top-point application comparison (`B1`, `A1` through `A3`) remain open.

This design implements the placement constants of [smp-heterogeneous.md](smp-heterogeneous.md) under [performance-architecture.md](../performance-architecture.md), integrates [the CPU clock driver](../cpu-clock.md), and applies the vendor top operating points from [cpu-top-opp.md](cpu-top-opp.md). View host budgets and readings with `tools/evidence.py table cpu-a76-dvfs`.

## Three mechanisms in the OS image

1. **Cortex-A76 application placement.** `include/a733_smp_placement.h` places default application compute work on Cortex-A76 cores 6 and 7 (`A733_SMP_APPLICATION_CORE = 6`, `A733_SMP_WORKER_CORE = 7`) while confining OS services to core 0 and untagged application tasks to Cortex-A55 cores 0 through 5 (`A733_SMP_A55_MASK = 0x3F`).
2. **Speed-bin CPU clock ownership.** The core 0 thermal task owns `drivers/clock/a733_cpu_clock.c` (`apps/os/cpu.c`), raising CPU-L, CPU-B, and the DSU to the chip's vendor top points (or delegating to [performance-modes.md](performance-modes.md) when the bin defines modes) and lowering them at stop or thermal fault.
3. **Affinity-aware time slicing and in-line SGIs.** The tick yields a core only when a ready, non-running task admits that core, and `vInterruptCore` writes `ICC_SGI1R_EL1` directly at EL1 without taking `SVC 117`.

## Placement and clock ownership

- **Placement constants.** `platform/a733-smp-cached/FreeRTOSConfig.h` defines `configTASK_DEFAULT_CORE_AFFINITY` as `os_space_default_affinity` (`include/os_space.h`), keeping OS services without an explicit affinity on core 0 and application tasks without an explicit affinity on cores 0 through 5. The main task uses the affinity requested by the application's init hook (`ss_main_task`), defaulting to A55 cores when unset (`apps/os/application.c`). In GPU builds, `apps/os/start.c` asserts `OS_RECOGNITION_CORE == A733_SMP_APPLICATION_CORE`.
- **Startup clock report.** Before the scheduler starts, `os_thermal_start` calls `os_cpu_admit` (`apps/os/cpu.c`), which reads the oscillator, speed-bin eFuse (`0x0300624c`), and PLL and mux registers for CPU-L (`0x08871000`), CPU-B (`0x08872000`), and the DSU (`0x08873000`). Startup refuses only a failed register read. The driver accepts any decodable starting PLL rate and moves it safely to a speed-bin table point, leaving undecodable domains unchanged.
- **Configuration without a separate grant.** `apps/os/cpu.c` initializes `struct a733_cpu_clock_config` with only its owner token (`A733_BOARD_CPU_OWNER`). The chip's speed-bin table (`a733_cpu_clock_top`) itself defines the admitted upper bounds. Chips whose fuse code has no table column stay at boot clocks and voltages.
- **Thermal-task driver loop.** After the thermal policy starts, `os_cpu_clock_step` inspects CPU-L and CPU-B read-only (deadline equal to the PMIC owner's 1 s supervision window). In a bin with performance modes (`os_cpu_perf_modes`), `apps/os/perf.c` performs the boot raise to High mode and handles runtime switches. Otherwise, `apps/os/cpu.c` requests CPU-B, CPU-L, and the DSU in order once each domain's sensor reports a valid sample, with a 120 ms request deadline.
- **Atomic publication record.** One 64-bit atomic word in `apps/os/cpu.c` packs applied CPU-L and CPU-B rates in MHz, rail voltages in mV (11 bits each), and a 20-bit completed-transition counter. The owner writes it with store-release and EL0/EL1 readers load it with load-acquire. `os_cpu_clock_line` prints this record alongside the DSU rate, speed-bin word, modulation bits, and longest parked interval.

## Polling, barriers, and synchronization

Core 0 handles thermal INTID 71 and, in GPU images, GPU INTID 95. The thermal task sleeps until notified or until its next deadline, reading sensors every 25 ms (or on interrupt) and polling active clock work every 1 ms. Each pass runs the thermal sensor step first and one 200 µs driver burst (`BURST_US`) second, so a `CRITICAL` reading is delayed by at most one 200 µs burst before stopping the OS. [cpu-clock.md](../cpu-clock.md) specifies the full transition state machine, 20 µs DCXO-park and `N`-to-`UPDATE` settles, two-sided `LOCK` timing, and 1 ms voltage ramp waits.

- **MMIO barriers.** Driver state and the publication word are static in `apps/os/cpu.c` with no DMA buffers. The write adapter `clock_write` executes `a733_mmio_dsb_sy()` after every clock register write (both PLL and mux writes) on the `Device-nGnRnE` pages so each write completes before settling waits begin.
- **Shared manager locks.** Clock registry, rail ledger, and PMIC provider state changes use their existing manager locks (section 1.7 of the performance architecture).
- **In-line SGI send.** `vInterruptCore` (`patches/freertos-smp-c.patch`) reads `TPIDRRO_EL0` once. When the task control block (TCB) field is nonzero and either bit 56 is set (an EL1 task) or `ullPortInterruptNestings` for the core in bits [55:48] is nonzero (an interrupt handler), it executes `DSB ISHST` and writes `ICC_SGI1R_EL1` directly using `portSGI1R_VALUE` (`(core << 16) | 1` on A733 for SGI 0). Otherwise it falls back to `SVC 117` because `ICC_SGI1R_EL1` is `UNDEFINED` at EL0 (Arm IHI 0069G, section 12.2.21). From handler context, the send omits `ISB` because exception return synchronizes context. From EL1 task context, it appends `ISB`, matching `gic_ipi_send_mask` in pinned Linux `irq-gic-v3.c` (`e5f0a698`).
- **Affinity-aware time slice.** `patches/freertos-smp-tasks.patch` computes the union of affinity masks of ready, non-running tasks per running priority once per tick, yielding a core only when a waiting task admits that core. This eliminates wasted time-slice SGIs to dedicated application cores.

## Host-modeled and emulated figures

All measurements below come from host models and QEMU emulation (`cpu-a76-dvfs.jsonl`).

| Metric | Base | Measured | Record in `cpu-a76-dvfs.jsonl` |
| --- | --- | --- | --- |
| Core 0 tick waking no task (median instructions, SVC, DSB, SGI) | 1,345, 5, 28, 5 | 554, 0, 18, 0 | `cpu-a76-dvfs-host-budgets` |
| `vInterruptCore` from handler (instructions, SVC, DSB, ISB) | 161, 1, 2, 1 | 18, 0, 1, 0 | `cpu-a76-dvfs-host-budgets` |
| EL1 cross-core round trip in QEMU (instructions) | 12,191 | 11,994 | `cpu-a76-dvfs-host-budgets` |
| EL0 SGI send path | Upstream | 5 instructions added | `cpu-a76-dvfs-host-budgets` |
| Owner ticks while parked (about 20 µs lock) | None | 0 (23 µs model park) | `cpu-a76-dvfs-host-budgets` |
| CPU-B raise with voltage write (early adapter model) | None | 5 clock writes, 1 PMIC write | `cpu-a76-dvfs-host-budgets` |
| Startup report and inspection reads | None | 8 report reads (no writes), plus 22 inspection reads and 2 PMIC snapshots | `cpu-a76-dvfs-host-budgets` |
| Modeled CPU-only recognition at 2,002 MHz | Unmeasured | 1.20 s modeled | `cpu-a76-dvfs-recognition-model` |

The current `clock_write` issues `DSB SY` after every clock write (five barriers per five-write transition). The October 2026 host-budget record predates that change and measured three mux-only barriers. Host checks `checks/cpu-clock-check.py`, `checks/os-cpu-clock-native.py`, `tools/check-smp.py`, and `tools/check-mimus-smp.py` are recorded in `cpu-a76-dvfs-host-checks`.

## Failure classes

| Failure | Class (section 1.8) | Behavior in current `apps/os/cpu.c` | Retained state |
| --- | --- | --- | --- |
| Startup report register read failure | 1 | `os_cpu_admit` returns 0 and boot stops | None |
| Transition `REFUSED`, or `EXPIRED` before PLL write | 1 | Cluster stays at previous rate covered by its rail | None |
| Transition `RETAINED` (update/lock timeout, mismatch, rejected PMIC write) | 2 (`OS_QUIESCE_DEVICE_ONLY`) | Fault recorded in quiesce state and crumbs. Clock owner stops further changes while the rest of the OS runs on | Driver returns its own lease tokens via `a733_rail_retain` and `a733_clock_retain`. Cluster may remain parked on DCXO after a PLL fault |
| `THROTTLE` lowering refused | 1 | Attempted once per episode. `CRITICAL` still stops the OS | None |

## Limitations and open work

- **No load-based governor or idle core power-down.** Clocks run at the selected mode's fixed operating points with no dynamic load governor or cluster migration. Applications at EL0 lack PMU access, so runtime logs report configured rates.
- **Operating-point approval gate.** The board runner checks image descriptor points against `tools/cpu-reviewed-points.json` and requires recorded coordinator approval for other points (`tools/board_images.py`).
- **Open application benchmarks (`B1`, `A1` through `A3`).** Measure A76 recognition parity and timing on each board at boot0's 1,014 MHz (`B1`, predicted about 2.10 s) and at 2,002 MHz (`A2`, predicted about 1.20 s), building on the read-only port 3-3 baseline in `cpu-a76-dvfs-b1-readings-3-3` and port 3-1 speed-bin word `0x495`.
- **Host real-time gate.** Run the `soak8` real-time gate on a lightly loaded host.
