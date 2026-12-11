# Scheduler tick and wake timing remain above target

**Status: implemented.**

The A733 latency diagnostic completes all eight cores' samples. With `top`
active on CPU0 and streaming on CPUs 4–7, a diagnostic using L3 partition
`0x1e` and omitting IRQ FP saves met the secondary-core wake bar after
moving CPU5 to its local timer. The bar uses the largest busy wake of each
core across three runs. Shipped images leave L3 unpartitioned. The separate
10 kHz control run used Mimus without four-core streaming. Control jitter
with streaming and worst-case task-wake latency remain open.
[Scheduler board records](../evidence/scheduler.jsonl)

The shipped exception settings leave L3 unpartitioned and save IRQ FP
state. Under these settings and the same local-timer workload, removing
redundant IRQ stack traffic and narrowing the local PMR restore met the +1 µs
bar on all seven secondary cores. Refer to the scheduler status for CPU0 and
per-core changes.
[Scheduler timing scope](scheduler.md)

### A76 memory traffic lengthens A55 wake tails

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

### CPU0 one-shot timer wakes

In the board comparison of CPU0 timer modes, one-shot reduced quiet PPI30
interrupts from 100 to 10 per 100 ms. Three periodic runs passed the
measurement checks. Across the two accepted one-shot runs, CPU3
rose from 9.375 to 10.917 µs and CPU4 rose from 34.917 to 35.958 µs.
Both exceeded the +1 µs allowance. The third one-shot run returned
normally after a 4.426 ms CPU0 wake. The decoder rejected the four
missing sample periods. The trace places 4.362 ms of that wake
before timer dispatch. [Scheduler board records](../evidence/scheduler.jsonl)

