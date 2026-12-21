# Gate the NPU clocks of the OS service when its queue is idle

The OS NPU service gates its internal clocks after 10 ms without a job. Opening the EL0 ring starts the power owner,
and the next job ungates the clocks at submission. Both gating and ungating run under the queue lock.

## What changes and what stays

The gate stops the clocks inside the NPU and nothing else. It writes two registers of the NPU's own window at
`0x03600000`; it changes no power domain, rail, PLL, CCU gate or reset, and no voltage or frequency.

| Resource | State while gated | Why |
| --- | --- | --- |
| NPU core clocks (`+0x000` bit 0) | stopped | the vendor's internal clock suspension, below |
| PCK-600 domain 4 (NPU, row at `0x07064000`) | ON, unchanged | the ROM uses the shared SRAM at `0x74000-0xf3fff` for its stack and FEL scratch, and the A733 User Manual V1.00 section 2 requires the NPU powered while that SRAM is used ([power boundary](../npu.md#the-supported-npu-power-boundary-preserves-shared-sram)); a domain cycle would also need full startup, with the vendor's 2 ms wait after power (`vip_drv_device_platform.c:1385-1387`) |
| DCDC2 (NPU VDD, shared with VDD-SYS, VDD-DRAM and others) | on at 800 mV | shared supply, boot-on and always-on in the vendor board tree (`sun60i-a733-orangepi-zero3w.dts:2123-2131,2931-2933`) |
| PLL_NPU at 852 MHz, NPU CCU gate and reset | running, unchanged | a PLL relock and the startup sequencer would replace a microsecond resume with a millisecond one |
| Page tables, mappings, slots, joined sequences, ring | unchanged | gating touches no memory |

So the change is a clock gate, not a domain power-down. It goes to review because it writes NPU control registers
outside a job.

## Register sequence

The sequence is the silicon branch of the pinned VIPLite 2 source, `vip_drv_pm.c:142-220` (SHA-256
`f92cc17a7bf5b9fa40a2991dbf9e511eb4b0cddcf09829f2b047bfe4cf141d35`; `inc/vip_lite_config.h:161-163,470-475` selects
silicon and enables internal clock suspension). The part descriptor `a733_npu_idle_part` (`include/a733_npu_idle.h`)
holds the register offsets, masks and time budgets for `drivers/npu/npu_idle.c`.

| Step | Operations |
| --- | --- |
| Gate | Read `+0x000`; keep the scaler field, bits 8:2 (`0x100`). Write it with bit 0 (gate) and bit 9 (reload pulse) set, then with bit 9 clear. Wait at least 1 µs. No register is read afterwards. |
| Ungate | Read `+0x000`, the only register accessible while gated. Write it with bit 0 clear and bit 9 set, then with bit 9 clear. Wait at least 1 µs. Read `+0x000` again and retain the queue if bit 0 is still set. Read `+0x10c` and pulse bit 0 high then low, preserving its scaler field at bits 7:1. |

Each write completes with a DSB. After the shader pulse, SunstoneOS checks `+0x004` for full idle before software
starts a job or closes the device. The predicate uses the `0x7fffffff` mask from the vendor's separate
`vipdrv_hw_wait_idle` routine (`vip_drv_hardware.c:1045-1076`, `vip_drv_hardware.h:69`). When the first read
finds a busy unit, the remaining 100 µs resume budget bounds subsequent reads on the same counter used for
completion. A busy unit at expiry retains the queue and its buffers. The failure record supplies the last idle
word and the required mask. Failed MMIO and settle expiration also retain the queue. An unexpected scaler value
is recorded. The event word `+0x010` clears on read and belongs to the completion path.

## When the NPU gates and ungates

- **Gate.** The power owner, a static EL1 task on the NPU interrupt core, gates after 10 ms of continuous idle. It
  waits on the shared deadline facility. Under load it checks the queue every 10 ms or at the current job's
  expiry, whichever comes first. It gates only under the queue lock and only when the direct queue holds no job,
  completions equal submissions, the last completion left every unit idle, the lifetime window is open and the
  interrupt controller reports the NPU interrupt neither pending nor active. While gated it arms no alarm.
- **Ungate, in place.** The device is needed only when a job starts. `start()` in `drivers/npu/npu_runtime_queue.c`,
  which every job start passes through, runs the ungate sequence itself when the phase is gated, then queries the
  interrupt controller once (a pending NPU interrupt after the ungate is retained as `RESUME_IRQ`) and writes the
  command address and fetch word in the doorbell supervisor call.
- **Rearm.** After the supervisor call returns, the producer wakes the owner for the first job after resume.
  A job with a timeout below 10 ms also needs a wake because it may expire before the next alarm.
  If an interrupt starts that job, the handler sends the wake. The owner checks the current job under the lock.
  A completion that beats the wake leaves the owner free to arm the next job's deadline or the idle alarm.

The doorbell, the completion interrupt and the owner run on the same core (`os_npu_queue_core`; the doorbell refuses
any other core), and each holds that core's interrupts masked while it touches the queue, so the gate and an in-place
ungate cannot interleave. No predicate over the ring is needed: an entry published while the device is gated starts
through the doorbell, which ungates it. A gate that falls between a publish and its doorbell costs one ungate and
changes no result.

The owner never ungates for a job. It resumes the device only for the stop (`power_stop`), so that the stop reaches
registers of a running clock. The producer sends the notification outside the masked supervisor call because
a task-level notification can unmask interrupts.

## Latency added

The first job after an idle period of at least 10 ms waits for the ungate; every other job waits for nothing.

- **Measured.** In the five gating rounds of the finite idle benchmark on port 3-3 (852 MHz, 800 mV), the time from
  the resume request to readiness was at most 25 µs, and at most 7.04 µs (169 ticks of the 24 MHz counter) in rounds
  4 and 5 (`1793595809517564687-116973a0`, `1793595893101543391-d845400a`). Those figures include waking the owner
  task, because the benchmark ungated in the owner.
- **Measured for the in-place ungate** (run `1796750409898487948-0df9bb0d`, port 3-3, 852 MHz and 800 mV, the EL0
  queue with 32 jobs after each gap). The ungate itself, from the doorbell's request to the quiet interrupt check,
  took at most 7 µs. The first job after a 20 ms gap took 16.88 µs at the median against 7.13 µs after a 5 ms gap,
  in which the clocks stay on, and 6.79 µs back to back: the gate adds 9.75 µs to that job. The prediction of 2 to
  7 µs missed. About 3 µs of the added latency occurs after ungate completes. The measurement does not resolve
  its cause.
- **Interrupt masking.** The ungate runs inside the doorbell's supervisor call, which already masks interrupts on the
  NPU core. The measured ungates extended the masked time by up to 7 µs. A busy unit can prolong the wait up to
  the resume deadline. The NPU core is core
  1 in the default OS images, inside the real-time bar on cores 1 to 7, and CPU0, the service core, in the latency
  images (`cmake/a733-os.cmake`, `SUNSTONE_LATENCY_NPU`).
- **Jobs in a busy stream.** The driver compares each timeout with the idle delay. Warm jobs with timeouts
  of 10 ms or longer need no owner wake. Board timing of the wake after resume remains open.

## Power saved

No figure exists, and none can be measured on these boards today. The PMIC provider reads no DCDC2 current or power
(only revision, enable and voltage-selector bytes), DCDC2 also feeds VDD-SYS, VDD-DRAM and other loads, and no
external meter can be attached. What the gate can save follows from what it stops:

- it removes the dynamic power of the NPU's internal clock tree and idle units in gaps longer than 10 ms;
- it keeps leakage of the powered domain, the running PLL_NPU and the shared rail, so it saves less than a domain
  power-down would;
- it saves nothing in gaps shorter than 10 ms, and the idle delay is a hysteresis setting, not a measured break-even.

The die temperature does not resolve the saving. In the run above the application held the idle NPU gated, then
with its clocks on, on, then gated, 3.2 s each, waking every 8 ms in every phase and running one job at each wake in
the clocks-on phases. The thermal window the OS records gives five sensors every 125 ms. One sensor code is 59 to
62 m°C (`drivers/thermal/a733_thermal.c`), and one row varies with a standard deviation of about 250 m°C. Over the
last 2.7 s of each phase the NPU sensor read 114 ± 55 m°C lower in the gated phases, but the two CPU sensors read
147 and 159 m°C lower as well: the die was still warming, by 0.7 °C over the 12.8 s and at a falling rate, which the
gated, on, on, gated order does not cancel. Relative to the CPU sensors the NPU sensor read 39 m°C higher in the
gated phases, inside the noise. No saving is claimed.

A measurement needs a current meter on the DCDC2 output or the board supply, with the control and gating images of
the benchmark run back to back. Until then the change is justified by the vendor enabling the same suspension by
default, at a measured cost of 9.75 µs on the first job after idle.

## Joined sequences, in-flight jobs and the final fence

- **No gate during a job.** The direct queue holds a job from its start until its completion is accepted, and the
  gate requires an empty queue. A joined sequence stays active across every LINK. The builder removes
  intermediate completion events, leaving no idle window between parts.
- **The final fence.** A fence completes only in the completion interrupt, after the event word reads 1 and every
  unit reads idle (`complete()`), so a sequence's fence completes after its last part's writes, as without gating.
  An interrupt that arrives while the device is gated, or with no job queued, is retained as a fault without any
  register access; it never completes or drops a fence.
- **Timeouts.** The driver records the start after the ungate and before programming the fetch.
  If the interrupt never arrives, the owner fails the direct queue at expiry and wakes the NPU client.
  The client fails the public ring and wakes its waiter. The buffers remain device-owned.
- **Dependent jobs.** A job submitted with a dependency fence starts from the completion interrupt of its
  predecessor, when the device is running; it never ungates.
- **Registration.** Building a joined sequence writes command memory and registers it with the direct queue before
  the first job. It accesses no NPU register, so the gate state does not matter to it.

## Close, failure return and the ROM

Every path that ends the NPU lifetime ungates first, so the NPU is never left gated and the ROM never runs with the
NPU clocks stopped (shared-SRAM access while gated is unqualified):

- **CLOSE.** `npu_runtime_queue_return` stops the owner, which ungates before it parks; the close then runs as
  today.
- **Failure return with the queue open.** The OS NPU client fails the ring (`os_npu_queue_sdk_fail`) on a thermal
  stop, a failed application or a retained fault, and then ungates in place under the queue lock. A failed ungate
  retains the queue and the failure return reports it, as for any retained NPU fault. The runner's NPU records at
  the return are copies of image memory and read no NPU register.

## Construction

1. `apps/os/npu-queue.c`, after the claim: `npu_runtime_queue_power_start` with `a733_npu_idle_part`, gating
   enabled, non-strict budget, priority 3 (the OS NPU client's) on the NPU core, and the GIC query of the NPU
   interrupt (`npu_application_irq_quiet`). No producer waits for the owner, so its priority only decides how soon
   it gates when a producer at a higher priority keeps the core busy.
2. `drivers/npu/npu_runtime_queue.c`: `start()` ungates in place when gated (`ungate_here`), and retains the queue
   if an interrupt is pending after the ungate. The owner arms no alarm while gated.
3. The stop path: `os_npu_queue_sdk_fail` calls `npu_runtime_queue_ungate` after it fails the ring, so a thermal
   stop or a failing application leaves the clocks running.
4. The owner registers a deadline slot, so the npu row of `OS_START_ROWS` (`apps/os/os-services.h`) counts four
   registering tasks, and `checks/deadline-owners.py` attributes the owner, which the ring's open reaches through a
   function pointer, to that row.
5. The queue's close records the gates, the ungates and the longest ungate in the NPU registration record that the
   runner copies after the return (`npu_register` in `apps/os/cpu-return-host.py`).

## Checks and board qualification

- **Host.** `checks/npu-idle-queue.py` compiles the whole queue driver on the host, with only its system-register
  reads and barriers replaced. Each case also runs against a source mutation:
  - the first job after a gated gap requests an owner wake before completion (mutation: `start()`
    refuses a gated device);
  - no gate while a job is in flight, a joined sequence being one job (mutation: the idle test ignores the queue);
  - an interrupt while gated completes no fence and retains the queue (mutation: the interrupt handler drops the
    gated test);
  - the stop path's ungate runs the clocks (mutation: it returns without ungating);
  - an interrupt pending after the ungate retains the queue before the doorbell (mutation: the quiet check is
    ignored);
  - an idle deadline retains the submitted job and leaves both doorbell words untouched (mutation: the idle
    check is bypassed).
  - a missing interrupt after resume retains the job at its 95 ms timeout, between busy alarms.

  `checks/npu-idle.py` models busy units becoming idle within the deadline, and a busy unit that runs out of time
  in each budget mode.

  A publish that races the gate is either case: the producer's doorbell and the owner's gate both run under the
  local interrupt mask of the NPU core, so the job either starts gated and ungates (first case) or is in flight
  when the owner looks (second case).
- **Board.** Run `1796750409898487948-0df9bb0d` (port 3-3, 852 MHz and 800 mV): outputs equal the reference, the
  queue closed and the board returned to the ROM; 34 gates and 34 ungates (32 gaps of 20 ms and two gated thermal
  phases), none in the 5 ms gaps; the longest ungate 7 µs. The added latency of 9.75 µs missed the prediction of 2
  to 7 µs, and the thermal comparison does not resolve a saving ("Power saved"). The image under test counted
  16 deadline slots; the npu row's fourth slot was added after the run. The same image built from main gated as
  qualified (`1796895505999593045-3607f364`, port 3-1: 34 gates, 9.79 µs added).
- **Joined image.** Run `1796896511913674791-f6838835` (port 3-3): all three 20 ms gaps of the joined npu-graphs
  image were gated (3 gates, 3 ungates), before the sweep, after it and before the first joined job, whose outputs
  match. A gap must be idle for its full length: `ss_wait_until` may return early on a wake hint, and the OS keeps a
  wake of the main task that arrives outside a wait and ends its next wait at once (`apps/os/application.c`,
  `main_wake_pending`). The image's gaps therefore wait until the counter reaches their end; two earlier runs that
  waited once had no idle time in their first gap.
