# Restart the NPU after CLOSE in one boot

Status: implemented and qualified on the board: 20 cycles under eight-core load, 40 runs byte-equal to the reference, restart plus the kept conv8 job 3.39 ms, close and local stop 85 to 102 µs (`1796894955577284642-ee215492`). Host check: `checks/os-npu-service.c`, case 34.

An application of the synchronous NPU service (one slot, one job in flight) may close the NPU and use it again in the same
boot. `ss_npu_close` returns 1 once the NPU is closed and stopped locally: clocks gated and resets asserted, with the
power domain, the rail and PLL_NPU left on. The next `ss_npu_run` starts the NPU again and runs. Registered graphs stay
registered, and the slot keeps the graph it had loaded. A run whose restart is refused returns -2 and leaves the NPU closed.
A registration or a model description after CLOSE needs no restart and leaves the NPU closed.
Restart gives the thermal owner one second to supply fresh readings on all five channels.
Passive throttling permits admission. A thermal STOP stays terminal.

The EL0 ring (more than one job in flight) does not restart: its CLOSE is final. The ring's idle power owner and its direct
queue are claimed once per boot and park permanently at the stop (`drivers/npu/npu_runtime_queue.c`), and the
application's ring state and links are made once at its open (`apps/os/npu-queue.c`).

## The state each cycle restores

A stop leaves every layer in a state from which only a restart leaves. The restart returns each to the state the first
start produced.

| Layer | After CLOSE and the local stop | Restored by |
| --- | --- | --- |
| Startup sequencer (`a733_npu_startup.c`) | STOPPED, register window closed | `a733_npu_startup_restart`, then the startup's own waits (SETTLE) to READY |
| Interrupt 97 binding (`platform/a733/npu_irq.c`) | stopped and masked | the binding's restart callback, run by the service worker in the interrupt's critical section |
| Service activation (`npu_service.c`) | worker PARKED, `runtime_parked` set | prepare (PARKED to PREPARING), resume (RESUMING), the worker's resume (ACTIVE, `runtime_parked` cleared) |
| Controller (`a733_npu_controller.c`) | CLOSED | the first OPEN after the resume reopens it once (`reopening`), with `irq_stopped` cleared |
| Runtime slot (`a733_npu_runtime.c`) | CLOSED; the client's open and close marks set | the state it closed from (READY with its graph, or EMPTY), marks cleared |
| OS owner (`apps/os/npu.c`) | `closed` and `stopped` set | the bootstrap clears `stopped` before the first register write and `closed` when the restart completes |
| SDK mailbox (`runtime/npu_app.c`) | CLOSED | takes requests as IDLE does; RETIRED at `ss_finish` |

The restart requires what the stop left and nothing more: every member closed, no job, request, reply or direct owner left,
the interrupt stopped, the worker parked and the runtime not failed (`npu_service_restart_prepare`). Members, tickets, queues,
the bootstrap allocation and the page tables persist across the cycle. The bootstrap checks the bootstrap allocation and the
command metadata again before the resume (`prepared`), as at the first activation.

## Who does what

- **The client task** (`apps/os/npu-client.c`) serves the mailbox. CLOSE waits for the local stop. A run after CLOSE calls
  `os_npu_reopen`, which posts the restart request to the bootstrap and waits for its answer, then OPENs. The report is
  published after the application retires the mailbox at `ss_finish`.
- **The bootstrap task** stops the NPU after each CLOSE and checks the NPU guard band at each stop; the band's differing words
  stay counted. It then waits for a retune request (performance modes) or a restart request. A restart claims the thermal
  admission, runs `npu_runtime_restart_poll` and answers the client.
- **The service worker** parks after the final CLOSE and resumes only at the bootstrap's request. An interrupt while it is
  parked retains the service.

Every transition has a deadline: the stop and the restart with its OPEN must each complete within five seconds, or before
the stop's deadline once a stop has begun (`transition_by` and `end` in `apps/os/npu.c`, `os_stop_deadline_us`). A missed
deadline fails the board with its record. Any refusal inside the restart retains every resource and fails the board with
its record (the restart retain path). The OS record
`os_npu_register_record` counts the starts and the completed stops, and the runner decodes them as `npu_register.starts`
and `npu_register.stops`.

