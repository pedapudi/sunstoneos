# The thermal owner waits for interrupts and absolute deadlines

**Status.** Implemented and host-tested (`checks/event-thermal.py`, `checks/os-thermal-cadence.py`). One physical recognition run recorded a complete temperature window and owner wait counters (`1794480366026154644-3f956821` in [thermal-owner-events.jsonl](../evidence/thermal-owner-events.jsonl)). [CPU-B alarm delivery](../status/power-thermal.md) passed on 3-1. Steady idle wake rates and `WFI` residency remain open.

The thermal owner task in [apps/os/thermal.c](../../apps/os/thermal.c) registers once with the [scheduler deadline facility](scheduler-realtime.md#high-resolution-deadlines-use-a-separate-compare-consumer). After each bounded pass, it blocks on a task notification until the earliest absolute microsecond deadline, so periodic scheduler ticks alone never wake it.

## Deadlines, interrupts, and NPU freshness

Four absolute deadlines govern steady operation.

- **Sensor cadence.** THS reads keep a 25 ms phase and skip missed slots if a read runs long.
- **Cached report cadence.** USB/host report snapshots keep a separate 125 ms phase. An interrupt arriving between sensor slots can shift report timing, creating a separate report wake.
- **Staleness and loss bounds.** The owner schedules a wake 1 µs past the 1 s staleness deadline of the oldest channel, checking overdue deadlines before overwriting readings. Stale readings force the CPU cooling floor and pause new NPU submissions even while passive throttling is active. Any channel without a valid sample for more than 5 s triggers a critical stop.
- **Stop deadline.** Once the OS begins stopping, `deadline()` shortens reads to fit the shutdown bound.

Fresh readings on all five channels restore NPU admission even during passive throttling. If an NPU task sees an expired freshness deadline before the thermal owner runs, it clears admission only for that publication so a concurrent refresh can retry and a later refresh wakes both NPU tasks. On an open [NPU queue](npu-fast-path.md), the owner checks freshness at open and before each submission, holding pending descriptors with reserved buffers while letting an in-flight job finish its fence and retrying pending work on recovery.

THS interrupt 71 masks itself in the GIC and notifies the thermal owner, which reads status, clears observed bits, and rearms the SPI ([thermal.md](../thermal.md#polling-and-deferred-interrupt-service)). Because THS admission, GIC distributor write-pending (`drivers/gpu/gicv3_spi.c`, 100 ms elapsed budget unaffected by extra notifications), and CPU clock transitions (`apps/os/cpu.c`) provide no completion interrupt, those phases retry on a 1 ms absolute deadline. During a registered OS stop ([failure-return.md](failure-return.md#the-ending)), sampling continues until earlier quiesce classes drain, after which the task masks INTID 71, verifies THS disable, and completes registration.

## Wake counters and host checks

An optional 48-byte `os_thermal_wake_record` in image RAM holds six 64-bit counters written solely by the thermal task (start time, last return time, wait returns, notifications, deadline expiries, and errors). Returning recognition images capture it alongside the thermal window ([cpu-return-thermal.md](cpu-return-thermal.md)). Because it spans startup, workload, and shutdown, it does not isolate steady idle sampling rates.

- `checks/event-thermal.py` runs the real thermal task, FreeRTOS kernel, and deadline mechanism. It checks 40 wakes per idle second (both tick-aligned and 123 µs offset), 48 wakes (1 interrupt plus 47 deadlines) when an alarm establishes an off-grid report phase, phase preservation, and clean suspension after stop. Replacing the precise deadline wait with a 1-tick delay fails the idle checks.
- `checks/os-thermal-cadence.py` verifies delayed reads, missed slots, policy freshness, thermal faults, and the 100 ms GIC rearm budget under modeled THS and GIC state.
- View recorded measurements with `tools/evidence.py table thermal-owner-events`.

## Observing cooling during a workload

On images with [system information](system-information.md), run `sensors` or call `sunstone.get("thermal/policy")` in Python. Each policy row captures one atomic update across all five channels, with bits 0 through 4 of `seen`, `passive`, and `stale` mapping to `CPUB`, `DDR`, `NPU`, `CPUL`, and `GPU`.

At startup, a `NORMAL` level coexists with restricted load until `seen` reaches `31` (`0x1f`). After that, `fresh_until_us` reports the inclusive validity deadline of the oldest reading, and the shell flags `expired=true` as soon as that deadline passes.

Compare `step_us` and `floor_us` before and after a workload over the `update_us` interval to measure how long the policy requested intermediate (`STEP`) and minimum (`FLOOR`) CPU clocks. Returning to `cooling=none` preserves both totals, while `clocks` reports actual applied frequencies separately. `checks/obs-devices.c` verifies both cooling stages inside one 125 ms report interval plus GPU reading loss and recovery. On port 3-1, passive samples 142 and 143 fell between two `NORMAL` reports 125 ms apart ([status/power-thermal.md](../status/power-thermal.md)), showing that periodic 125 ms snapshots alone can miss brief cooling requests.
