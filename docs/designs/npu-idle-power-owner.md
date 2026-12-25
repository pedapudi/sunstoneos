# Gate the NPU clocks of the OS service when its queue is idle

When the resident Neural Processing Unit (NPU) queue has no work for 10 ms, the
OS service gates the NPU's internal clocks. Opening the resident queue starts
the idle power owner task, and the next job submission ungates the clocks in
place before ringing the hardware doorbell. Both gating and ungating run under
the queue's local interrupt mask on the NPU interrupt core.

## What changes and what stays on

Idle clock gating stops only the clocks inside the NPU block by writing two
registers in the NPU Memory-Mapped I/O (MMIO) window at `0x03600000`. It makes
no change to power domains, voltage rails, Phase-Locked Loops (PLLs), Clock
Control Unit (CCU) gates, resets, frequency, or page tables.

| Resource | State while gated | Reason |
| --- | --- | --- |
| NPU internal clocks (`+0x000` bit 0) | Stopped | Vendor internal clock suspension (`vip_drv_pm.c`) |
| PCK-600 domain 4 (`0x07064000`) | ON, unchanged | The boot ROM uses shared SRAM (`0x74000`–`0xf3fff`) for its stack and FEL scratch, and *A733 User Manual V1.00* section 2 requires NPU power while that SRAM is used ([power boundary](../npu.md#the-supported-npu-power-boundary-preserves-shared-sram)). Cycling domain 4 would also require a full millisecond-scale restart |
| AXP8191 DCDC2 (NPU VDD, shared with VDD-SYS and VDD-DRAM) | ON at 800 mV | Shared supply marked `boot-on` and `always-on` in the vendor board device tree (`sun60i-a733-orangepi-zero3w.dts:2123-2131,2931-2933`) |
| `PLL_NPU` at 852 MHz, NPU CCU gates and resets | Running, unchanged | Relocking `PLL_NPU` and rerunning startup would turn a microsecond resume into a millisecond startup |
| Page tables, mappings, slots, joined sequences, ring | Unchanged | Clock gating touches no memory |

## Register sequence

The sequence matches the silicon branch of pinned VIPLite 2
`vip_drv_pm.c:142-220` (SHA-256
`f92cc17a7bf5b9fa40a2991dbf9e511eb4b0cddcf09829f2b047bfe4cf141d35`, enabled by
`inc/vip_lite_config.h:161-163,470-475`). The part descriptor
`a733_npu_idle_part` in [`include/a733_npu_idle.h`](../../include/a733_npu_idle.h)
supplies the offsets, bitmasks, and time budgets (`delay_us = 10000`,
`resume_us = 100`, `hard_us = 1000`) for
[`drivers/npu/npu_idle.c`](../../drivers/npu/npu_idle.c).

| Transition | Register operations |
| --- | --- |
| Gate (`npu_idle_gate`) | Read `+0x000` and `+0x10c`, verify full idle (`0x7fffffff`) at `+0x004`, preserve the scaler field in `+0x000` bits 8:2 (`0x100`), write `+0x000` with bit 0 (gate) and bit 9 (reload pulse) set, then clear bit 9. Wait at least 1 µs. Read no NPU register afterward |
| Ungate (`npu_idle_resume`) | Read `+0x000` (the only register accessible while gated), write `+0x000` with bit 0 clear and bit 9 set, then clear bit 9. Wait at least 1 µs, re-read `+0x000`, and retain the queue if bit 0 stays set. Read `+0x10c`, pulse bit 0 high then low (preserving scaler bits 7:1 at `0x80`), and re-read `+0x000`, `+0x10c`, and `+0x004` |

Every write ends with a full Data Synchronization Barrier (`DSB`). After the
shader pulse, `npu_idle_resume` requires full idle (`0x7fffffff` at `+0x004`,
matching `vipdrv_hw_wait_idle` in `vip_drv_hardware.c:1045-1076`). If the first
read reports a busy unit, `npu_idle_resume` polls `+0x004` until all units go
idle or the remaining 100 µs `resume_us` budget expires. Busy-unit timeout,
MMIO failure, or settle timeout retains the queue and records the failing
offset, observed value, and expected mask. Unexpected scaler bits are logged as
deviations without faulting. Destructive event register `+0x010` belongs
solely to the completion path.

## When the NPU gates and ungates

- **Gate.** The power owner runs on the NPU interrupt core. It waits for a
  10 ms quiet interval. Under the queue lock it checks that all submissions
  completed, the unit is idle, the lifetime window is open and interrupt 97
  is neither pending nor active. It gates the clocks and sleeps until needed.
- **In-place ungate.** Whenever a job starts while gated, `start()` in
  [`drivers/npu/npu_runtime_queue.c`](../../drivers/npu/npu_runtime_queue.c)
  runs `npu_idle_resume` inside the doorbell supervisor call (`svc #120`),
  queries the GIC once (retaining the queue as `RESUME_IRQ` if an interrupt is
  pending), and writes the command address and fetch word.
- **Job timeout.** With local timers, the resident queue arms a one-shot
  alarm on the interrupt core when a job starts. An earlier alarm can serve
  several successive jobs. It checks the current head under the interrupt
  mask and rearms if the new job has time left. A missed interrupt can
  therefore fail the job even if a higher-priority task keeps the idle
  owner off the CPU. The [linked test](../../checks/npu-idle-queue-qemu.c)
  exercises that case in QEMU. It remains unverified on the board.
- **Owner rearm.** The producer wakes the idle owner after a resume, outside
  the masked supervisor call. A FreeRTOS notification can unmask interrupts.
  Without a device alarm the owner also tracks the job deadline. A short job
  started by the completion handler can wake it before its next idle check.

Because the doorbell, completion interrupt, and power owner all execute on the
same core (`os_npu_queue_core`) and mask local interrupts while touching the
queue, gating and in-place ungating cannot interleave. The power owner itself
ungates only during shutdown (`power_stop`) so controller `CLOSE` sees running
clocks.

## Latency added

Only the first job after an idle gap of at least 10 ms pays the ungate latency.

- **Owner-woken benchmark baseline (port 3-3, 852 MHz, 800 mV).** Across five
  gating rounds, resume took at most 25 µs overall and at most 7.04 µs
  (169 ticks at 24 MHz) in rounds 4 and 5
  (`1793595809517564687-116973a0`, `1793595893101543391-d845400a`).
- **In-place ungate in the resident queue (port 3-3 and port 3-1, 852 MHz,
  800 mV).** In `1796750409898487948-0df9bb0d` (port 3-3) and
  `1796895505999593045-3607f364` (port 3-1), the ungate register sequence
  through the quiet-IRQ check took at most 7 µs. On port 3-3, the first job
  after a 20 ms gap took 16.88 µs median versus 7.13 µs after a 5 ms gap (no
  gate) and 6.79 µs back-to-back, adding 9.75 µs (9.79 µs on port 3-1). About
  3 µs of the added time occurs after ungate finishes, with its exact hardware
  cause unresolved.
- **Interrupt-masking window.** In-place ungate runs with interrupts masked on
  the NPU core (core 1 in default OS images, or CPU0 in `SUNSTONE_LATENCY_NPU`
  builds in [`cmake/a733-os.cmake`](../../cmake/a733-os.cmake)), extending
  masked time by up to 7 µs normally and up to the 100 µs resume budget if a
  unit stays busy.
- **Warm stream overhead.** Warm jobs with timeouts of 10 ms or longer require
  no power-owner wake.

## Electrical power savings remain unmeasured

No electrical power saving has been measured on the current boards. The Power
Management Integrated Circuit (PMIC) exposes no current or power telemetry for
DCDC2, DCDC2 feeds multiple SoC and DRAM rails, and no external meter is
attached. Stopping the NPU's internal clock tree removes dynamic switching
power in idle gaps above 10 ms while leaving static leakage in domain 4,
`PLL_NPU`, and DCDC2 unchanged. The 10 ms delay is a hysteresis threshold,
chosen without a measured break-even duration.

On-die thermal sensors do not resolve the saving. In a 12.8 s alternating
gated/on/on/gated trial (`1796750409898487948-0df9bb0d`), NPU sensor readings
(step size 59–62 m°C, per-row noise about 250 m°C) read 114 ± 55 m°C lower in
gated phases, while both CPU sensors also dropped 147 and 159 m°C because of
underlying die warm-up drift. Relative to the CPU sensors, the NPU read 39 m°C
higher in gated phases, well inside sensor noise. No power saving is claimed
until measured with an external current meter.

<a id="joined-sequences-in-flight-jobs-and-the-final-fence"></a>

## Joined sequences, timeouts, close, and failure return

- **Joined sequences and dependent jobs.** Because a joined sequence runs as a
  single direct-queue job across all `LINK` commands with no intermediate
  completion event, the NPU cannot gate mid-sequence. Dependent jobs chained
  from the predecessor's completion ISR run while clocks are already on.
  Sequence registration writes command memory without touching NPU registers.
- **Unexpected interrupts and timeouts.** An interrupt arriving while gated or
  with no job active retains the queue without reading `+0x010` or completing a
  fence. Job start time is recorded after ungate and before writing the fetch
  register. On expiry the [queue](../../drivers/npu/npu_runtime_queue.c)
  records failure and wakes the client. The failed job retains its DMA
  buffers because a timeout cannot establish that device access has stopped.
- **Close and failure return.** Because shared-SRAM access while NPU clocks are
  gated is unqualified, every shutdown path ungates first. On normal `CLOSE`,
  `npu_runtime_queue_return` stops the power owner, which ungates before
  parking. On thermal stop, application failure, or retained fault,
  `os_npu_queue_sdk_fail` calls `npu_runtime_queue_ungate` under the queue
  lock. A failed ungate retains the queue and is reported in the failure
  record.

## OS wiring

1. After claiming the direct queue, [`apps/os/npu-queue.c`](../../apps/os/npu-queue.c)
   calls `npu_runtime_queue_power_start` with `a733_npu_idle_part`, gating
   enabled, non-strict resume budget, priority 3 on the NPU core, and GIC query
   `npu_application_irq_quiet`.
2. [`drivers/npu/npu_runtime_queue.c`](../../drivers/npu/npu_runtime_queue.c)
   ungates in place inside `start()` and retains on any pending post-ungate
   interrupt.
3. `os_npu_queue_sdk_fail` calls `npu_runtime_queue_ungate` after failing the
   ring.
4. The power owner registers a compare-timer deadline slot, making four
   registering tasks in the `npu` row of `OS_START_ROWS`
   (`apps/os/os-services.h`, verified by `checks/deadline-owners.py`).
5. Queue close copies gate counts, ungate counts, and maximum ungate duration
   into `npu_register` (`apps/os/cpu-return-host.py`).

## Checks and board evidence

- **Host checks.** [`checks/npu-idle-queue.py`](../../checks/npu-idle-queue.py)
  compiles `npu_runtime_queue.c`, `npu_idle.c`, and `npu_queue.c` on the host
  and runs both positive tests and source-mutation tests covering doorbell
  ungate and wake rearm, no gating during in-flight or joined jobs, retaining
  an interrupt received while gated, stop-path ungating, `RESUME_IRQ` retention,
  busy-unit resume timeout, late full idle at job expiry, and a 95 ms missing-IRQ
  timeout after resume. [`checks/npu-idle.py`](../../checks/npu-idle.py) tests
  delayed MMIO busy-to-idle recovery and strict versus non-strict resume
  budgets.
- **Board runs.** Runs `1796750409898487948-0df9bb0d` (port 3-3) and
  `1796895505999593045-3607f364` (port 3-1) verified 34 gates and 34 ungates
  across 20 ms idle gaps, zero gates in 5 ms gaps, 7 µs maximum ungate time,
  and exact outputs. Run `1796896511913674791-f6838835` (port 3-3) verified
  three gates and three ungates across 20 ms idle gaps around joined jobs with
  exact outputs. Because `ss_wait_until` can return early on a pending wake
  hint, idle-gap tests loop until the counter passes the target timestamp.
