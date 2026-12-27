# GPU jobs execute in the caller and complete through interrupts

The [GPU queue](../../include/gpu_queue.h) submits compute jobs directly from
the calling task and wakes waiting callers from the GPU completion interrupt.
The [board benchmark](../../apps/gpu-fast/README.md) exercises serial
submissions, a depth-four pipeline, chains of eight and 64 dispatches, and
reverse-order collection of eight vector outputs. The implementation lives in
[pvr_compute_queue.c](../../drivers/gpu/pvr_compute_queue.c),
[pvr_compute_fast.h](../../include/pvr_compute_fast.h), and
[gpu_queue.c](../../drivers/gpu/gpu_queue.c).

This design assumes familiarity with FreeRTOS tasks, device drivers, and shared
memory. A fence is a monotonically increasing 32-bit firmware timeline value
written by the GPU after a job finishes. A client command circular buffer
(CCCB) carries compute and timeline commands for one context, and the shared
kernel command circular buffer (KCCB) carries the KICK command that tells
firmware to consume them.

The calling task writes the CCCB commands, publishes the KICK command, and
rings the hardware doorbell. The GPU completion interrupt acquires the hardware
timeline value and notifies waiting tasks directly, keeping the GPU service
task and tick polling off the submission and completion paths. Explicit caller
wait timeouts keep their public meaning, and job completion never depends on
those timeouts expiring.

## Firmware contract

The pinned reference is the Orange Pi kernel revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, under
[`bsp/drivers/gpu/imagination`](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination).
The source records and SHA-256 hashes are in [GPU sources](../gpu.md), and the
local cache path is
`sources/gpu/board-2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/imagination/` under
`~/.cache/sunstoneos/`. SunstoneOS adapts the MIT-licensed host interface. The
firmware binary runs on the GPU's embedded MIPS processor under its retained
license.

| Contract | Reference |
| --- | --- |
| Compute command followed by UPDATE, command IDs 205 and 213 | `pvr_queue.c:697–705`, `pvr_rogue_fwif.h:1532,1564–1579` |
| A KICK identifies a context, new client write cursor, and wrap mask | `pvr_cccb.c:198–209`, `pvr_rogue_fwif.h:871–880` |
| One unused KCCB slot and serialized command publication before the doorbell | `pvr_ccb.c:194–204,243–283` |
| Clear the MIPS interrupt before acquiring timelines, then recheck pending status | `pvr_device.c:275–283`, `pvr_fw_mips.c:176–186` |
| Firmware priorities low, normal, and high, encoded 0, 1, and 2 | `pvr_context.h:23–27`, `pvr_queue.c:1071–1072` |

The firmware `UPDATE` command has no interrupt-request field. The reference
interrupt handler scans active timelines after ordinary completion interrupts.
Board testing must confirm that firmware raises an interrupt reliably for
submitted jobs, because a missing interrupt triggers timeout recovery. The
vendor sources provide no bounded compute-preemption guarantee.

## Ownership and bounded work

- **Context lifetime and slot storage.** A compute context keeps its GPU memory
  mappings, compiled shader program, and firmware objects for its entire
  lifetime. Each retained slot holds independent Programmable Data Sequencer
  (PDS), Compute Data Master (CDM), and argument storage until the caller
  collects its fence. `CREATE` sizes that backing from the caller's declared
  outstanding job capacity.
- **Locking and O(1) deadline tracking.** Submissions serialize access to the
  CCCB and shared KCCB through the same context transport lock used by service
  control. An uncontended submission takes one compare-and-swap (CAS)
  operation. A contended caller sleeps on `lock_waiter` and wakes in
  `pvr_compute_fast_unlock`, so callers observe `GPU_QUEUE_BUSY` only for real
  queue-full, output-overlap, or command-ring backpressure. The service
  worker's deadline scan (`wait_deadline` and `pvr_compute_fast_poll`) locates
  the earliest unfinished job at `entry[completed % capacity]` in O(1) time,
  independent of ring capacity. Transitioning to `READY` admits the retained
  uncached KCCB regions and doorbell register once. Job publication uses
  aligned stores and memory barriers that order command bytes, the write
  offset, and the doorbell write. A lagging firmware read cursor returns
  `GPU_QUEUE_BUSY`, while an impossible cursor advance latches the offending
  values for recovery.
