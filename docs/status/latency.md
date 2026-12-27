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

With a submission cutoff before NPU cache handoff, [replay on 3-1](../evidence/latency.jsonl)
matched all 1,800 frames within 19.629 ms and all 60,000 commands within
80 µs. The GPU verified 534,421 jobs with a maximum gap of 218 µs.
No frame expired in run `1798240552514655577-995c4d45`. The [host check](../../checks/npu-app-queue.c)
covers refusal at the cutoff.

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

With [automatic exposure and GPU command reuse](../evidence/latency.jsonl)
(`1798320214118551603-4eb0b4dd`), all 3,600 inferences and 60,000 control
updates met their deadlines. All commands matched replay. No frame was
lost. The longest frame took 4.011 ms from DMA interrupt to inference
result. The longest release-to-store time was 79.708 µs. The GPU completed
543,535 jobs and progressed every second. These measurements exclude
exposure time, actuator response and recognition accuracy.

In [two 1080p runs](../evidence/latency.jsonl) on 3-3, the GPU evaluated
512 three-joint actions per batch while ShuffleNetV2 ran on the NPU.
The 25 MHz profile yielded 1,764 frames in 60 s without drops. Changing
only the [sensor profile](../camera.md) to 24 MHz yielded 1,800 on time
with no sequence gaps. This supports the inferred input clock. The worst
DMA-to-result interval was 6.269 ms. All 60,000 ADC-to-memory updates met
their deadlines (maximum 76.458 µs). The GPU completed 80,545 batches at
Low priority with a maximum gap of 859 µs. Each winner matched the CPU.
The workload checked scheduling and ranking, without driving an actuator.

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
