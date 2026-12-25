# Scheduler tick and wake timing remain above target

**Status: implemented.**

The eight-core latency diagnostic distinguishes timer dispatch, owner
processing, task selection and context restore. The task target is
10 µs at p99.99. The separate regression allowance compares each
secondary core's maximum busy wake over three runs, including the first
wake after the load step, with the matched baseline plus 1 µs. CPU0 is
measured separately. The usual 128 busy samples per core per run support
comparisons of maxima. Tail percentiles and worst-case bounds require
separate qualification. [Measurement design](../designs/scheduler-latency-measurement.md) ·
[Scheduler status](scheduler.md)

## Precise waits and notification timeouts

On port 3-1, two comparisons each ran three interleaved pairs with IRQ
FP saves disabled. Every run recorded 128 busy wakes per core. The
precise wait and the notification timeout completed by expiry each stayed
within 1 µs of its matched control on the six judged cores, CPUs 1–4,
6 and 7. The largest precise-wait maximum on those cores was 36.7 µs
on CPU4, against 37.8 µs for the tick delay. The largest maximum for
notification timeout completion was 36.9 µs, against 38.6 µs for the
control timeout. These comparisons exclude CPU0 and CPU5.
[Scheduler board records](../evidence/scheduler.jsonl)
(`1796748382106237670-97d2e298`, `1796749373935013430-299ef71d`)

## A76 memory traffic and A55 wake latency

In the unpaced four-stream fixture with `top` on CPU0, removing the former
Cortex-A76 speculative-execution mitigations produced no Cortex-A76 wake or
stream gain. CPU6 and CPU7 streamed at 2.301 and 2.652 GB/s with mitigations
enabled and at 2.320 and 2.600 GB/s without them. Their maximum wakes moved
from 12.833 and 12.333 µs to 13.000 and 13.708 µs. CPU4 and CPU5 maxima moved
from 36.292 and 39.667 µs to 38.250 and 43.042 µs. SunstoneOS omits these
mitigations under its single trusted-application model.
[Security settings](security.md)

With CPU0 running `top`, the same unpartitioned image ran three
interleaved trials at each of two A76 stream rates. At CPU6 and CPU7
rates of 2.320 and 2.600 GB/s, CPU4 and CPU5 reached 38.250 and
43.042 µs. Pacing the streams to 2.091 and 2.330 GB/s lowered those
maxima to 36.958 and 37.458 µs. These rates count bytes in the
fixture's read/write sweeps. Heavy A76 memory work can lengthen A55
wake tails on the shared memory path.

CPU5 returned within the earlier protected baseline's +1 µs allowance.
CPU4 and CPU6 remained 1.667 and 1.583 µs above that baseline even at
its A76 rates. The paced run let the two A55 streams complete more
sweeps, so it did not hold the entire memory traffic mix constant.
[Scheduler board records](../evidence/scheduler.jsonl)

## CPU0 one-shot timer wakes

Port 3-1 compared periodic and one-shot CPU0 timers in three interleaved
pairs at `881c4205a`. All eight cores recorded 64 consecutive idle wakes
and 128 consecutive busy wakes per run. Each secondary core met the
1 µs allowance. CPU4 had the largest increase at 19 counter ticks
(0.792 µs). The maxima include the first wake after the load step.

| CPU0 measurement | Periodic | One-shot |
| --- | --- | --- |
| Timer interrupts in each 100 ms quiet window | 100, 100, 100 | 11, 13, 12 |
| Scheduler-accounted idle time | 97.93–98.50% | 98.08–98.67% |
| Maximum busy wake | 130.792 µs | 57.333 µs |