- **Batched CDM stream chaining.** A batch stages up to the context's declared
  slot capacity with disjoint GPU-writable ranges and chains slots `0..N-2`
  into one hardware CDM control stream through `CDMCTRL_STREAM_LINK`, leaving
  one fence kernel and `CDMCTRL_STREAM_TERMINATE` on slot `N-1`. The entire
  batch writes one pre-built 96-byte firmware compute command (setting
  `PREVENT_ALL_OVERLAP` only when the program declares barriers) and one 8-byte
  timeline `UPDATE` carrying the final serial. That equals 184 CCCB bytes and
  one KICK for 1, 8, or 64 dispatches. A full KCCB discards an unpublished
  prefix, while an uncertain doorbell write retains every staged fence for
  recovery.
- **Output range ownership.** A job owns its GPU-writable output ranges until
  collection. The driver checks both the staged batch and all uncollected jobs
  across all contexts for write-range overlaps. In an empty queue, staging
  eight disjoint jobs checks 28 earlier slots regardless of total ring
  capacity. Out-of-order collection can leave holes in the ring and extend an
  overlap scan across the full ring.
- **Fences and priority translation.** Fences stay bound to their creating
  context, and collection can either wait for a specific fence or take the
  oldest completed record. The public queue API encodes normal, low, and high
  priority as `0`, `1`, and `2`, which the driver translates to firmware values
  `1`, `0`, and `2`.
