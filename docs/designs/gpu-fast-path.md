# GPU jobs execute in the caller and complete through interrupts

The [GPU queue](../../include/gpu_queue.h) runs in the caller and signals
completion through interrupts. The [board benchmark](../../apps/gpu-fast/README.md)
covers serial submissions, a depth-four pipeline, chains of eight and 64
dispatches, and reverse collection of eight vector outputs. See the
[driver](../../drivers/gpu/pvr_compute_queue.c) and [queue API](../../drivers/gpu/gpu_queue.c).

This design assumes familiarity with FreeRTOS tasks, device drivers and shared memory. A fence is the monotonically increasing firmware timeline value written after a job finishes. A client command buffer (CCCB) carries compute and timeline commands, and the shared kernel command buffer (KCCB) carries their KICK command.

A job is submitted by the calling task, which writes the CCCB commands and publishes the KICK. The completion interrupt notifies the waiting task directly, so no service-task hop or tick poll sits between a caller and its fence. Explicit caller wait timeouts keep their public meaning, and completion never depends on those timeouts expiring.

## Firmware contract

The pinned reference is the Orange Pi kernel revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, under [`bsp/drivers/gpu/imagination`](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination). The source records and SHA-256 values are in [GPU sources](../gpu.md), and the cache is `sources/gpu/board-2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/imagination/` under `~/.cache/sunstoneos/`. This code adapts the MIT-licensed host interface; the firmware runs on the GPU's MIPS processor with its retained license.

| Contract | Reference |
| --- | --- |
| Compute command followed by UPDATE, command IDs 205 and 213 | `pvr_queue.c:697–705`; `pvr_rogue_fwif.h:1532,1564–1579` |
| A KICK identifies a context, new client write cursor and wrap mask | `pvr_cccb.c:198–209`; `pvr_rogue_fwif.h:871–880` |
| One unused KCCB slot and serialized command publication before the doorbell | `pvr_ccb.c:194–204,243–283` |
| Clear the MIPS interrupt before acquiring timelines, then recheck pending status | `pvr_device.c:275–283`; `pvr_fw_mips.c:176–186` |
| Firmware priorities low, normal and high, encoded 0, 1 and 2 | `pvr_context.h:23–27`; `pvr_queue.c:1071–1072` |

UPDATE has no interrupt-request field. The reference handler scans active timelines after ordinary completion interrupts, and hardware must confirm that the firmware interrupts reliably for the submitted jobs; a missing interrupt requires recovery. The sources give no bounded compute-preemption guarantee.

## Ownership and bounded work