The largest periodic wake included 64.583 µs in [USB0 interrupt
dispatch](../../apps/os/usb0-wait.h). The timer comparison alone cannot
explain the difference in CPU0 maxima. These short windows measure time
assigned to the idle task. Hardware idle residency and sustained tail
latency remain open. [Workload and masks](../designs/scheduler-latency-measurement.md#real-time-wake-qualification-uses-local-timers) ·
[Scheduler records](../evidence/scheduler.jsonl) ·
[QEMU idle timer case](../../checks/scheduler-idle-timer-qemu.c)

## Control work under sustained load

On port 3-1 the [mixed workload](../designs/concurrent-accel.md#sustained-progress)
ran one periodic ADC reader alongside both accelerator queues and five
memory streams. The reader shared its CPU with a stream in each run.
All 60,000 releases per run met the 1 ms read deadline. With streaming on the
reader’s core, wake p99.99 exceeded 10 µs on both CPUs.

| Reader | Wake p99.99 | Wakes over 10 µs | Read completion p99.99 / max | GPU / NPU jobs per second | CPU traffic |
| --- | ---: | ---: | ---: | ---: | ---: |
| CPU4 (A55) | 52.792 µs | 60,000 | 208.375 / 238.250 µs | 3,629 / 80,191 | 6.35 GB/s |
| CPU7 (A76) | 29.625 µs | 59,852 | 146.375 / 174.583 µs | 3,621 / 79,960 | 6.30 GB/s |

The seven counters advanced in every one-second interval. Each run captured
481 rows with five fresh temperature channels at NORMAL. Both devices
retired with correct final outputs. Historical single-stream and memory
latency predictions missed in both runs. Each percentile describes one
minute. Read completion measures the latest available code from the
CPU0 owner. It gives neither ADC sample age nor an output-pin deadline.
[Records](../evidence/latency.jsonl) `1797917593975903211-fa5a2b85`
and `1797917863081268288-a16e8124`.

On CPU7 the timer-only `ss_sleep_until()` and saved-frame prefetch gave a
p99.99 of 24.542 µs across 60,000 instrumented wakes at 1 kHz. Of these,
53,370 exceeded 10 µs. All reads finished within their period, with a
maximum of 185.125 µs. Mean dispatch, rescheduling and cleanup took
3.343, 9.750 and 0.203 µs.
The scheduler interval includes preemption and timestamp overhead. It
dominated each of the seven slowest wakes. Five CPU streams moved
6.33 GB/s while GPU and NPU completed 3,628 and 80,167 jobs/s.
[Matched measurements](../evidence/latency.jsonl) `1797920185063072586-09734030`,
`1797920500408334606-e1ae1bb7`, `1797921193921865053-16afb927` and
`1797922412875372559-f45ea416`.

A second CPU7 measurement separates the work between timer entry and
the reader's return. It adds three timestamps. Both 60 s runs paired all
60,000 releases with a single switch from the stream to the reader.

| CPU7 task lookup | Mean IRQ service | Save | Select | Restore | Wake p99.99 | Longest read |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| By task slot | 5.387 µs | 1.990 µs | 2.243 µs | 0.731 µs | 26.042 µs | 406.458 µs |
| From the running queue link | 5.067 µs | 2.398 µs | 2.074 µs | 0.560 µs | 25.208 µs | 183.125 µs |

With the slot lookup, interrupt service and selection together took longer
than saving and restoring the frames on all seven slowest wakes. Reading
the enclosing task from the queue link removes two dependent slot lookups
on interrupt exit. Both runs moved 6.33 GB/s and completed 3,628 GPU jobs/s.
NPU throughput was 80,109 and 80,235 jobs/s. All reads met their deadlines.
The intervals include measurement overhead and any nested interrupts.
They do not isolate time waiting for locks. [Records](../evidence/latency.jsonl)
`1797924695661431285-19773891` and `1797925118491074501-227d73fc`.

The CPU7 reader still exceeds the 10 µs target on most releases. With the
same inputs on port 3-1, each image paired all 60,000 timer interrupts
with a switch from the stream to the reader. Every read met its 1 ms
deadline. The five streams sustained 6.32–6.33 GB/s.

| CPU7 configuration | Wake median | Wake p99.99 | Wakes over 10 µs | Mean IRQ service | Mean cleanup |
| --- | ---: | ---: | ---: | ---: | ---: |
| Running queue link | 13.875 µs | 25.208 µs | 55,859 | 5.067 µs | 0.458 µs |
| Same lookup with four cache hints at timer entry | 14.125 µs | 23.458 µs | 57,904 | 3.970 µs | 1.477 µs |
| Same hints with the tick fallback in a separate function | 13.708 µs | 23.042 µs | 57,300 | 3.884 µs | 1.521 µs |

The smaller stack frame for precise waits did not shorten cleanup, the
interval from the kernel notification return to the reader's first
counter read. Across these three minutes the lowest p99.99 still came
with 1,441 more wakes over 10 µs than the run without the four hints.
The timestamps cannot identify individual cache misses or establish
repeatability. [Matched CPU7 records](../evidence/latency.jsonl)
`1797925118491074501-227d73fc`, `1797953048808459278-20a888d8` and
`1797953352731591274-09edd7e7`.

An [early IRQ timestamp](../../apps/accel-overlap/README.md) splits the
CPU7 dispatch interval. Across 60,000 paired wakes, the mean time from
release to the vector stamp was 0.447 µs. The prologue from that stamp
to timer dispatch averaged 3.848 µs and IRQ service averaged 3.611 µs.
The prologue includes register saves, interrupt acknowledgment,
accounting and measurement overhead.

Six of the seven slowest wakes exceeded 10 µs by the switch request at
IRQ exit. The other wake reached that point in 8.917 µs and the reader in
23.250 µs. Wake median was 13.042 µs and p99.99 was 23.042 µs, with
54,677 wakes above 10 µs. Read completion p99.99 reached 407.875 µs,
against 157.958 µs without the added timestamp. All reads met 1 ms.
The measurement does not isolate the reason for the longer reads.
[CPU7 vector record](../evidence/latency.jsonl) `1797956104386745897-a2d4f677`.

The [audited small sweep](../../apps/accel-overlap/README.md) omits the extra
floating-point register save at IRQ entry. It retains the guarded task
context transfers. The linked exception walk checked 4,907 reachable
functions across 352 compiled units. Integer worker code generation and
image layout also changed. One comparison cannot isolate the cost of the
save or establish repeatability.

| CPU7 measurement under five streams | Per-IRQ FP save | Audited integer sweep |
| --- | ---: | ---: |
| Mean vector stamp to timer dispatch | 3.848 µs | 2.011 µs |
| Wake median | 13.042 µs | 9.958 µs |
| Wake p99.99 | 23.042 µs | 19.292 µs |
| Wakes over 10 µs out of 60,000 | 54,677 | 29,293 |
| Read completion p99.99 | 407.875 µs | 139.792 µs |
| GPU jobs/s | 3,625.8 | 3,626.1 |
| NPU jobs/s | 79,216.9 | 79,767.4 |

Both runs met every 1 ms read deadline. Neither met the 10 µs wake
target. In each run six of the seven slowest releases had already
exceeded 10 µs at the switch request. [Audited image record](../evidence/latency.jsonl)
`1797956542928095085-0e3bdc18`.

The scheduler now skips the queue drain when the owner has no pending
hints. With the same audited CPU7 workload, mean IRQ service took
3.681 µs against 3.691 µs without the check. One pair cannot establish
a repeatable gain. Wake p99.99 reached 18.792 µs, with 28,477 of 60,000
wakes over 10 µs. All seven slowest wakes had already taken
10.167–13.625 µs by the switch request. The longest read took 186.750 µs.
[CPU7 record](../evidence/latency.jsonl) `1797957697760851557-23076b17`.

### CPU7 met the wake target with a register workload on the same core

Two one-minute runs used the same audited image, models and vectors.
The same lower-priority task on CPU7 either streamed through 4 MiB or
incremented a register. CPUs 2–5 streamed in both runs. With register
arithmetic, CPU7 wake p99.99 fell from 17.875 to 5.292 µs and the longest
wake took 5.625 µs. All 60,000 reads per run met 1 ms. Both accelerators
advanced in every interval and retired with correct outputs.
[Matched records](../evidence/latency.jsonl) `1797967812139299268-eaa3f7e0`
and `1797967919489347944-14b0d719`.

The 5.292 µs result applies to this workload. Aggregate streaming rose
from 6.36 to 6.60 GB/s, while mean dependent-load latency on CPU0 fell
from 1,275.3 to 1,132.7 ns. The comparison cannot separate private cache
effects from changes in shared memory traffic.

To keep memory streams off a reader’s core, exclude that core from bulk
workers’ affinity masks in `ss_task_create_static_affinity_set`. Workers
can migrate among the remaining eligible cores. Applications that also
need a dedicated real-time core set can declare `ss_rt_cores` and use
`ss_bulk_core_mask()` for bulk tasks. That declaration also partitions L3.
[Placement guide](../application-guide.md#separating-real-time-tasks-from-bulk-memory-work)

### CPU7 completed all 60,000 control commands within 1 ms

On port 3-1, CPU7 ran a 1 kHz proportional–integral controller alongside
a lower-priority register workload. CPUs 2–5 streamed at 6.59 GB/s in
total. The GPU and NPU completed 3,601 and 86,660 jobs/s respectively.
All five background workers and both queues advanced in every one-second
interval. Both accelerators retired with correct final outputs.

Wake p99.99 was 5.542 µs. From scheduled release through the ADC read,
calculation and completed command store in RAM, p99.99 was 103.208 µs
and the maximum was 135.833 µs. All commands matched host replay.
This image read the latest available code. [Board record](../evidence/latency.jsonl)
`1797969165078625989-857e0465` · [Method](../designs/concurrent-accel.md#sustained-progress)

The [fresh-conversion run](../evidence/latency.jsonl) `1797990247906639000-dd212c2c`
used the same inputs on 3-1 and waited for a conversion after each release.
All 60,000 commands matched replay. Wake p99.99 was 5.458 µs. Release to
RAM store took 298.625 µs at p99.99 and at most 306.292 µs. Each conversion
had therefore completed less than 307 µs before its command reached RAM.
The fixed divider cannot establish external sensor or actuator timing.
These are observations for one minute on each image. Other OS changes
between the images also affect timing.

[Vision and control](../designs/concurrent-accel.md#vision-and-control)
on port 3-1 met both deadlines throughout a minute of saved 1080p input.
The desk and dog images produced alternating results. All 1,800 matched
the simulator in at most 19.561 ms. Slot 194 spent 13.283 ms in decode,
2.831 ms in conversion, 0.494 ms packing and checking, and 2.951 ms
in NPU submission through result comparison. Wake took 2.417 µs.
The GPU checked 534,439 sums of vector pairs with gaps up to 217 µs.
All 60,000 fresh ADC commands matched, with at most 80 µs to the RAM
store. After warmup the system ledger held 91,963,392 bytes and kernel
heap usage was 272,432 bytes. These counts overlap.

[Runs](../evidence/latency.jsonl) `1798069706658523291-b7c7e792` and
`1798072919491888408-3e0859c0` used identical inputs. With one initial
cache clean per JPEG output allocation, the slowest frame took 138 µs
less. Both met every deadline with the same warm memory counts. One
pair cannot establish a repeatable speedup.

With a [worker watch](../designs/app-abi.md) on CPU7, the controller
reported progress after a completed command every 20 ms. The watch
allowed 100 ms between reports. In [one minute of replay](../evidence/latency.jsonl)
on 3-1, all 60,000 commands matched. The longest wake took 1.25 µs and the
longest release to RAM store took 80.75 µs. All 1,800 frame results matched
within 19.558 ms. The GPU verified 534,358 jobs with gaps up to 217 µs.
Run `1798178823529631250-b2679401` covered normal operation.

On 3-1, RAM run `1798180829965420893-6acc0ecb` deliberately stopped a
worker after a shared heap exchange. Main kept reporting every 50 ms.
The supervisor samples every 20 ms. With a 500 ms window it recorded
reason 8, token 2 and age 513 ms. The [watchdog](../watchdog.md) reset
lost DRAM and returned to FEL with that record intact. This measures
one detection delay. Independent device command expiry still belongs
at the actuator. To reproduce, build `heap-test` with
`SUNSTONE_HEAP_TEST_MODE=4` for a RAM bench run. Expect an image failure.

With [CAM1](camera-isp.md) on 3-3, [run `1798090170833024349-fc411930`](../evidence/latency.jsonl)
used fixed exposure and processed 3,600 VGA frames in a minute with no sequence gaps, DMA drops
or missed deadlines. The slowest frame took 3,999.583 µs from the DMA
completion interrupt to the inference result. Of that, 47.792 µs elapsed
before the worker received the frame, 1,001.167 µs before inference began
after receipt, and 2,950.625 µs in inference. After warmup the ledger held
87,597,056 bytes. The GPU completed 541,130 jobs with a maximum gap of
218 µs. All 60,000 ADC commands matched replay. The longest release-to-store
time was 79.542 µs.

With automatic exposure selected, [run `1798133956305041471-92af4051`](../evidence/latency.jsonl)
also processed 3,600 frames and matched all 60,000 commands with no missed
deadlines. The longest frame took 4.028 ms. The longest release-to-store
time was 80.292 µs. The GPU completed 540,984 jobs. All 481 thermal
samples included fresh readings on all five channels. The peak was
36.58 °C on the DDR channel. The minute establishes operation at normal
temperatures only. Both measurements exclude exposure time, actuator
response and recognition accuracy.

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| Instrumented CPU0 tick, wake and masking | measured in the periodic-release fixture | With CPU0 releasing all eight wake tasks, the tick reached 165.917 µs, the CPU0 busy wake reached 210.417 µs and CPU4's retained post-start mask span reached 86.250 µs | `1794497365941804086-44d410dc` in the [PMU records](../evidence/scheduler-latency-measurement.jsonl) |
| CPU0 tick stalls under memory streaming | measured in the periodic-release fixture | Busy ticks averaged 314,510 cycles and 220 attributable L3 refills. Idle ticks averaged 36,541 cycles and one refill. SGI segments accounted for 2.2% of a tick | `1794504237145636168-9aa4ebd9` and `1794502169612799798-8aea3851` in the [PMU records](../evidence/scheduler-latency-measurement.jsonl) |
| Sustained CPU, GPU and NPU progress | One minute on 3-1 | All five CPU streams and both queues advanced in each interval. With 6.34 GB/s of CPU streaming, GPU vector add reached 3,622 jobs/s and NPU ReLU reached 80,244 jobs/s. Both devices retired. | [Method](../designs/concurrent-accel.md#sustained-progress) · [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| GPU and NPU completion wake | measured within the 1,000 µs per-wake budget | From completion IRQ handler entry to task running, the GPU maximum was 3.08 µs alone, 3.21 µs with NPU and 17.04 µs with CPU streams. NPU maxima were 5.92, 7.29 and 9.96 µs with the corresponding loads. One returning image on port 3-1 had 2,000 GPU samples and 4,000–13,064 NPU samples per phase | `1794707177945351013-cb244af9` in the [latency records](../evidence/latency.jsonl) |
| Busy wake of CPUs 1-7 under a cap on CPU bandwidth ([design](../designs/concurrent-accel.md#a-60-cap-on-cpu-bandwidth-adds-no-wake-time-on-cores-1-7)) | measured | A limiter on both CPU bridges cut streaming on CPUs 4-7 from 7.6 to 3.0 GB/s. The mean busy wake changed by -0.18, -0.60 and -0.35 µs on CPUs 1-3, against +4.5 to +5.0 µs predicted, and fell by 2.4 and 3.0 µs on CPUs 4 and 5 | `1794752040047726287-79c1bfad` |
| Busy wake of CPUs 1-7 with NPU jobs on CPU0 ([design](../designs/concurrent-accel.md#stage-3b-npu-jobs-on-the-service-core-add-no-wake-time-on-cores-1-7)) | measured in this fixture | With the NPU owner, its interrupt and its producer on CPU0 at 77,228 to 78,377 jobs/s beside streams on CPUs 4-7, the mean wake on CPUs 1-3 was 0.84, 0.66 and 0.53 µs shorter than with the NPU off (mean of three runs; threshold 0.5 µs longer); CPUs 4, 6 and 7 stayed inside their in-run null. The NPU ran 143,000 jobs/s alone, below the predicted 160,000 to 195,000, and lost 45.7% beside the streams. CPU0 sampled only its wakes from idle in these runs | `1794768349005512237-d9663a1e`, `1794768381004364085-1649bff4`, `1794768411282102304-ff080e61` |
| CPU0 busy wake while it runs NPU work ([design](../designs/service-placement.md#stage-3-the-board-measurement-shows-no-gain-from-spreading)) | measured | The diagnostic samples every busy-phase release of CPU0, including those that preempt the NPU owner or producer. Maximum 41.92 µs with NPU jobs and 34.00 µs without, apart from the first busy wake (60.50 µs); means 27.7 to 28.3 µs with NPU jobs and 20.8 to 22.7 µs without. Services spread over cores 0, 4 and 5 change the means by under 0.4 µs | `1796746479575076983-c23a6ee1`, `1796746532382002926-7c8900ed` |
| DMA RAM-copy completion timing | open | IRQ-driven owner and precise waits are implemented. The 250 µs completion budget needs a physical measurement | [DMA design](../designs/dma-audio-owner-events.md) · [Board scope](memory-dma.md#dma) |

The periodic-release PMU fixture used cached table walks at 1,794 and
2,002 MHz. Its retained windows recorded zero data and instruction TLB
walks. A55 self-selection took 3–15.792 µs, general selection reached
31.667 µs and one control body took 3.125–20.375 µs. These are component
measurements. A full dispatch, maintenance batch or startup interval can
include additional masking and assembly work. [Measurement boundaries](../designs/scheduler-latency-measurement.md) ·
[PMU records](../evidence/scheduler-latency-measurement.jsonl)

## Open work

1. Measure the current production one-shot path with consecutive wake
   periods, IRQ FP saves enabled and matched service and memory loads.
   Capture timer dispatch for delayed CPU0 wakes and collect enough samples
   to assess the 10 µs p99.99 task target per core.
2. Capture complete masked spans after scheduler start, including the
   restore and final mask-open boundary. Measure ticket wait from
   reservation through acquisition. The mask and wait budgets are each
   25 µs. [Lock status](scheduler-locks.md)
3. Establish physical DMA0 RAM-copy authority and cleanup, then measure
   IRQ-to-client completion and scheduler wake latency under combined
   CPU and DMA load. [DMA qualification](memory-dma.md#dma)
4. Measure idle NPU mailbox and completion delivery with the notification
   and precise-deadline waits. The finite recognition record's zero idle
   timer wakes do not quantify wake activity for an unloaded owner.
   [NPU event design](../designs/npu-owner-events.md)

## Evidence

Board results are records in `docs/evidence/latency.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
44 records in `docs/evidence/latency.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793559139160654627-a1893cde` | 2026-11-01 | 3-3 | `a4e8b1ec5fc1` | watchdog-reset | failed | run_total 16.357 s |
| `1793559978973913698-7f7e36e0` | 2026-11-01 | 3-3 | `13496da8d03f` | result-mismatch | failed | run_total 16.453 s, timer_to_handler_max 6.583 µs, irq_masked_region_max 268.125 µs, isr_lock_acquire_max 9.042 µs, isr_lock_hold_max 19.792 µs, task_lock_acquire_max 238.75 µs, task_lock_hold_max 12.625 µs, ready_task_idle_core_max 66.625 µs, ready_task_busy_core_max 104.542 µs |
| `1793920888961447818-41b92029` | 2026-11-05 | 3-1 | `76d8533f2fc6` | returned | passed | run_total 22.506 s, core0_irq_masked_max 31.2 µs, core1_irq_masked_max 51.9 µs, core1_lock1_wait_max 9.2 µs, core1_lock1_hold_max 25.8 µs, core6_lock1_wait_max 5.3 µs, irq_masked_max 79.1 µs, cpu_clock_transitions 4 |
| `1793924840132757923-b56fe551` | 2026-11-06 | 3-1 | `7a05420668c5` | returned | passed | run_total 22.624 s, core0_irq_masked_max 31.9 µs, core1_irq_masked_max 41.6 µs, core1_lock1_wait_max 3.8 µs, core1_lock1_hold_max 21.1 µs, core6_lock1_wait_max 11.5 µs, irq_masked_max 74.4 µs, cpu_clock_transitions 4 |
| `1793948978286084246-2f19b799` | 2026-11-06 | 3-1 | `b7c1f9f870a9` | returned | passed | run_total 23.575 s, run_total 23.57 s, core0_irq_masked_max 29.5 µs, core1_irq_masked_max 45 µs, core1_lock1_wait_max 12.9 µs, core1_lock1_hold_max 20.3 µs, core6_lock1_wait_max 12.6 µs, irq_masked_max 75.7 µs, cpu_clock_transitions 4 |
| `1794707177945351013-cb244af9` | 2026-11-14 | 3-1 | `50a67af09253` | returned | failed | run_total 52.162 s, run_total 52.2 s, launch_with_upload 25.8 s, gpu_wake_alone_p50 2.042 us, gpu_wake_alone_p99 2.625 us, gpu_wake_alone_max 3.083 us, npu_wake_alone_p50 2.875 us, npu_wake_alone_p99 2.958 us, npu_wake_alone_max 5.917 us, gpu_wake_both_p50 2.375 us, gpu_wake_both_max 3.208 us, npu_wake_both_p50 2.875 us, npu_wake_both_max 7.292 us, gpu_wake_stream_p50 6.042 us, gpu_wake_stream_p99 10.542 us, gpu_wake_stream_max 17.042 us, npu_wake_stream_p50 3.625 us, npu_wake_stream_p99 5.792 us, npu_wake_stream_max 9.958 us, gpu_jobs_alone 9558 jobs/s, gpu_jobs_both 7344 jobs/s, gpu_jobs_stream 3512 jobs/s, npu_jobs_alone 177768 jobs/s, npu_jobs_both 175536 jobs/s, npu_jobs_stream 81744 jobs/s, npu_completions_gpu_in_flight 278635 completions, stream_rate 6.46 GB/s, pll_gpu0_writes 52 writes, pll_gpu0_writes_npu_in_flight 42 writes, pll_npu_completion_reads 31 reads, pll_npu_unlocked_reads 0 reads, gpu_close_max 3.009 ms, gpu_open_max 7.885 ms, output_mismatches 0 outputs |
| `1794709286170370328-b5d81897` | 2026-11-14 | 3-1 | `6de56e7f4bd4` | returned | failed | run_total 74 s, launch_with_upload 27.1 s, stream_none 0 GB/s, gpu_rate_none 7316.5 jobs/s, npu_rate_none 174098 jobs/s, chase_p50_none 184.2 ns, chase_p99_none 224.6 ns, stream_core_2 5.4 GB/s, gpu_rate_core_2 5458.4 jobs/s, npu_rate_core_2 154214 jobs/s, chase_p50_core_2 337.9 ns, chase_p99_core_2 392.6 ns, gpu_loss_core_2 25.4 %, npu_loss_core_2 11.42 %, chase_ratio_core_2 1.834 x, stream_cores_2_4 6.95 GB/s, gpu_rate_cores_2_4 3576.6 jobs/s, npu_rate_cores_2_4 90403.6 jobs/s, chase_p50_cores_2_4 853.5 ns, chase_p99_cores_2_4 952.5 ns, gpu_loss_cores_2_4 51.12 %, npu_loss_cores_2_4 48.07 %, chase_ratio_cores_2_4 4.634 x, stream_cores_2_5_7 6.26 GB/s, gpu_rate_cores_2_5_7 3578.2 jobs/s, npu_rate_cores_2_5_7 81803.4 jobs/s, chase_p50_cores_2_5_7 1134.8 ns, chase_p99_cores_2_5_7 1327.5 ns, gpu_loss_cores_2_5_7 51.09 %, npu_loss_cores_2_5_7 53.01 %, chase_ratio_cores_2_5_7 6.161 x, stream_core_7 7.64 GB/s, gpu_rate_core_7 4935.4 jobs/s, npu_rate_core_7 123154 jobs/s, chase_p50_core_7 416 ns, chase_p99_core_7 504.6 ns, gpu_loss_core_7 32.54 %, npu_loss_core_7 29.26 %, chase_ratio_core_7 2.258 x |
| `1794711666388475314-76dd9c8e` | 2026-11-14 | 3-1 | `7b0d8cd3d4d9` | returned | failed | run_total 34.4 s, launch_with_upload 16.7 s, gpu_rate_gpu_alone 225.2 jobs/s, chase_p50_gpu_alone 205.1 ns, gpu_slot_job_gpu_alone 4484.1 us, gpu_output_maintenance_gpu_alone 20 us, npu_rate_npu_alone 10183.9 jobs/s, chase_p50_npu_alone 278 ns, gpu_rate_none 145.7 jobs/s, npu_rate_none 7553.8 jobs/s, chase_p50_none 357.4 ns, gpu_slot_job_none 4473.6 us, gpu_output_maintenance_none 37.3 us, stream_core_2 3.86 GB/s, gpu_rate_core_2 93.9 jobs/s, npu_rate_core_2 4901.2 jobs/s, chase_p50_core_2 487.6 ns, gpu_slot_job_core_2 6372.6 us, gpu_output_maintenance_core_2 57.9 us, stream_core_7 6.2 GB/s, gpu_rate_core_7 64.9 jobs/s, npu_rate_core_7 3334 jobs/s, chase_p50_core_7 556.6 ns, gpu_slot_job_core_7 9795.1 us, gpu_output_maintenance_core_7 -623.3 us, stream_cores_2_4 5.77 GB/s, gpu_rate_cores_2_4 46 jobs/s, npu_rate_cores_2_4 2435.7 jobs/s, chase_p50_cores_2_4 983.7 ns, gpu_slot_job_cores_2_4 12615.1 us, gpu_output_maintenance_cores_2_4 22.9 us, stream_cores_2_5_7 5.37 GB/s, gpu_rate_cores_2_5_7 46.2 jobs/s, npu_rate_cores_2_5_7 2329.6 jobs/s, chase_p50_cores_2_5_7 1199.9 ns, gpu_slot_job_cores_2_5_7 12486.8 us, gpu_output_maintenance_cores_2_5_7 24.2 us, stream_core_2_x3 2.38 GB/s, gpu_rate_core_2_x3 101.8 jobs/s, npu_rate_core_2_x3 5262.5 jobs/s, chase_p50_core_2_x3 444.7 ns, gpu_slot_job_core_2_x3 5969.5 us, gpu_output_maintenance_core_2_x3 131.8 us, stream_core_7_x3 4.01 GB/s, gpu_rate_core_7_x3 67.2 jobs/s, npu_rate_core_7_x3 3420.2 jobs/s, chase_p50_core_7_x3 621.8 ns, gpu_slot_job_core_7_x3 9004.6 us, gpu_output_maintenance_core_7_x3 142 us, gpu_loss_core_2 35.55 %, npu_loss_core_2 35.12 %, gpu_loss_core_7 55.46 %, npu_loss_core_7 55.86 %, gpu_loss_cores_2_4 68.43 %, npu_loss_cores_2_4 67.76 %, gpu_loss_cores_2_5_7 68.29 %, npu_loss_cores_2_5_7 69.16 %, gpu_loss_core_2_x3 30.13 %, npu_loss_core_2_x3 30.33 %, gpu_loss_core_7_x3 53.88 %, npu_loss_core_7_x3 54.72 %, gpu_together_over_alone 64.7 %, npu_together_over_alone 74.2 % |
| `1794714617637336813-d6d9ac0d` | 2026-11-14 | 3-1 | `373a7110adf3` | returned | passed | run_total 26.7 s, launch_with_upload 7.9 s, gpu_rate_alone 675.9 jobs/s, gpu_pipelined_jobs 679 jobs, gpu_bandwidth_alone 2.13 GB/s, gpu_slot_job 1495.2 us, gpu_slot_job_synced 1598.7 us, gpu_output_maintenance 103.6 us, chase_p50_gpu_alone 252 ns, output_mismatches 0 outputs, gpu_jobs_completed 687 jobs |
| `1794750406816673707-79429d7a` | 2026-11-15 | 3-1 | `9742d4386602` | watchdog-reset | failed | run_total 26.54 s |
| `1794752040047726287-79c1bfad` | 2026-11-15 | 3-1 | `76a06142cd87` | host-error | failed | run_total 25.353 s, cpu1_b_minus_u3_mean -0.18 us, cpu2_b_minus_u3_mean -0.6 us, cpu3_b_minus_u3_mean -0.35 us, cpu4_b_minus_u3_mean -2.44 us, cpu5_b_minus_u3_mean -2.98 us, cpu6_b_minus_u3_mean 0.77 us, cpu7_b_minus_u3_mean 1.85 us, cpu2_b_minus_u3_mean_no_thermal -0.7 us, cpu1_b_minus_u3_max 3 us, cpu2_b_minus_u3_max 3.46 us, cpu3_b_minus_u3_max 2.42 us, cpu1_u3_minus_u0_mean -0.43 us, cpu2_u3_minus_u0_mean -0.32 us, cpu3_u3_minus_u0_mean -0.39 us, stream_u0 7.64 GB/s, stream_b1 3 GB/s, stream_b2 3.07 GB/s, stream_u3 7.65 GB/s, warm_ratio 0.997, set_b_max 61.8 us, clear_max 31.4 us, restore 28.5 us |
| `1794766775350069931-da297888` | 2026-11-15 | 3-1 | `22a4f1aa57cd` | failure-return | failed | run_total 24.884 s |
| `1794768349005512237-d9663a1e` | 2026-11-15 | 3-1 | `9e1db0391c1b` | returned | passed | run_total 26.178 s, cpu1_on_minus_off_mean -0.67 us, cpu2_on_minus_off_mean -0.37 us, cpu3_on_minus_off_mean -0.37 us, cpu4_on_minus_off_mean 0.8 us, cpu6_on_minus_off_mean -0.59 us, cpu7_on_minus_off_mean -0.6 us, npu_rate_alone 142975 jobs/s, npu_rate_on 78377 jobs/s, npu_loss 45.2 %, cpu0_busy_wake_max_on 44.96 us, cpu0_busy_wake_max_off 45.96 us |
| `1794768381004364085-1649bff4` | 2026-11-15 | 3-1 | `9e1db0391c1b` | returned | passed | run_total 25.002 s, cpu1_on_minus_off_mean -1 us, cpu2_on_minus_off_mean -0.87 us, cpu3_on_minus_off_mean -0.66 us, cpu4_on_minus_off_mean 0.62 us, cpu6_on_minus_off_mean -0.06 us, cpu7_on_minus_off_mean -0.25 us, npu_rate_alone 143000 jobs/s, npu_rate_on 77228 jobs/s, npu_loss 46 %, cpu0_busy_wake_max_on 42.42 us, cpu0_busy_wake_max_off 43.17 us |
| `1794768411282102304-ff080e61` | 2026-11-15 | 3-1 | `9e1db0391c1b` | returned | passed | run_total 24.913 s, cpu1_on_minus_off_mean -0.85 us, cpu2_on_minus_off_mean -0.73 us, cpu3_on_minus_off_mean -0.56 us, cpu4_on_minus_off_mean 0.88 us, cpu6_on_minus_off_mean 0.35 us, cpu7_on_minus_off_mean -0.22 us, npu_rate_alone 143020 jobs/s, npu_rate_on 77253 jobs/s, npu_loss 46 %, cpu0_busy_wake_max_on 42.33 us, cpu0_busy_wake_max_off 50.79 us |
| `1797917593975903211-fa5a2b85` | 2026-12-21 | 3-1 | `bd0e4654c44d` | returned | passed | run_total 82.804 s, releases 60000, skipped 0, late 0, wake_over_10us 60000, wake_p9999 52.792 µs, wake_max 54.417 µs, response_p9999 208.375 µs, response_max 238.25 µs, gpu_rate 3629.3 jobs/s, npu_rate 80190.5 jobs/s, bandwidth 6.35 GB/s, peak 56.482 °C |
| `1797917863081268288-a16e8124` | 2026-12-21 | 3-1 | `ffe828b89f6e` | returned | passed | run_total 82.779 s, releases 60000, skipped 0, late 0, wake_over_10us 59852, wake_p9999 29.625 µs, wake_max 30.292 µs, response_p9999 146.375 µs, response_max 174.583 µs, gpu_rate 3621.4 jobs/s, npu_rate 79959.6 jobs/s, bandwidth 6.3 GB/s, peak 58.652 °C |
| `1797920185063072586-09734030` | 2026-12-21 | 3-1 | `7d910d64e8d4` | returned | passed | run_total 82.819 s, paired 60000 wakes, missed 0 reads, mean_dispatch 3.649 µs, mean_reschedule 11.451 µs, mean_cleanup 3.54 µs, wake_p9999 31.208 µs, wake_over_10us 59916 wakes, read_max 188.542 µs, gpu 3629.3 jobs/s, npu 80162.3 jobs/s, traffic 6.33 GB/s, peak 55.242 °C |
| `1797920500408334606-e1ae1bb7` | 2026-12-21 | 3-1 | `2a781ed01421` | returned | passed | run_total 82.904 s, paired 60000 wakes, missed 0 reads, mean_dispatch 3.683 µs, mean_reschedule 11.184 µs, mean_cleanup 3.424 µs, wake_p9999 30.875 µs, wake_over_10us 59929 wakes, read_max 212.792 µs, gpu 3628.6 jobs/s, npu 80251.8 jobs/s, traffic 6.33 GB/s, peak 59.458 °C |
| `1797921193921865053-16afb927` | 2026-12-21 | 3-1 | `ff3a83baf903` | returned | passed | run_total 82.937 s, paired 60000 wakes, missed 0 reads, mean_dispatch 3.642 µs, mean_reschedule 11.198 µs, mean_cleanup 0.183 µs, wake_p9999 25.542 µs, wake_over_10us 58455 wakes, read_max 187.042 µs, gpu 3628 jobs/s, npu 80271 jobs/s, traffic 6.33 GB/s, peak 56.792 °C |
| `1797922412875372559-f45ea416` | 2026-12-21 | 3-1 | `490c1c44c403` | returned | passed | run_total 82.945 s, paired 60000 wakes, missed 0 reads, mean_dispatch 3.343 µs, mean_reschedule 9.75 µs, mean_cleanup 0.203 µs, wake_p9999 24.542 µs, wake_over_10us 53370 wakes, read_max 185.125 µs, gpu 3628 jobs/s, npu 80167.3 jobs/s, traffic 6.33 GB/s, peak 56.73 °C |
| `1797899990885859274-de5a7821` | 2026-12-22 | 3-1 | `8bdb560c33ae` | returned | passed | run_total 83.181 s, mixed 60.0042 s, progress_intervals 60, gpu_jobs 217322, npu_jobs 4.81463e+06, stream_sweeps 45349, gpu_min_per_interval 3613, npu_min_per_interval 79711, stream_min_per_worker_interval 135, gpu_none 7448.8 jobs/s, npu_none 167335 jobs/s, gpu_mixed 3622 jobs/s, npu_mixed 80243.8 jobs/s, stream_mixed 6.34 GB/s, gpu_loss 51.37 %, npu_loss 52.05 %, stream_cpu7 9.07 GB/s, gpu_cpu7 4860.2 jobs/s, npu_cpu7 117007 jobs/s, thermal_rows 481, peak_cpub 54.064 °C, peak_ddr 50.902 °C, peak_npu 49.166 °C, peak_cpul 54.374 °C, peak_gpu 51.026 °C, stale 0, mismatches 0, old_prediction_misses 7 |
| `1797924695661431285-19773891` | 2026-12-22 | 3-1 | `c22d865978ac` | returned | failed | run_total 82.912 s, paired 60000 wakes, missed 0 reads, mean_cleanup 0.505 µs, mean_dispatch 3.427 µs, mean_restore 0.731 µs, mean_save 1.99 µs, mean_select 2.243 µs, mean_service 5.387 µs, wake_p9999 26.042 µs, wake_over_10us 55584 wakes, read_max 406.458 µs, streams 6.33 GB/s, gpu 3628 jobs/s, npu 80109.3 jobs/s |
| `1797925118491074501-227d73fc` | 2026-12-22 | 3-1 | `a4b0c82fb7ef` | returned | passed | run_total 82.933 s, paired 60000 wakes, missed 0 reads, mean_cleanup 0.458 µs, mean_dispatch 3.425 µs, mean_restore 0.56 µs, mean_save 2.398 µs, mean_select 2.074 µs, mean_service 5.067 µs, wake_p9999 25.208 µs, wake_over_10us 55859 wakes, read_max 183.125 µs, streams 6.33 GB/s, gpu 3628 jobs/s, npu 80235.4 jobs/s |
| `1797953048808459278-20a888d8` | 2026-12-22 | 3-1 | `81eff0d58ea6` | returned | passed | run_total 83.442 s, paired 60000 wakes, missed 0 reads, mean_cleanup 1.477 µs, mean_dispatch 3.647 µs, mean_restore 0.52 µs, mean_save 2.52 µs, mean_select 2.027 µs, mean_service 3.97 µs, wake_p50 14.125 µs, wake_p99 19.958 µs, wake_p999 21.875 µs, wake_p9999 23.458 µs, wake_max 24.792 µs, wake_over_10us 57904 wakes, read_p9999 151.958 µs, read_max 209.125 µs, streams 6.33 GB/s, gpu 3625.9 jobs/s, npu 80451.3 jobs/s, thermal_rows 481, old_prediction_misses 7 |
| `1797953352731591274-09edd7e7` | 2026-12-22 | 3-1 | `8651408d9a31` | returned | failed | run_total 83.03 s, paired 60000 wakes, missed 0 reads, mean_cleanup 1.521 µs, mean_dispatch 3.645 µs, mean_restore 0.529 µs, mean_save 2.432 µs, mean_select 1.75 µs, mean_service 3.884 µs, wake_p50 13.708 µs, wake_p99 19.542 µs, wake_p999 21.542 µs, wake_p9999 23.042 µs, wake_max 24.708 µs, wake_over_10us 57300 wakes, read_p9999 157.958 µs, read_max 214.958 µs, streams 6.32 GB/s, gpu 3624.2 jobs/s, npu 80002.2 jobs/s, thermal_rows 481, old_prediction_misses 7 |
| `1797956104386745897-a2d4f677` | 2026-12-22 | 3-1 | `6ee191faf10e` | returned | failed | run_total 82.979 s, paired 60000 wakes, missed 0 reads, mean_cleanup 1.427 µs, mean_prologue 3.848 µs, mean_restore 0.42 µs, mean_save 1.503 µs, mean_select 1.842 µs, mean_service 3.611 µs, mean_to_vector 0.447 µs, tail_over_10us_at_irq_exit 6 wakes, wake_p50 13.042 µs, wake_p99 18.958 µs, wake_p999 21.208 µs, wake_p9999 23.042 µs, wake_max 24.875 µs, wake_over_10us 54677 wakes, read_p9999 407.875 µs, read_max 421.292 µs, streams 6.31 GB/s, gpu 3625.8 jobs/s, npu 79216.9 jobs/s, thermal_rows 481, old_prediction_misses 7 |
| `1797956542928095085-0e3bdc18` | 2026-12-22 | 3-1 | `648e862f1cb1` | returned | failed | run_total 82.89 s, paired 60000 wakes, missed 0 reads, mean_to_vector 0.43 µs, mean_prologue 2.011 µs, mean_service 3.691 µs, mean_save 1.087 µs, mean_select 1.769 µs, mean_restore 0.393 µs, mean_cleanup 0.673 µs, tail_over_10us_at_irq_exit 6 wakes, wake_p50 9.958 µs, wake_p9999 19.292 µs, wake_max 21.625 µs, wake_over_10us 29293 wakes, read_p9999 139.792 µs, read_max 170.917 µs, streams 6.33 GB/s, gpu 3626.1 jobs/s, npu 79767.4 jobs/s, thermal_rows 481, old_prediction_misses 7 |
| `1797957697760851557-23076b17` | 2026-12-22 | 3-1 | `0a93bc25b110` | returned | failed | run_total 82.906 s, paired 60000 wakes, missed 0 reads, mean_to_vector 0.43 µs, mean_prologue 1.994 µs, mean_service 3.681 µs, mean_save 1.054 µs, mean_select 1.855 µs, mean_restore 0.306 µs, mean_cleanup 0.682 µs, tail_over_10us_at_irq_exit 7 wakes, tail_at_irq_exit_min 10.167 µs, tail_at_irq_exit_max 13.625 µs, wake_p50 9.875 µs, wake_p9999 18.792 µs, wake_max 19.458 µs, wake_over_10us 28477 wakes, read_p9999 151.625 µs, read_max 186.75 µs, streams 6.35 GB/s, gpu 3628.8 jobs/s, npu 80397.1 jobs/s, thermal_rows 481, old_prediction_misses 7 |
| `1797967812139299268-eaa3f7e0` | 2026-12-22 | 3-1 | `7f7e2bae5d78` | returned | passed | run_total 83.016 s, paired 60000 wakes, missed 0 reads, mean_cleanup 0.2 µs, mean_prologue 1.98 µs, mean_restore 0.346 µs, mean_save 0.848 µs, mean_select 1.913 µs, mean_service 3.411 µs, mean_to_vector 0.423 µs, wake_p50 9.042 µs, wake_p9999 17.875 µs, wake_max 19.292 µs, read_p50 60.625 µs, read_p9999 396.125 µs, read_max 449.542 µs, wake_over_10us 18733 wakes, intervals 60, min_cpu7_sweeps 182, streams 6.36 GB/s, chase_p50 1150.4 ns, chase_mean 1275.3 ns, chase_p99 3065.8 ns, gpu 3630.1 jobs/s, npu 80306.2 jobs/s, thermal_rows 481, cpub_peak 59.21 °C, ddr_peak 54.436 °C, npu_peak 53.382 °C, cpul_peak 58.838 °C, gpu_peak 55.428 °C |
| `1797967919489347944-14b0d719` | 2026-12-22 | 3-1 | `7f7e2bae5d78` | returned | passed | run_total 82.969 s, paired 60000 wakes, missed 0 reads, mean_cleanup 0.088 µs, mean_prologue 0.151 µs, mean_restore 0.25 µs, mean_save 0.13 µs, mean_select 0.139 µs, mean_service 0.66 µs, mean_to_vector 0.125 µs, wake_p50 1.375 µs, wake_p9999 5.292 µs, wake_max 5.625 µs, read_p50 30.958 µs, read_p9999 107.542 µs, read_max 134.958 µs, wake_over_10us 0 wakes, intervals 60, min_cpu7_register_batches 3725, streams 6.6 GB/s, chase_p50 1055.3 ns, chase_mean 1132.7 ns, chase_p99 2127 ns, gpu 3665.6 jobs/s, npu 86194.8 jobs/s, thermal_rows 481, cpub_peak 64.17 °C, ddr_peak 59.086 °C, npu_peak 57.474 °C, cpul_peak 63.86 °C, gpu_peak 60.512 °C |
| `1797969165078625989-857e0465` | 2026-12-22 | 3-1 | `b298b57bd87c` | returned | passed | run_total 82.974 s, paired 60000 wakes, matched 60000 commands, skipped 0 releases, late 0 commands, adc_min 4090, adc_max 4095, command_min -128, command_max 600, wake_p50 1.375 µs, wake_p9999 5.542 µs, wake_max 6.917 µs, wake_over_10us 0 wakes, store_p50 30.125 µs, store_p9999 103.208 µs, store_max 135.833 µs, intervals 60, min_cpu7_register_batches 3721, streams 6.59 GB/s, chase_mean 1131.5 ns, gpu 3601.2 jobs/s, npu 86660.4 jobs/s, thermal_rows 481, cpub_peak 60.14 °C, ddr_peak 54.622 °C, npu_peak 53.444 °C, cpul_peak 59.83 °C, gpu_peak 55.986 °C |
| `1797990247906639000-dd212c2c` | 2026-12-23 | 3-1 | `3016d7520d6d` | returned | passed | run_total 83.127 s, paired 60000 wakes, matched 60000 commands, skipped 0 releases, late 0 commands, adc_min 4091, adc_max 4095, command_min -175, command_max 250, wake_p50 1.292 µs, wake_p9999 5.458 µs, wake_max 6.042 µs, wake_over_10us 0 wakes, store_p50 50.125 µs, store_p9999 298.625 µs, store_max 306.292 µs, intervals 60, min_cpu7_register_batches 3702, streams 6.59 GB/s, gpu 3599.9 jobs/s, npu 86822 jobs/s, thermal_rows 481, highest_temperature 55.924 °C |
| `1798001529039858603-2744ad4f` | 2026-12-23 | 3-1 | `84e71c4b5e65` | returned | passed | run_total 82.136 s, on_time 1800 frames, late 0 frames, dropped 0 frames, failed 0 frames, oldest 19749.8 µs, oldest_wake 1.958 µs, oldest_decode 13472.3 µs, oldest_scale 2834.88 µs, oldest_pack_check 494.583 µs, oldest_infer 2946.04 µs, matched 60000 commands, skipped 0 releases, late_store 0 commands, control_wake_max 1.208 µs, control_store_max 80.292 µs, gpu 533954 jobs, gpu_gap_max 221 µs, warm_ledger 9.20494e+07 bytes, warm_heap 269072 bytes, warm_c_heap 0 bytes |
| `1798066857797563183-a2b2ca13` | 2026-12-23 | 3-1 | `d6885c7a56a1` | returned | passed | run_total 82.164 s, on_time 1800 frames, late 0 frames, dropped 0 frames, failed 0 frames, oldest 19707.8 µs, oldest_wake 2 µs, oldest_decode 13429.5 µs, oldest_scale 2833.21 µs, oldest_pack_check 494.75 µs, oldest_infer 2948.29 µs, matched 60000 commands, skipped 0 releases, late_store 0 commands, control_wake_max 1.542 µs, control_store_max 80.333 µs, gpu 534480 jobs, gpu_gap_max 216 µs, warm_ledger 9.19634e+07 bytes, warm_heap 272432 bytes, warm_c_heap 0 bytes |
| `1798069011948862428-45200339` | 2026-12-23 | 3-1 | `c4fd6fb613a6` | returned | passed | run_total 82.048 s, on_time 1800 frames, late 0 frames, dropped 0 frames, failed 0 frames, oldest 19700.1 µs, oldest_wake 1.833 µs, oldest_decode 13429.3 µs, oldest_scale 2824.08 µs, oldest_pack_check 494.5 µs, oldest_infer 2950.38 µs, matched 60000 commands, skipped 0 releases, late_store 0 commands, control_wake_max 1.208 µs, control_store_max 79.458 µs, gpu 534517 jobs, gpu_gap_max 217 µs, warm_ledger 9.19634e+07 bytes, warm_heap 272432 bytes, warm_c_heap 0 bytes |
| `1798069706658523291-b7c7e792` | 2026-12-23 | 3-1 | `5e1cd4ba70ff` | returned | passed | run_total 82.12 s, on_time 1800 frames, late 0 frames, dropped 0 frames, failed 0 frames, oldest 19698.4 µs, oldest_wake 1.792 µs, oldest_decode 13418.7 µs, oldest_scale 2834.12 µs, oldest_pack_check 495.75 µs, oldest_infer 2948.04 µs, matched 60000 commands, skipped 0 releases, late_store 0 commands, control_wake_max 1.208 µs, control_store_max 79.875 µs, gpu 534518 jobs, gpu_gap_max 218 µs, warm_ledger 9.19634e+07 bytes, warm_heap 272432 bytes, warm_c_heap 0 bytes |
| `1798072919491888408-3e0859c0` | 2026-12-24 | 3-1 | `0da9f2f87fec` | returned | passed | run_total 82.104 s, on_time 1800 frames, late 0 frames, dropped 0 frames, failed 0 frames, oldest 19560.8 µs, oldest_wake 2.417 µs, oldest_decode 13282.6 µs, oldest_scale 2830.5 µs, oldest_pack_check 494.417 µs, oldest_infer 2950.79 µs, matched 60000 commands, skipped 0 releases, late_store 0 commands, control_wake_max 1.583 µs, control_store_max 79.083 µs, gpu 534439 jobs, gpu_gap_max 217 µs, warm_ledger 9.19634e+07 bytes, warm_heap 272432 bytes, warm_c_heap 0 bytes |
| `1798084622669986235-eeb42ba5` | 2026-12-24 | 3-3 | `0d162ae9cfda` | returned | passed | run_total 82.238 s, frames 3600, processed_fps 60, dma_drops 0, sequence_gaps 0, worst_frame 3903.08 us, pack_to_submit 955.333 us, inference 2947.75 us, gpu_jobs 541129, gpu_max_gap 218 us, control_samples 60000, late 0, control_max 80.417 us |
| `1798087655364992344-1591ce98` | 2026-12-24 | 3-3 | `bd604181397f` | returned | passed | run_total 81.219 s, frames 3600, processed_fps 60, dma_drops 0, sequence_gaps 0, worst_frame 3981.92 us, pack_to_submit 1033.96 us, infer 2947.96 us, gpu_jobs 541130, gpu_max_gap 218 us, control_samples 60000, late 0, control_max 79.792 us, warm_ledger 8.7593e+07 B, heap 272432 B, c_heap 0 B |
| `1798090170833024349-fc411930` | 2026-12-24 | 3-3 | `961335edf1b2` | returned | passed | run_total 81.309 s, frames 3600, dma_drops 0, sequence_gaps 0, worst_age_us 3999.58, worst_frame_handoff_us 47.792, control_stores 60000, store_max_us 79.542, gpu_jobs 541130, gpu_gap_us 218 |
| `1798133956305041471-92af4051` | 2026-12-24 | 3-3 | `b1020d451f29` | returned | passed | run_total 81.204 s, frames 3600, dma_drops 0, sequence_gaps 0, worst_age_us 4027.5, worst_frame_handoff_us 42.417, control_stores 60000, store_max_us 80.292, gpu_jobs 540984, gpu_gap_us 217 |
| `1798178823529631250-b2679401` | 2026-12-24 | 3-1 | `10fb8b45e43c` | returned | passed | run_total 82.445 s, commands 60000, control_late 0, control_max 80.75 us, wake_max 1.25 us, frames 1800, frame_max 19.557 ms, gpu_jobs 534358, gpu_gap 217 us |
| `1798180829965420893-6acc0ecb` | 2026-12-24 | 3-1 | `d5511d9e654c` | watchdog-reset | passed | run_total 21.763 s, window 500 ms, observed_age 513 ms, detection_lag 13 ms, worker_token 2 |
<!-- evidence-table:end -->
