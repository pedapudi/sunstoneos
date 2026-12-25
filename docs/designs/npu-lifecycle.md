# Restart the NPU after CLOSE in one boot

**Status.** Implemented and demonstrated on both boards. Under eight-core CPU
load, 20 local stop-and-restart cycles produced 40 outputs matching the
reference byte for byte, with restart plus the retained `conv8` job taking
3.39 ms and `CLOSE` plus local stop taking 85 to 102 µs
(`1796894955577284642-ee215492`, `1796954556489889631-9102f56e`). On port 3-1,
the same diagnostic switched `PLL_NPU` between 852 MHz and 492 MHz between
local stops (`1797969411794069859-7a1f7c57`). Host coverage lives in
[`checks/os-npu-service.c`](../../checks/os-npu-service.c) case 34 and
[`checks/perf-mode.py`](../../checks/perf-mode.py).

An application using the synchronous Neural Processing Unit (NPU) service (one
slot, `in_flight = 1`) can close the NPU and reopen it later in the same boot.
`ss_npu_close` returns `1` once the controller has closed and the startup
sequencer has stopped the NPU locally (module and bus clocks gated, core, AXI,
and AHB resets asserted, shared SRAM routed back to the CPU, while power domain
4, the DCDC2 rail, and `PLL_NPU` stay ON). The next `ss_npu_run` restarts the
NPU and executes the job. Previously registered graphs stay registered and the
slot keeps its last loaded graph across the stop.

If thermal admission refuses a restart, `ss_npu_run` returns `-2` and leaves
the NPU closed. Restart waits up to one second for the thermal owner to supply
fresh readings on all five thermal channels. Passive throttling permits
restart, while a terminal thermal `STOP` ends admission permanently. Calling
`ss_npu_register_graph` or `ss_npu_model_info` while closed requires no
restart and leaves the NPU stopped.

The resident queue (`in_flight > 1`) does not restart after `CLOSE`. Its idle
power owner and direct queue are claimed once per boot and park permanently on
close (`drivers/npu/npu_runtime_queue.c`), and its ring state and tensor links
are constructed once at open (`apps/os/npu-queue.c`).

## State restored on each cycle

Local stop leaves every software layer in a known stopped state. A restart
advances each layer back to the active state established by the initial open.

| Layer | State after `CLOSE` and local stop | Restored by |
| --- | --- | --- |
| Startup sequencer (`a733_npu_startup.c`) | `STOPPED`, `window_open = 0` | `a733_npu_startup_restart`, then the sequencer waits (including 2 ms settle) to `READY` |
| Interrupt 97 binding (`platform/a733/npu_irq.c`) | Stopped and masked | `os_npu_irq_restart`, invoked by the service worker inside the interrupt critical section |
| Service activation (`npu_service.c`) | Worker `PARKED`, `runtime_parked` set | `prepare` (`PARKED` to `PREPARING`), `resume` (`RESUMING`), and worker resume (`ACTIVE`, `runtime_parked` cleared) |
| Controller (`a733_npu_controller.c`) | `CLOSED` | First `OPEN` after resume reopens once (`reopening`) with `irq_stopped` cleared |
| Runtime slot (`a733_npu_runtime.c`) | `CLOSED` with client open/close marks set | Restored to its pre-close state (`READY` with loaded graph, or `EMPTY`) with marks cleared |
| OS owner (`apps/os/npu.c`) | `closed` and `stopped` set | Bootstrap clears `stopped` before the first register write and clears `closed` once restart completes |
| SDK mailbox (`runtime/npu_app.c`) | `CLOSED` | Accepts requests like `IDLE`, then moves to `RETIRED` at `ss_finish` |

`npu_service_restart_prepare` requires every member closed, no pending job,
request, reply, or direct owner, the interrupt stopped, the worker parked, and
no latched runtime failure. Bound clients, ticket counters, FreeRTOS queues,
the bootstrap allocation, and NPU page tables persist across every cycle.
Before resuming the worker, the bootstrap task re-verifies the bootstrap
allocation and command metadata through the `prepared` check.

## Task responsibilities and deadlines

- **Client task (`apps/os/npu-client.c`).** Serves the application mailbox.
  `CLOSE` waits for the bootstrap task's local stop. A `ss_npu_run` after
  `CLOSE` calls `os_npu_reopen`, posts the restart request to the bootstrap
  task, waits for its answer, and sends `OPEN`. The registration report is
  published after `ss_finish` retires the mailbox.
- **Bootstrap task (`apps/os/npu.c`).** Runs `a733_npu_startup_stop` after each
  `CLOSE` and checks the NPU guard band for stray writes. While stopped, it
  waits for either a performance-mode retune command or a client restart
  request. On restart, it checks thermal admission, drives
  `npu_runtime_restart_poll`, and signals the client.