**Board-qualified scope:** GPU and NPU completion wake latency, from the completion interrupt handler's entry to the waiting task running, in one returning image on port 3-1 (entry `1794707177945351013-cb244af9`): alone, with both devices running, and with five CPU workers streaming.

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| Eight-core CPU latency diagnostic | implemented | 64 idle and 128 busy wakes per core; normal return | `1794497365941804086-44d410dc`; [measurement record](../evidence/scheduler-latency-measurement.jsonl) |
| A55 C self-selection | measured; full dispatch remains open | 3 to 15.792 µs in retained PMU windows | same record |
| One control-record body | measured; full batch remains open | 3.125 to 20.375 µs | same record |
| Instrumented CPU0 whole tick | open | 165.917 µs; a separate sample has 74.88 percent backend stalls | same record |
| Cause of CPU0 tick stalls | measured | A busy tick averages 314,510 cycles and 220 attributable L3 refills against 36,541 cycles and one refill when idle, about 1,268 cycles per refill; SGI segments take 2.2 percent of a tick; one line transfer costs 142.5 to 153.5 cycles | `1794504237145636168-9aa4ebd9`, `1794502169612799798-8aea3851`; [cause capture](../designs/scheduler-latency-measurement.md#cause-capture-separates-release-barrier-and-line-transfer-costs) |
| CPU0 busy tick after the footprint cuts | measured; still above target | 212,455 cycles and 140.1 L3 refills per busy tick, from 314,510 and 220.2; CPU0's longest busy wake 228 µs, from 305 µs; no L3 partition scheme is configured (`CLUSTERPARTCR_EL1` 0 on every core) | `1794508626388886966-ae6d2457`; [footprint budget](../../checks/tick-footprint-budget.json) |
| CPU0 busy tick with streaming on CPUs 4-7 and an L3 way group private to CPUs 0-3 | measured; prediction missed at the L3 refills | 60,519 cycles and 20.3 L3 refills per busy tick, from 76,410 and 26.5 with isolation alone; CPU0's own release still 6,624 cycles; CPU0's longest busy wake 69.5 µs, from 93.1 µs; streaming sweeps 3.6 percent fewer | `1794605350026314973-495cffbe`; [partition result](../designs/scheduler-realtime.md#an-l3-partition-would-keep-the-real-time-cores-lines-in-the-shared-cache) |
| CPU0 busy tick with one cache line per core for the current-task array, on the partition image | measured; prediction missed at the whole tick's L3 refills | CPU0's own release 4,719 cycles and 1.63 L3 refills, from 6,624 and 2.71; whole busy tick 59,148 cycles and 20.14 refills, from 60,519 and 20.3; the removed refill came from the latency fixture's read of a line that CPUs 5-7 wrote | `1794609985926933617-7e0a73a4`; [line-per-core result](../designs/scheduler-realtime.md#each-cores-current-task-has-its-own-cache-line) |
| CPU0 busy tick with streaming confined to CPUs 4-7 | measured; still above the idle tick | 76,410 cycles and 26.5 L3 refills per busy tick, from 212,455 and 140.1 with every core streaming (idle tick 33,304); CPU0's longest busy wake 93.1 µs, from 228 µs | `1794597393456307577-46a485eb`; [isolation result](../designs/scheduler-realtime.md#real-time-cores-may-need-to-exclude-streaming-work) |
| Retained mask interval after scheduler start | open | 86.250 µs on core 4 against 25 µs | same record |
| Kernel task-lock wait | measured below budget; worst case unqualified | 9.792 µs against 25 µs | same record |
| CPU0 busy task wake | open | Maximum 210.417 µs; 10 µs 99.99th-percentile target unqualified | same record |
| GPU and NPU completion wake latency ([design](../designs/concurrent-accel.md)) | qualified on the board | p50 / p99 / maximum, budget 1,000 µs each. GPU: alone 2.04 / 2.63 / 3.08 µs, with the NPU 2.38 / 3.04 / 3.21 µs, with streaming 6.04 / 10.54 / 17.04 µs. NPU: alone 2.88 / 2.96 / 5.92 µs, with the GPU 2.88 / 3.13 / 7.29 µs, with streaming 3.63 / 5.79 / 9.96 µs. 2,000 GPU and 4,000 to 13,064 NPU samples per phase | `1794707177945351013-cb244af9` |
| Busy wake of CPUs 1-7 under a cap on CPU bandwidth ([design](../designs/concurrent-accel.md#a-60-cap-on-cpu-bandwidth-adds-no-wake-time-on-cores-1-7)) | measured; the bandwidth queue model is rejected | A limiter on both CPU bridges cut streaming on CPUs 4-7 from 7.6 to 3.0 GB/s. The mean busy wake changed by -0.18, -0.60 and -0.35 µs on CPUs 1-3, against +4.5 to +5.0 µs predicted, and fell by 2.4 and 3.0 µs on CPUs 4 and 5 | `1794752040047726287-79c1bfad` |
| Busy wake of CPUs 1-7 with NPU jobs on CPU0 ([design](../designs/concurrent-accel.md#stage-3b-npu-jobs-on-the-service-core-add-no-wake-time-on-cores-1-7)) | measured; NPU traffic adds no wake time on cores 1-7 | With the NPU owner, its interrupt and its producer on CPU0 at 77,228 to 78,377 jobs/s beside streams on CPUs 4-7, the mean wake on CPUs 1-3 was 0.84, 0.66 and 0.53 µs shorter than with the NPU off (mean of three runs; threshold 0.5 µs longer); CPUs 4, 6 and 7 stayed inside their in-run null. The NPU ran 143,000 jobs/s alone, below the predicted 160,000 to 195,000, and lost 45.7% beside the streams. CPU0 sampled only its wakes from idle in these runs | `1794768349005512237-d9663a1e`, `1794768381004364085-1649bff4`, `1794768411282102304-ff080e61` |
| CPU0 busy wake while it runs NPU work ([design](../designs/service-placement.md#stage-3-the-board-measurement-shows-no-gain-from-spreading)) | measured | The diagnostic samples every busy-phase release of CPU0, including those that preempt the NPU owner or producer. Maximum 41.92 µs with NPU jobs and 34.00 µs without, apart from the first busy wake (60.50 µs); means 27.7 to 28.3 µs with NPU jobs and 20.8 to 22.7 µs without. Services spread over cores 0, 4 and 5 change the means by under 0.4 µs | `1796746479575076983-c23a6ee1`, `1796746532382002926-7c8900ed` |
| DMA completion timing | open | Unmeasured (budget 250 µs) | none |

Entry `1794497365941804086-44d410dc` used cached table walks and CPU clocks
of 1794 MHz and 2002 MHz. Its retained PMU windows show zero data and
instruction TLB walks. The 165.917 µs tick, 210.417 µs wake and 86.250 µs
mask interval describe that earlier instrumented profile. Its tick
released all eight wake tasks. The aggregate CPU0 mask maximum begins
before the scheduler starts.

## Open work

1. Shorten CPU0's instrumented tick while preserving its eight periodic latency-fixture notifications, deadline handling and equal-priority slicing.
2. Bound masking after scheduler start, including initialization, frame restoration and the final recorder boundary.
3. Reduce the cache lines CPU0 touches per tick further. The stalls follow refills of lines that the busy memory traffic evicts, at about 1,270 cycles per L3 refill. Seven footprint cuts, held by `checks/tick-footprint-budget.py`, removed 80 refills per busy tick (entry `1794508626388886966-ae6d2457`); the remaining remote-release work is the next target. Preserve task lifetime, affinity and priority order.
4. Qualify lock-wait bounds under contention independently of diagnostic wrapper overhead.
5. Run the combined CPU and DMA image after the thermal-readiness fix and independently established DMA authority.
6. Measure DMA completion timing; physical DMA cleanup is unqualified. The DMA wake path takes two task hops and a 1 ms fallback poll ([concurrent design](../designs/concurrent-accel.md#stage-2-dma-completion-timing)).
7. Meet the partitioned scheduler's 25 µs masking budget. Self-suspension publishes before masking and changes only the caller's local state before saving its frame and selecting a replacement; it drains no controls. Other maintenance admits interrupts during control preparation and attempts at most sixteen distinct records per entry. Masked spans still exceed the budget. With cached table walks, PMU windows measure A55 self-selection at 3 to 15.792 µs, general selection at up to 31.667 µs and control bodies at 3.125 to 20.375 µs. These component observations cannot bound a full maintenance batch. Every retained target window reports zero data and instruction TLB walks. Nearly equal selection refill counts accompany substantially different durations, leaving the cause of the stalls unresolved. [The scheduler timing records](../evidence/scheduler-latency-measurement.jsonl), entry `1794497365941804086-44d410dc`, qualify the image, counter banks and measurement boundaries.
8. Qualify task-lock wait and its cause at the actual FIFO reservation. The cached-walk PMU diagnostic observes a public maximum of 9.792 µs against 25 µs. This observation does not identify the maximum's cause or establish a worst-case bound. Startup timing after the scheduler running flag remains unqualified because the recorder omits assembly work and some mask boundaries.
9. Measure enough wake samples to qualify the 10 µs 99.99th-percentile
   target. The 128 busy samples per core support a maximum comparison.

10. Measure quiet-state NPU mailbox and completion delivery with the [notification and precise-deadline waits](../designs/npu-owner-events.md). The finite recognition record has zero idle timer wakes; its request notifications do not measure an unloaded owner's rate.

11. Find the per-job cost that holds the NPU at 143,000 jobs/s with its owner on CPU0, against 177,768 with the owner on CPU1 in stage 1: 6.99 against 5.63 µs per job, with a 0.03% spread over three runs. The candidates are CPU0's other work (its tick releases two cores, and the OS services run on it) and the latency diagnostic's per-interrupt traces; a run of the same image without the traces separates them.

12. Land the stage 3b branch, `work/npu-vehicle-1115`: the NPU vehicle image, the placement fix, the owner-placement check and this record (commit 08ba0eae7 and its parking note). Its integration gate on 08ba0eae7 passed every selected step except `checks/radio-result-channel.py`. On the branch's base, bringup at 9f231956e, that check builds access-point entries with SSID bytes, which `tools/radio_result.py` refuses; bringup changed the check in 827822714, and no file of the branch touches the radio. The next steps: merge bringup into the branch, run the integration gate with `--affected bringup..HEAD`, and land the gated tip.

## Evidence

Board results are records in `docs/evidence/latency.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-latency-20261101.md).

<!-- evidence-table:begin -->
15 records in `docs/evidence/latency.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