- **Direct EL1t calls.** Application tasks in a SunstoneOS image execute at
  Exception Level 1 using the thread stack pointer (EL1t), as specified in
  [app-abi.md](app-abi.md#applications-call-the-os-through-plain-functions).
  `pvr_gpu_call` invokes the GPU dispatcher as a plain function call on the
  caller's stack with interrupts (IRQs) and preemption enabled. The dispatcher
  verifies that the caller is admitted and that its argument memory is mapped
  under the kernel's EL0-accessible task page tables
  ([memory-protection.md](../memory-protection.md)).
- **Minimal interrupt handler.** The completion interrupt handler acknowledges
  the device interrupt before reading the uncached timeline, publishes the
  completed serial, and notifies every admitted client whose target fence has
  passed. The interrupt handler performs no cache maintenance, firmware event
  draining, ring scanning, allocation, or blocking. Interrupts raised after the
  timeline snapshot remain pending in hardware. Firmware events and faults wake
  the service worker task for bounded slow-path handling.
- **Wait registration and notification indices.** Wait registration follows the
  publish, recheck, and block protocol. A completion arriving between
  registration and blocking leaves a task notification pending, while a
  completion arriving before registration is caught by the recheck. When a
  woken caller finds its waiter flag already cleared and its fence satisfied,
  it skips the redundant critical-section disarm. Output cache invalidation
  runs in the collecting task after the fence passes. In integrated OS builds
  (`SUNSTONE_A733_OS`), `PVR_COMPUTE_FAST_NOTIFY` (`include/pvr_compute_fast.h`)
  maps to `SS_NOTIFY_DEADLINE` (FreeRTOS task notification index 2, shared with
  precise deadline timeouts), while standalone diagnostic builds without
  `SUNSTONE_A733_OS` use `SS_NOTIFY_REQUEST_WAIT` (index 1). Index 0 remains
  reserved for the application task's own uses (`include/sunstone_notify.h`).
- **Service ownership of lifecycle and faults.** The GPU service task owns
  startup, shutdown, thermal parking, recovery, and cleanup. Before any power
  transition, the service seals direct submission and drains every accepted
  fence. A watchdog deadline schedules failure recovery and never turns a
  missing fence into success. The watchdog checks CPU-visible fence state and
  never reads a firmware timeline to complete a job, so a missing completion
  interrupt faults at the job deadline and enters the isolation protocol. If
  isolation fails, every slot and buffer stays retained. The GPU remains
  powered while accepted work exists, and idle power policy plus voltage and
  frequency changes belong to the lifecycle owner.

## Recovery preserves timely completions and reports missed deadlines

The service worker checks the oldest unfinished job against its deadline.
The interrupt handler compares each timeline update with the earliest
deadline it covers. If the update arrives at or after that deadline, the
handler identifies the first late job and wakes the worker for recovery.
Recovery can start even if no caller has collected a result.

During recovery, callers wait for the service worker to complete hardware
isolation. Once isolation succeeds, the worker publishes `fault_through` for
all retained records and wakes waiting clients. A caller whose job completed
before its deadline may collect that result after acquiring its output cache
lines while the GPU restarts. The isolation proof covers only jobs submitted
before recovery began.

Every late completion reports `GPU_QUEUE_HANG`, including every fence in a
multi-dispatch batch that shared one late timeline update. The guilty job that
triggered recovery also reports `GPU_QUEUE_HANG` if it never finished. Other
unfinished jobs in flight report `GPU_QUEUE_RESET`. Clients may resubmit reset
jobs after the context reopens, because the driver never replays jobs
automatically.

This policy matches the Linux DRM scheduler and the PowerVR driver in the
pinned board kernel (`linux-orangepi` at
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`).

- `drm_sched_stop()` selects the timed-out job as the bad job
  (`drivers/gpu/drm/scheduler/sched_main.c:438`), and
  `drm_sched_increase_karma()` marks its entity guilty once its timeout count
  exceeds the hang limit (`:1183-1206`). Later jobs from a guilty entity fail
  with `-ECANCELED` (`sched_entity.c:478-480`).
- `drm_sched_resubmit_jobs()` is deprecated because replaying jobs after a
  hardware reset conflicts with fence and memory-management guarantees
  (`sched_main.c:559-575`).
- After a hard reset, `pvr_queue_start()` marks every context that still had
  unfinished jobs as faulty (`bsp/drivers/gpu/imagination/pvr_queue.c:790-815`),
  and `pvr_queue_job_init()` refuses later submissions from that context with
  `-EIO` (`:1120-1121`). That driver writes the timeline so pending fences
  signal without an error code.

SunstoneOS diverges from the Linux PowerVR driver in two ways. First, jobs lost
to a reset report `GPU_QUEUE_RESET` explicitly so callers distinguish reset
work from completed outputs. Second, the compute context stays usable after it
reopens because its raw compute jobs carry no persistent hardware state across
submissions.

Every recovered hang is recorded in Real-Time Clock (RTC) breadcrumbs, with the
recovery stop breadcrumb carrying the guilty serial. A recovery that fails to
start transitions the service to faulted and writes the board failure record.

The [recovery qualification image](../../apps/gpu-lifecycle/README.md) withholds
completion delivery and wakes the worker when a peer submits work. If the
firmware timeline still precedes the peer's serial, the worker injects a
timeout on the owner's job. Otherwise it waits for the normal deadline. Two
extra reads of the uncached timeline check whether a peer `UPDATE` became
visible after admission closed, without completing either job. The worker still
completes the [idle, reset, and isolation checks](gpu-recovery-reset-readback.md)
before returning either record.

The [two-core FreeRTOS host model](../../checks/gpu-queue.py) tests both
outcomes under modeled firmware and registers. When modeled external reads
remain pending at the stop deadline, both clients keep their outstanding jobs,
further submissions fail, and the service leaves mappings and buffers intact
without asserting reset or powering off. When modeled external reads drain, the
owner receives `GPU_QUEUE_HANG` and the peer receives `GPU_QUEUE_RESET`. A
separate host case suppresses the peer `UPDATE` to confirm that CPU timeline
re-initialization on restart leaves the diagnostic flag clear.
[Physical recovery evidence](../status/gpu.md) covers finite board jobs.

## Mapping and cache

GPU Memory Management Unit (MMU) page tables and the initial MMU invalidation
occur once at context creation. Per-job CPU cache maintenance covers only
declared write-back dirty input ranges and acquired write-back output ranges,
while CPU translations of GPU output buffers stay read-only to prevent
accidental dirty lines. Bindings with `sync_bytes == 0` and leases mapped
non-cacheable (`SS_ACCESS_UNCACHED`, Memory Attribute Indirection Register
(MAIR) `0x44`) skip CPU cache maintenance while retaining write-range overlap
checks. Multi-job write-back batches coalesce payload slot cleans across the
contiguous ring span (one clean call, or two across ring wrap) before writing
the KICK. Payload rings default to write-back memory and reserve the 64-byte
CDM guard region (`CDMCTRL_GUARD_SIZE_DEFAULT`) after the final slot's
terminate word.

## Qualified figures

Port 3-1 ran the [queue benchmark](../../apps/gpu-fast/README.md) at normal
priority with write-back mappings. The timing samples use a vector shader with
zero elements and inline arguments. All 10,000 serial jobs recorded an
interrupt and wake (`1797898471624297720-2aded398` in
[GPU evidence](../evidence/gpu.jsonl)).

| Measurement | Median | p99 | Maximum |
| --- | --- | --- | --- |
| Serial round trip | 103.667 µs | 109.167 µs | 111.500 µs |
| Submission | 3.542 µs | 4.250 µs | 4.625 µs |
| Submission return to interrupt | 94.875 µs | 100.208 µs | 102.667 µs |
| Interrupt entry to notification return | 4.083 µs | 4.500 µs | 4.708 µs |
| Interrupt entry to wait return | 5.167 µs | 5.583 µs | 5.792 µs |

The depth-four pipeline delivered 9,611 jobs/s. Batching amortizes the fixed
firmware task overhead. Eight dispatches per KICK averaged 13.058 µs each,
including 0.851 µs of submission time. Sixty-four dispatches per KICK averaged
3.359 µs each, including 0.716 µs of submission time. A separate correctness
check in the same run submitted eight jobs writing 65 words each and verified
all 520 output words in reverse collection order.

Separate board runs isolate additional cost components.

| Figure | Value | Record |
| --- | --- | --- |
| Firmware intervals with clock gating disabled (KICK to job start idle and warm, job start to end) | 36.4 µs and 44.6 µs, 61.6 µs (unchanged from clock gating enabled and from high priority) | `1797014866560074186-57edbfcc` |
| Share of aggregate job time inside device scheduling and shader execution, and time across 154 reference jobs | 94.6%, 339.188 ms | `1793561022387122671-06be5388`, `1793560651607761780-3cb221f5` |
| Uncached payloads compared with write-back payloads | 0.208 µs lower median, no tail gain | `1793564171325300569-9135052d` |

Each measured interval includes firmware scheduling, shader launch, and fence
completion. Because even a zero-element dispatch launches a shader, its elapsed
time cannot establish a lower bound for firmware overhead alone.

## Limitations and open work

- **Throughput and latency targets.** The depth-four pipeline reaches 9,611
  jobs/s against the 10,000 jobs/s target, and the serial 99th-percentile (p99)
  latency of 109.167 µs exceeds the 50 µs target. Submission and interrupt
  samples measure elapsed wall time and include scheduler delays.
- **Scheduler lock contention.** The GPU driver loops have bounded iteration
  counts, while FreeRTOS's shared notification and scheduler locks still lack a
  bounded contention proof. The CPU latency record on `work/latency-1101`
  (`docs/status/latency.md`) observes long waits on those locks without
  identifying the cause of the GPU tail samples.
- **Lifecycle idle policy.** Idle timeout and hysteresis remain integration
  work for the lifecycle owner.
- **Host model scope.** Host checks model delayed firmware reads, timeline
  writes, and interrupts (covering coalescing, interrupts during waiter
  registration, ring wrap and full conditions, multiple clients, timeouts, and
  retained failures) and verify that neither submission nor completion hops
  through the service task or polls on ticks. Host timings do not establish
  board latency or speedup.
- **Command intake latency.** Cursor and firmware timestamps split the
  direct-path device interval into command intake, client stream startup, and
  shader execution. The source of the delay inside firmware command intake and
  end-to-end recognition time against the 154-job reference remain open.

## Measure the firmware dispatch interval

Firmware consumes a KCCB KICK that carries a context pointer and the new CCCB
write cursor. The Compute Data Master reads the client stream, where `PRE` and
`POST` firmware timestamp commands bracket the CDM compute command. On this
firmware, `PRE` sets the task bit and `POST` clears it
(`pvr_rogue_fwif.h:871–880,1523–1543` in the pinned open interface). Coherent
observation of the KCCB read cursor identifies when firmware consumes the KICK.
Because cursor observation can lag client processing, the decoder reports `PRE`
minus cursor observation as a signed value. The cursor bracket begins before
KCCB publication (which precedes the doorbell write) and narrows whenever the
host observes the previous cursor value again.

The same firmware interface defines firmware `IDLE` as waiting for a host
handshake and defines active power management (APM) latency as the delay before
signalling `IDLE` (`pvr_rogue_fwif.h:105–110,1673–1684`). SunstoneOS sets both
`active_pm_latency_ms` fields (`PVR_FW_SYSTEM_INIT + 348` and
`PVR_FW_RUNTIME_CONFIG + 0`) to 10 ms by default
(`PVR_FW_DEFAULT_APM_LATENCY_MS`, configurable through
`SUNSTONE_GPU_APM_LATENCY_MS` to match the vendor A733
`SYS_RGX_ACTIVE_POWER_LATENCY_MS`). This keeps `sysdata.pow_state` at
`ROGUE_FWIF_POW_ON` across short idle gaps while hardware auto clock gating of
CDM and Unified Shading Cluster (USC) logic remains controlled by
`PVR_FW_CONFIG_DISABLE_CLKGATING` (`BIT(8)` of `PVR_FW_SYSTEM_DATA + 0`,
configurable through `SUNSTONE_GPU_FW_CONFIG_FLAGS`). The native owner powers
off the GPU only after firmware acknowledgements and device isolation, and
drains all completed direct-queue entries during quiesce. The ordinary Meta
Thread Switcher (MTS) doorbell writes zero (`pvr_ccb.c:278–280` in the open
driver, `platform/a733/gpu_backend.c` in SunstoneOS).

The optional fast-timing diagnostic build brackets staging and the MTS doorbell
write with reads of the AArch64 system counter. It packs `PRE`, `CDM`, `POST`,
and `UPDATE` into one KICK, then polls the KCCB read cursor, the CCCB read
cursor (`control + 4`), and the completed timeline for at most 240 µs alongside
the caller's IRQ C-entry and owner-wake timestamps. An acquire read of the
submitted serial orders visibility of both halves of each 64-bit firmware
timestamp before inspection. Normal interrupt-driven completion runs
independently of this observation loop. The owner holds the transport lock and
uses the retained uncached page and admitted registers. The trace samples
firmware power state and the SIDEKICK CDM and USC clock registers
(`pvr_rogue_cr_defs.h:222–293`) without modifying them. It converts GPU timer
ticks to CPU counter ticks using the published counter correlation
(`platform/a733/gpu_memory.c`) and a hardware timer read before and after each
job. The decoder reports the clock alignment error and an interval estimate for
kick-to-`PRE`. Together, these observations bound submission, KICK write,
firmware KCCB and CCCB intake, execution (`PRE` to `POST`), timeline
publication, interrupt entry, and owner wake.

| Count-zero job at 1008 MHz | Kick to observed KCCB consumption, median bounds | Kick to PRE, median | Observed KCCB consumption to PRE, median | PRE to POST, median |
| --- | ---: | ---: | ---: | ---: |
| Warm, one resident context | 27.083–28.750 µs | 42.646 µs | 14.754 µs | 61.714 µs |
| Same context after a 1.891 ms median idle gap | 21.333–22.000 µs | 36.722 µs | 15.021 µs | 61.714 µs |
| Alternating resident contexts | 29.666–30.292 µs | 44.929 µs | 14.762 µs | 62.222 µs |

The read-cursor bracket places most of the kick-to-`PRE` latency before
firmware consumes the KCCB entry. Firmware was `IDLE` and both sampled clocks
were stopped before all 32 idle jobs, yet the idle comparison lowered the
median kick-to-`PRE` time by 5.924 µs, showing that idle wake does not cause
the warm delay. Alternating between two resident contexts shifts intake by a
few microseconds, while the post-consumption interval stays near 15 µs in all
three cases. Because the firmware interface exposes only cursor movement, power
states, and timestamps, it provides no visibility into internal firmware
polling or scheduling before cursor movement.

In this diagnostic build (`1796959219180315979-11ccdc10` in
[GPU evidence](../evidence/gpu.jsonl)), the ordinary warm round trip measured
130.542 µs and the instrumented warm round trip measured 136.125 µs, compared
with 102.583 µs in the preceding non-diagnostic serial fixture. The same-image
controls support internal latency attribution within the diagnostic run.