- **Service worker (`drivers/npu/npu_service.c`).** Parks after the final
  `CLOSE` and resumes only when instructed by the bootstrap task. Any interrupt
  arriving while parked retains the service.

Both local stop and restart-plus-`OPEN` are bounded by a 5 s transition
deadline (`transition_by` in `apps/os/npu.c`), or by `os_stop_deadline_us`
once an OS stop begins. Missing a deadline or failing inside restart retains
all resources and fails the board with a failure record. The OS record
`os_npu_register_record` counts completed starts and stops (`npu_register.starts`
and `npu_register.stops`).

## Checks

[`checks/os-npu-service.c`](../../checks/os-npu-service.c) case 34 runs 20
cycles of start, `SUBMIT`, `CLOSE`, and local stop against the real owner,
runtime, and service on a modeled register file. Each cycle triggers bootstrap
and one job, and verifies matching counts of starts, stops, startup restarts,
and interrupt restarts. Odd cycles reload a graph while even cycles execute the
retained graph. Fault mutations withhold thermal readings before one restart
(refusing reopen while leaving the NPU stopped), fail the interrupt restart,
and fail the startup restart (confirming board failure and no further work).

[`apps/npu-lifecycle`](../../apps/npu-lifecycle/README.md) runs the same 20
cycles on hardware with ShuffleNetV2 and `conv8` while all eight CPU cores run
checked 32-bit floating-point (`float32`) 16×16 matrix products. Alternating
graph order ensures every restart runs the retained graph first without a
reload.

## Compare NPU clocks between local stops

The [lifecycle diagnostic](../../apps/npu-lifecycle/README.md) can also request
two NPU clock changes in one bench boot. On port 3-1, the synchronous service
completed both switches under eight-core CPU load. The
[control and comparison records](../evidence/npu.jsonl)
(`1797969361635467658-68ec863e` and `1797969411794069859-7a1f7c57`) run the
same image with different rate inputs. Because the
[vendor stop and reopen sequence](../npu-startup.md) and
[PLL retune sequence](../npu-pll.md#two-profiles-and-the-rate-change) require
closed NPU gates and asserted resets, every clock change runs after local stop.
Power domain 4 and the 800 mV DCDC2 rail stay on throughout.

| Completed cycles | Before `CLOSE` (live) | After local stop |
| --- | --- | --- |
| 6 | Read 852 MHz | Select 852 MHz (control) or 492 MHz (comparison) |
| 14 | Read the selected rate | Select 852 MHz |
| 20 | Read 852 MHz | Retire normally |

The diagnostic reserves the [performance mailbox](performance-modes.md) from
boot. USB0 can still read published reports while other USB0 performance
commands receive `BUSY`. Without a rate input file, the application hands
command submission back to USB0 permanently. Each switch targets only the NPU.
In the control run (requesting 852 MHz while already at 852 MHz), the planner
skips the hold and PLL retune while still reading all five clock blocks and
four Power Management Integrated Circuit (PMIC) snapshots per command.

Between report reads at the owner's 1 ms cadence, the main task continues
computing checked matrix products. Each command keeps a 5 s application request
bound, while the performance owner allows 150 ms per block read, 1.5 s for
hold, and 50 ms each for rate change and release. Any failure aborts the trial
without issuing further switches. Each accepted record requires matching
command and boot identities, full readback (`read_ok == 31`), fresh `NORMAL`
thermal policy, and the expected NPU gate state. A stopped NPU still reports
its programmed `PLL_NPU` rate. These readbacks confirm programmed register and
PMIC values. They do not measure analog waveforms directly.

Live readbacks after restart confirmed 492 MHz and then 852 MHz at 800 mV. Both
runs produced 40 exact outputs across 20 starts and 20 local stops. Excluding
the cold first cycle, the sum of both inference calls and `CLOSE` across cycles
2–20 totaled 138.484 ms for the 852 MHz control and 144.653 ms for the 492 MHz
comparison (excluding performance commands and output checks).

In cycles 7–14, median ShuffleNetV2 time including restart was 6.522 ms at
852 MHz and 7.302 ms at 492 MHz. With graph load instead of restart, the
medians were 4.514 ms and 5.287 ms. After restoring 852 MHz in cycles 15–20,
both runs agreed within 0.002 ms for each ShuffleNetV2 call type. The `conv8`
medians differed by less than 0.004 ms in both intervals. One paired run
demonstrates operation at both frequencies, leaving repeated switching, thermal
interruption, and electrical energy measurement open.

[`checks/perf-mode.py`](../../checks/perf-mode.py) runs both selections against
the OS owner with modeled providers. It verifies that only the comparison
triggers two PLL retunes, both take 20 PMIC snapshots, and neither requests a
CPU clock change, alongside checks for USB exclusion, missing input, timeout,
incomplete readback, gated live clock, and wrong voltage.