## Checks

`checks/os-npu-service.c` case 34 runs twenty cycles of a start, a SUBMIT, a CLOSE and the local stop through the real owner,
runtime and service on the modeled register file. Each cycle starts the bootstrap command and the job (two triggers), and the
counts of starts, stops, startup restarts and interrupt restarts must all agree. Odd cycles load the graph again; even
cycles run the kept graph. The mutations withhold the thermal readings before one restart (that reopen is refused and the
NPU stays stopped), refuse the interrupt's restart, and retain the startup's restart; both failures fail the board with
a record and run nothing.

`apps/npu-lifecycle` runs the same cycles on the board with two graphs, ShuffleNetV2 and an eight-channel convolution, while
every CPU core runs checked float32 matrix products. Each cycle runs the graph the slot kept first, so each restart is
measured with a job that needs no LOAD.

## Compare NPU clocks between local stops

The [lifecycle diagnostic](../../apps/npu-lifecycle/README.md) can request
two NPU clock changes in one bench boot. On port 3-1 the synchronous
service completed both changes under eight-core CPU load. The
[control and comparison records](../evidence/npu.jsonl)
(`1797969361635467658-68ec863e` and `1797969411794069859-7a1f7c57`)
cover the same image with different rate inputs.
The [vendor stop and reopen sequence](../npu-startup.md) and
[PLL sequence](../npu-pll.md#two-profiles-and-the-rate-change) require local
stop before the bootstrap changes the clock. Domain 4 and the shared DCDC2
rail stay on. Both rates use 800 mV on bin 4.

| Completed cycles | Before CLOSE | After local stop |
| --- | --- | --- |
| 6 | Read 852 MHz | Select 852 MHz for the control or 492 MHz for the comparison |
| 14 | Read the selected rate | Select 852 MHz |
| 20 | Read 852 MHz | Retire normally |

The diagnostic reserves the [performance mailbox](performance-modes.md)
from boot. USB0 can read published reports. Other USB0 performance commands
receive BUSY. Without a rate input the application hands command submission
back to USB0 permanently. A switch selects only the NPU. The control requests
the current point, so the planner skips the hold and PLL change. The owner
still reads all five blocks and takes four PMIC snapshots per command.

The main task checks a matrix product repeatedly between report reads at
the owner's 1 ms cadence. Each command retains the 5 s application request
bound. The owner allows 150 ms per block read, 1.5 s for hold and 50 ms each
for rate and release. A failure ends the trial without another switch.
Each accepted record requires the matching command and boot identity,
successful readback, fresh NORMAL policy and the expected NPU gate state.
A stopped clock still reports its PLL rate. These readings establish programmed
rates and voltages. They cannot measure the analog signals.

The live readings after restart confirmed 492 MHz and then 852 MHz at
800 mV. Each run produced 40 exact outputs across 20 starts and local
stops. Excluding the cold first cycle, the two inference calls and CLOSE
per cycle totaled 138.484 ms for the control and 144.653 ms for the
comparison. These sums exclude performance commands and output checks.

In cycles 7–14, median ShuffleNetV2 time including restart was 6.522 ms
at 852 MHz and 7.302 ms at 492 MHz. With graph load instead of restart
the medians were 4.514 and 5.287 ms. After restoration both runs were
within 0.002 ms of each other for each ShuffleNetV2 call type.
The corresponding conv8 medians differed by less than 0.004 ms in both
intervals. One pair of runs establishes operation at the two rates.
It leaves repeated switching, thermal interruption and energy use open.

`checks/perf-mode.py` runs both selections against the OS owner with modeled
providers. It checks that only the comparison makes two retunes, both cases
take 20 snapshots and neither makes a CPU request. It also exercises USB
exclusion, a missing input, timeout, incomplete readback, a gated live
clock and an incorrect voltage.