- The context keeps its GPU mappings, program and firmware objects for its lifetime. Each retained slot keeps independent PDS, CDM and argument storage until the caller collects the fence. CREATE sizes the backing from the caller’s declared outstanding job count.
- Submissions serialize the CCCB and the shared KCCB with the context lock that service control uses. The uncontended path takes one CAS; lock contention sleeps on `lock_waiter` and wakes on `pvr_compute_fast_unlock`, so callers see `GPU_QUEUE_BUSY` only for real queue-full, conflict or ring-space backpressure. The service worker's deadline scan (`wait_deadline` and `pvr_compute_fast_poll`) locates the earliest uncompleted job at `entry[completed % capacity]` in O(1), independent of ring capacity. READY admits the retained uncached KCCB regions and the doorbell register once. Job publication uses aligned stores and orders command bytes, the write offset and the doorbell. A stale firmware read cursor can yield BUSY, and an impossible advance latches the offending values for recovery.
- A batch stages up to the context's declared slot capacity (disjoint in GPU-writable ranges) and chains slots `0..N-2` into one hardware CDM control stream via `CDMCTRL_STREAM_LINK`, leaving a single fence kernel and `CDMCTRL_STREAM_TERMINATE` on slot `N-1`. The entire batch uses one pre-built 96-byte firmware compute command (with `PREVENT_ALL_OVERLAP` set only when the program uses barriers) and one 8-byte timeline UPDATE carrying the final serial — 184 bytes in the CCCB and one KICK for 1, 8, or 64 dispatches. A full KCCB discards the unpublished prefix; an uncertain doorbell retains every staged fence for recovery.
- A job owns its output ranges until collection. The driver checks the staged batch and uncollected jobs for overlap, including jobs in other contexts. In an empty queue, staging eight disjoint jobs examines 28 earlier slots regardless of queue capacity. Collecting fences out of order can leave holes and extend a search to the full ring.
- Fences stay context-bound, and collection can select a fence or take the oldest record. The benchmark records the public priority codes 0, 1 and 2 for normal, low and high. The queue translates these to firmware values 1, 0 and 2.
- Application tasks run at EL1t, as every task of an OS image does ([app-abi.md](app-abi.md#applications-call-the-os-through-plain-functions)), and `pvr_gpu_call` is a plain call of the GPU dispatcher on the same task stack. The fixed supervisor-call gateway that once entered EL1t from EL0 tasks is deleted: since applications run at EL1 it only refused them. IRQs and task preemption stay enabled, and the dispatcher verifies the admitted caller and that the argument is mapped (the kernel's tables keep task memory readable and writable at EL0, [memory-protection.md](../memory-protection.md)).
- The interrupt handler acknowledges the device before it reads the uncached timeline, publishes the completed sequence and notifies admitted clients whose fences have passed. It performs no cache maintenance, event draining, ring scan, allocation or waiting. Interrupts that arrive after the timeline snapshot remain pending. Firmware events and failures wake the service task for bounded slow-path handling.
- Wait registration is publish, recheck, block: a completion between registration and blocking leaves a task notification pending, and an interrupt before registration is caught by the recheck. When the notification wakes a task whose waiter flag is already zero and whose fence has passed, the caller skips the redundant critical-section clear. Output cache acquisition runs in the collecting caller after its fence. Notification index 1 belongs to GPU waits, and index 0 stays available to other task users.
- The service keeps startup, shutdown, thermal parking, recovery and cleanup. It seals direct admission before power changes and drains accepted fences before it releases device ownership. A watchdog deadline schedules failure handling only and never turns a missing fence into success. The slow watchdog checks CPU fence state once per tick and never acquires a firmware timeline to complete a job, so a missing completion interrupt faults at the job deadline and follows the isolation protocol. Failed isolation retains every slot and buffer. The GPU stays powered while accepted work exists, and idle power policy and voltage and clock transitions belong to the lifecycle owner.

## Recovery preserves timely completions and reports missed deadlines

The service checks the oldest unfinished job against its deadline. A collector can also detect a timeout when the interrupt handler recorded completion at or after the deadline. The first timeout identifies the job that triggered recovery.

During recovery the caller waits for the service to verify isolation. The worker then publishes the last serial covered by that proof and wakes clients. A caller may collect a timely result while the GPU restarts, once it acquires the output cache lines. The proof covers no new submissions.

Each late completion reports `GPU_QUEUE_HANG`, including every late fence in a batch that shared one timeline update. The job that triggered the timeout also reports `GPU_QUEUE_HANG` if it remains unfinished. Other unfinished jobs report `GPU_QUEUE_RESET`. The client can resubmit them after the context reopens. The driver never replays them.

The rule follows the Linux scheduler and the PowerVR driver of the board kernel (`linux-orangepi` at `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`):

- `drm_sched_stop()` takes the timed-out job as the bad job (`drivers/gpu/drm/scheduler/sched_main.c:438`), and `drm_sched_increase_karma()` marks that job's entity guilty once its count of timeouts passes the scheduler's hang limit (`:1183-1206`). A guilty entity's later jobs end with `-ECANCELED` (`sched_entity.c:478-480`).
- `drm_sched_resubmit_jobs()` is deprecated because replaying jobs after a reset conflicts with fence and memory-management rules (`sched_main.c:559-575`).
- After a hard reset, `pvr_queue_start()` marks every context that still had unfinished jobs as faulty (`bsp/drivers/gpu/imagination/pvr_queue.c:790-815`), and `pvr_queue_job_init()` then refuses that context's submissions with `-EIO` (`:1120-1121`). The same function writes the timeline so that pending fences signal, without an error.

SunstoneOS differs from the PowerVR driver in two respects. Jobs lost to the reset report `GPU_QUEUE_RESET` instead of signalling as complete. The context stays usable after it reopens, because its jobs carry no state between submissions.

A recovered hang is recorded in breadcrumbs, and the recovery stop breadcrumb carries the guilty serial. A recovery that cannot start fails the service, which writes the board failure record.

The [recovery qualification image](../../apps/gpu-lifecycle/README.md)
withholds completions and wakes the worker on the peer's submission. If
the firmware timeline still precedes the peer's serial, the worker injects
the owner's timeout. Otherwise it waits for the ordinary deadline.
Two additional reads of the uncached timeline can detect a peer UPDATE
that becomes visible after admission closes. Neither read completes a job.
The worker still requires the [idle, reset and isolation checks](gpu-recovery-reset-readback.md)
before returning either record.

The [two-core FreeRTOS model](../../checks/gpu-queue.py) releases both
output writes during the idle checks. With external reads still pending
at the stop deadline, both clients retain outstanding jobs and further
submissions fail. The service leaves the mappings and buffers in place
without asserting reset or starting power-off. With the reads drained,
the clients receive HANG and RESET. A separate case suppresses the peer
UPDATE so the CPU's timeline initialization on restart must leave the
diagnostic flag clear. These cases model the firmware and registers.
[Physical recovery evidence](../status/gpu.md) covers finite jobs.

## Mapping and cache

Mappings and the initial MMU invalidation happen once at context creation. Per-job maintenance covers declared write-back dirty input ranges and acquired write-back output ranges, and CPU output translations stay read-only. Bindings with `sync_bytes == 0` and leases mapped non-cacheable (`SS_ACCESS_UNCACHED`, MAIR `0x44`) perform no per-job CPU cache maintenance while retaining overlap checks. Multi-job write-back batches coalesce payload slot cleans across the contiguous ring span (one clean call, or two on ring wrap) before the KICK. Payloads default to write-back and reserve the 64-byte CDM guard region (`CDMCTRL_GUARD_SIZE_DEFAULT`) after the final slot's terminate word.

## Qualified figures

Port 3-1 ran the [queue benchmark](../../apps/gpu-fast/README.md) at normal
priority with write-back mappings. The timing samples use a vector shader
with zero elements and inline arguments. All 10,000 serial jobs reported
an interrupt and wake. [GPU evidence](../evidence/gpu.jsonl) ·
`1797898471624297720-2aded398`

| Measurement | Median | p99 | Maximum |
| --- | --- | --- | --- |
| Serial round trip | 103.667 µs | 109.167 µs | 111.500 µs |
| Submission | 3.542 µs | 4.250 µs | 4.625 µs |
| Submission return to interrupt | 94.875 µs | 100.208 µs | 102.667 µs |
| Interrupt entry to notification return | 4.083 µs | 4.500 µs | 4.708 µs |
| Interrupt entry to wait return | 5.167 µs | 5.583 µs | 5.792 µs |

The depth-four pipeline delivered 9,611 jobs/s. Batching amortizes the
firmware task cost. Eight dispatches per KICK averaged 13.058 µs each,
including 0.851 µs of submission time. At 64 per KICK, the averages
were 3.359 µs and 0.716 µs respectively. The separate correctness check
used eight jobs writing 65 words each. It verified all 520 words.

Separate experiments isolate other parts of the cost.

| Figure | Value | Record |
| --- | --- | --- |
| Firmware intervals with clock gating disabled: KICK to job start (idle, warm), job start to end | 36.4 and 44.6 µs, 61.6 µs; unchanged from clock gating enabled and from high priority | `1797014866560074186-57edbfcc` |
| Share of aggregate job time inside device scheduling and shader execution; time in 154 reference jobs | 94.6%; 339.188 ms | `1793561022387122671-06be5388`, `1793560651607761780-3cb221f5` |
| Uncached against write-back payloads | saves 0.208 µs at the median, no tail gain | `1793564171325300569-9135052d` |

The measured time includes firmware scheduling, shader execution and fence
completion. The zero-element dispatch still launches a shader. Its elapsed
time cannot establish a lower bound for firmware alone.

## Limitations and open work

- The depth-four pipeline falls short of 10,000 jobs/s. The serial p99 of 109.167 µs exceeds the 50 µs target. The submit and IRQ samples measure elapsed time and contain scheduling delays.
- The fixed GPU loops have bounded operation counts, but FreeRTOS's shared notification and scheduler locks need a bounded contention proof. The CPU timing record on `work/latency-1101` (`docs/status/latency.md`) records long waits on those locks and does not identify the origin of this run's tail samples.
- Idle timeout and hysteresis remain an integration requirement for the lifecycle owner.
- Host checks model delayed firmware reads, timeline writes and interrupts (coalescing, an interrupt during waiter registration, ring wrap and full, multiple clients, timeouts, retained failures) and reject a service hop or tick poll in submission and completion. Host timings do not establish board latency or speedup.
- The cursor and firmware timestamps divide the direct-path device interval into command intake, start of the client stream and device execution. The cause inside the command intake interval and recognition time against the 154-job reference remain open.

## Measure the firmware dispatch interval

Firmware consumes a kernel command circular buffer (KCCB) KICK that supplies a
context and client buffer write cursor. The data master reads the client stream,
where PRE and POST timestamp commands bracket the CDM command. On this firmware
PRE has the task bit and POST has it cleared
(`pvr_rogue_fwif.h:871–880,1523–1543` in the pinned open interface). Coherent
observation of the kernel read cursor identifies consumption of the KICK. It
can follow client processing, so the decoder reports PRE minus cursor
observation with a sign. The cursor bracket starts before KCCB publication,
which precedes the doorbell, and narrows when the host observes the old
cursor again.

The same interface defines firmware IDLE as waiting for a host handshake and
the active-power-management delay as time before signalling IDLE
(`pvr_rogue_fwif.h:105–110,1673–1684`). SunstoneOS configures both
`active_pm_latency_ms` fields (`PVR_FW_SYSTEM_INIT + 348` and
`PVR_FW_RUNTIME_CONFIG + 0`) to 10 ms by default (`PVR_FW_DEFAULT_APM_LATENCY_MS`,
selectable via `SUNSTONE_GPU_APM_LATENCY_MS`, matching the vendor A733
`SYS_RGX_ACTIVE_POWER_LATENCY_MS`), keeping `sysdata.pow_state` at
`ROGUE_FWIF_POW_ON` across short idle gaps while hardware auto clock gating of
CDM and USC remains governed by `PVR_FW_CONFIG_DISABLE_CLKGATING` (`BIT(8)` of
`PVR_FW_SYSTEM_DATA + 0`, selectable via `SUNSTONE_GPU_FW_CONFIG_FLAGS`). The
native owner retires power only after firmware acknowledgements and device
isolation, and drains all completed owed direct-queue entries during quiesce.
The ordinary MTS doorbell writes zero (`pvr_ccb.c:278–280` in the open driver,
`platform/a733/gpu_backend.c` in SunstoneOS).

The optional fast-timing image brackets staging and the MTS write with the CPU
counter for instrumented jobs. It puts PRE, CDM, POST and UPDATE in one KICK,
then observes the KCCB read cursor, the CCCB read cursor (`control + 4`), and
the completed timeline for at most 240 µs, alongside the caller's IRQ C-entry
and owner-wake counters. An acquire read of the submitted serial publishes both
halves of each 64-bit timestamp before inspection. Ordinary interrupt-based
completion continues independently of the observation loop. The owner holds the
transport lock and uses the retained uncached page and admitted registers. The
trace samples firmware power state and the SIDEKICK CDM and USC clocks
(`pvr_rogue_cr_defs.h:222–293`) without changing them. It uses the published
counter correlation (`platform/a733/gpu_memory.c:210–230`) and a hardware timer
read before and after the job. The decoder reports their clock alignment
difference and a range for the kick-to-PRE estimate. The counter observations
bound what this test can attribute to submission, KICK write, firmware KCCB and
CCCB intake, job execution (PRE to POST), timeline publication, interrupt entry
and owner wake.

| Count-zero job at 1008 MHz | Kick to observed KCCB consumption, median bounds | Kick to PRE, median | Observed KCCB consumption to PRE, median | PRE to POST, median |
| --- | ---: | ---: | ---: | ---: |
| Warm, one resident context | 27.083–28.750 µs | 42.646 µs | 14.754 µs | 61.714 µs |
| Same context after a 1.891 ms median idle gap | 21.333–22.000 µs | 36.722 µs | 15.021 µs | 61.714 µs |
| Alternating resident contexts | 29.666–30.292 µs | 44.929 µs | 14.762 µs | 62.222 µs |

The read cursor places most of the kick-to-PRE interval before command consumption. The firmware was IDLE and both sampled clocks were stopped before all 32 idle jobs. The idle comparison reduced the median kick-to-PRE interval by 5.924 µs, so idle wake does not explain the warm delay. Alternating contexts shifts the measured intake by a few microseconds, with an approximately 15 µs post-consumption interval in each case. The interface exposes cursor movement, firmware states and timestamps. It gives no visibility into a scheduler poll or other processing before cursor movement.

This diagnostic image has a 130.542 µs ordinary warm round trip and a 136.125 µs instrumented warm round trip. The preceding direct serial fixture measured 102.583 µs. The same-image controls support attribution within the diagnostic run. See [GPU evidence](../evidence/gpu.jsonl), entry `1796959219180315979-11ccdc10`.
