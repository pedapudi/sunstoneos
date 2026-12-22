# GPU

**Status** — Native compute and offscreen graphics are implemented and
board-demonstrated for finite workloads. The OS links raw compute by default
and optionally links recorded-frame replay or the Mesa Vulkan service.
[Implementation and application interfaces](../gpu.md)

## Capabilities

| Capability | Board-demonstrated scope | Evidence |
| --- | --- | --- |
| Live clock and voltage selection | Port 3-3 switched from 1008 MHz at 960 mV to 600 MHz at 800 mV and back. All eleven jobs matched in one firmware session with the NPU stopped. The values are register readbacks. | [Comparison](../designs/gpu-performance.md#bench-comparison), [GPU runs](../evidence/gpu.jsonl) |
| Firmware lifecycle and normal retirement | Port 3-3 completed ten open/job/close cycles and one peer job with exact 65-element outputs, then shut off the GPU, parked the worker and restored the rails. Successful port 3-1 runs also verify native retirement. | [Owner lifecycle](../evidence/gpu-owner-events.jsonl), [GPU runs](../evidence/gpu.jsonl) |
| Raw compute ownership and visibility | Port 3-1 ran vector add with two contexts and a replacement generation, rejected overlapping output and stale handles, and returned three exact jobs. Cached mappings preserved visibility on rewritten inputs and across context replacement. A two-dispatch KICK published the exact first output while the second fence was still pending. | [Compute queue](../evidence/gpu-compute-queue.jsonl), [Cache visibility](../evidence/gpu-slc-coherence.jsonl) |
| Bounded failure handling | On 3-1, an injected timeout with a peer completion pending returned HANG to the owner and RESET to the peer. Both verified fresh 65-word jobs after restart. The [timeline check](../evidence/gpu.jsonl) `1797969279046215677-fa75de33` was inconclusive on whether the peer update became visible after admission closed. DMA activity at isolation remains unknown. A separate application-failure run on port 3-3 retired the GPU and accounted for an abandoned output. | [Timeout recovery](../evidence/gpu-slc-coherence.jsonl), [Failure return](../evidence/failure-return.jsonl) |
| Recorded Vulkan frame replay | A persistent 64 × 64 triangle target rendered 100 identical frames. The reported image matched llvmpipe byte for byte. Median kick to completion read was 400 µs and median call to return was 592 µs. | [Replay evidence](../evidence/gpu-graphics.jsonl) |
| Native Mesa Vulkan graphics | Port 3-1 alternated two live offscreen framebuffers with one draw in flight. Each image remained intact after drawing to the other. All 245,760 pixels across 60 frames matched llvmpipe. Pipeline compilation took 4.263 ms. Submit to fence took 633 µs at the median and 804 µs at most. | [Cube evidence](../evidence/gpu-vulkan-on-board.jsonl), [Cached buffers](../evidence/gpu-slc-coherence.jsonl) |
| Vulkan queue dependencies | On 3-1 the first draw in each pair waited on a timeline semaphore. All 30 first fences were pending before the other queue submitted its draw. Both fences completed, every timeline value matched and the board rendered 60 exact frames. The owner executes one GPU job at a time. | [Two-queue run](../evidence/gpu-vulkan-on-board.jsonl) `1797928303578387728-25ad1e8e` |
| Rendering with resident NPU inference | On 3-3 two queues rendered 21,600 frames while the NPU alternated between two speech inputs. Every pixel and all 10,800 outputs matched. The Vulkan timeline crossed 2³². Outstanding requests overlapped for 19.743 s during the 94.659 s run. The GPU shut off and the NPU stopped cleanly. | [Scope and timing](../designs/gpu-vulkan-on-board.md) · [Record](../evidence/gpu-vulkan-on-board.jsonl) `1797957654246664993-b95cc29b` |
| Vulkan recovery after an application pause | At a 44 °C CPU test trip on 3-3, the application paused between draw pairs while one NPU job finished. Both Vulkan queues resumed at the restored CPU rates. All 2,400 frames and 1,200 speech outputs matched. | [Cooling record](../evidence/gpu-vulkan-on-board.jsonl) `1797967938495681619-e7e0ee5b` |
| Vulkan admission during CPU cooling | On 3-3 the entry sample showed CPU-L throttling and the successful return sample showed NORMAL 168.597 ms later. The NPU completed a matching job in that interval. All 2,040 frames and 1,020 speech outputs matched. | [Admission record](../evidence/gpu-vulkan-on-board.jsonl) `1797969251142204379-9dc42682` |
| Native Mesa Vulkan compute and transfer | Port 3-1 ran one compute dispatch followed by a semaphore-ordered transfer. Both fences completed and all 100 reference words matched, including the 24-word copy and guards. The batched filter and a binary16 computation also produced exact results. | [Vulkan evidence](../evidence/gpu-vulkan-on-board.jsonl), [Binary16 evidence](../evidence/gpu.jsonl) |
| GPU, NPU and CPU concurrency | The GPU completed 217,322 small vector adds in one minute with five CPU streams and NPU ReLU. Each of the four final GPU slots matched. The service parked and powered off the GPU. The test kept both accelerator leases throughout the load. | [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Recognition compatibility | On 3-1 the pinned eight-worker build completed 336 GPU jobs on 512 frames with exact CPU-reference text and checksums. WAV parsing through formatting took 4,834.654 ms with scalar CPU checks. A separate Mimus build with NEON verification took 2,662.676 ms on the 512-frame input with all rows checked and zero fallback rows. | [Matched comparison](mimus.md) · [Cooperative program](../evidence/gpu-recognition.jsonl) |
| GPU power | The default point uses 1008 MHz and 960 mV. Port 3-1 verified the startup rail increase from 800 mV to 960 mV. Board receipts establish GPU shutdown and rail restoration for the named returning runs. | [Vendor point evidence](../evidence/gpu-vendor-default.jsonl), [Owner lifecycle](../evidence/gpu-owner-events.jsonl) |

Host checks cover live operating-point sequencing between 600 MHz at 800 mV
and 1008 MHz at 960 mV, owner notification and deadline races, Vulkan VM
edits and cleanup, multiple live render targets, free-list growth and
reset notification routing. The board test of the ordinary firmware FENCE
established equality on its shared word. The Vulkan service therefore
resolves timelines on the CPU and supplies firmware with binary fence
generations. Lifecycle wake counters span the full run. The quiet-phase
wake rate and core wait-for-interrupt residency remain unmeasured.
[Performance changes](../designs/gpu-performance.md),
[Owner waits](../designs/gpu-owner-events.md),
[Vulkan design](../designs/gpu-vulkan-on-board.md)

The inline argument ABI loads arguments into registers once per task. The
one-element vector add passed on port 3-1 through ten owner jobs and one
peer job. The [four-elements-per-lane program](../designs/concurrent-accel.md#arguments-once-per-task)
with inline arguments reached 1,179.3 jobs/s on port 3-1. A serial job took
886.8 µs, or 917.2 µs with output synchronization. The four final 1 MiB
slots matched all 1,048,576 sums. Intermediate outputs were overwritten.
[Record](../evidence/gpu.jsonl) `1797922227585944006-abfa87f0`. The 2.13 GB/s
measurement used per-lane argument loads in a different build.
[Inline arguments](../evidence/gpu-compute-queue.jsonl),
[Concurrent workload design](../designs/concurrent-accel.md)

## Compute roofline

At 1008 MHz the BXM-4-64 has a theoretical peak of 32.3 billion FP32
multiply-accumulates per second (GMAC/s), or 64.5 GMAC/s for FP16. The rates
below each apply to their named input and timing interval. The reference
recognition kernel needs exact sums for int16 activations and int8 weights.
A binary16 significand cannot represent every int16 activation. The FP16
peak therefore does not bound throughput for the exact recognition shader.
[Compute throughput](../designs/gpu-compute-throughput.md)

The empty-job benchmark measured 36–45 µs from KICK to job start and about
62 µs from start to end. Disabling firmware clock gating and raising context
priority left both intervals unchanged. Batching dispatches reduces how
often each submission pays that cost. [Dispatch timing](../evidence/gpu.jsonl)

With both accelerators running in the small vector-add and ReLU fixture,
adding 6.46 GB/s of CPU streaming reduced GPU throughput from 7,344 to
3,512 jobs/s and NPU throughput from 175,536 to 81,744 jobs/s. Worst
observed completion wakes under streaming were 17.042 µs for the GPU and
9.958 µs for the NPU. The larger-job comparison also showed substantial
rate losses under CPU streaming. Scheduling work that shares DRAM requires
measuring concurrent bandwidth as well as accelerator occupancy.
[Concurrent workload design](../designs/concurrent-accel.md),
[Concurrent workload evidence](../evidence/latency.jsonl)

| Workload | Measured on the board |
| --- | --- |
| Raw queue, count-zero vector shader | Port 3-1 measured 3.542 µs median submit and 103.667 µs median serial round trip. Chaining eight dispatches cost 13.058 µs per dispatch and chaining 64 cost 3.359 µs (297,751 dispatches/s). The separate eight-job vector check produced 520 exact output words in reverse collection order. [Fast path](../designs/gpu-fast-path.md) · `1797898471624297720-2aded398` |
| Register-resident FP32 and local-memory integer GEMM | The same-input compiler comparison on port 3-1 measured 24.61 versus 13.65 GMAC/s on the FP32 arithmetic kernel and 4.735 versus 3.49 GMAC/s on the integer fixture, with exact outputs. [Compiler evidence](../evidence/gpu.jsonl), [Co-issue design](../designs/gpu-pco-coissue.md) |
| Pre-tiled GEMM and convolution | Port 3-1 measured exact int8 GEMM at 8.078 GMAC/s with 66,048 sums checked, up from 7.173 GMAC/s in the matching fixture. The same run measured 9.158 GMAC/s for FP32 GEMM and 7.532 GMAC/s for the separate local-memory FP32 GEMM. Other exact tiled fixtures cover FP16 and int32 GEMM and FP32, FP16 and int32 convolution. Separate read probes measured 10.78 GB/s from system-level cache and 5.05 GB/s streaming from DRAM. [GPU runs](../evidence/gpu.jsonl), [Tiled layout](../designs/gpu-compute-layout.md) |
| Vulkan 32-tap RGBA filter | The same shader and input took 25.102 ms for 32 measured images with eight command buffers, and 23.569 ms with eight dispatches in one command buffer, both with one KICK per round. Outputs were exact. The latter rate is 1.424 GMAC/s. [Vulkan evidence](../evidence/gpu-vulkan-on-board.jsonl) |
| Recognition grid replay | The 148-grid replay used original model weights and deterministic synthetic signed activations. The packed variant with ordinary device caching took 176.722 ms, or 3.199 GMAC/s, with exact sums. Expanding both operands and reading weights directly took 234.573 ms, or 2.410 GMAC/s. This fixture measures queue and shader execution for fixed grids. [Replay evidence](../evidence/gpu-linear-replay.jsonl) |
| Recognition with recorded audio | In the matched reference timing comparison on port 3-1, GPU placement took 327.476 ms and CPU-only took 135.474 ms. The GPU did 33.5% of the linear work. CPU-only remains the selected placement. [Recognition comparison](../evidence/gpu.jsonl) |

The [queue benchmark](../designs/gpu-fast-path.md#qualified-figures)
reported 40,056 completions in both the application and the GPU owner,
with no busy retries. The GPU shut down and its worker parked. The
serial p99 of 109.167 µs exceeded the 50 µs goal. The depth-four
pipeline delivered 9,611 jobs/s against a goal of 10,000.

## Open work

1. Reduce queue wait time without bypassing any output checks. Qualify
   sustained recognition and recovery with the cooperative program.
2. Trace the Vulkan admission wait and wake during [CPU cooling](power-thermal.md)
   to verify that the task blocks inside the driver.
   Qualify clock changes with both accelerators active, critical shutdown and recovery from a GPU
   that cannot advance while traffic is outstanding. The forced timeout
   exercises a controlled missing-completion case. The code's retained failure
   path does not establish that all hardware faults can be isolated.
3. Exercise independent rendering under load, free-list growth and fault routing
   on hardware before qualifying mixed-engine workloads or connecting
   graphics output to a display. Measure quiet owner wakes and core idle
   residency in a dedicated window.
4. Calibrate the host-checked GPU-master traffic counters before using them
   to attribute stalls to measured bytes. [Traffic counters](../designs/gpu-nsi-traffic.md)

## Evidence

Board records name the workload, image, conditions, result and retirement
scope. [Evidence rules](../evidence.md), [GPU records](../evidence/gpu.jsonl)

<!-- evidence-table:begin -->
64 records in `docs/evidence/gpu.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `gpu-overlap-prediction` |  |  | `` | not-run | failed | gpu_rate 2.61 GMAC/s, cpu_rate_eight_cores 30.4 GMAC/s, rate_ratio 0.086 ratio, saving_no_overhead 4.08 ms, saving_no_overhead_share 3 %, saving_with_dispatch 2.78 ms, saving_with_dispatch_share 2 %, dispatch_interval 153 µs, threshold 5 %, revisit_rate_ratio 0.3 ratio, revisit_dispatch_interval 20 µs |
| `gpu-recognition-vs-cpu-only` |  |  | `` | returned | failed | recognition_gpu 327.476 ms, recognition_cpu_only 135.474 ms, gpu_linear_work_share 33.5 %, gpu_device_total 216.716 ms |
| `gpu-shader-byte-split-screen` |  |  | `` | not-run | failed | smallest_program 8368 B, program_limit 8128 B |
| `1793556885965480682-30338083` | 2026-11-01 | 3-3 | `c5c0dfd02b54` | no-return | failed | run_total 424.006 s |
| `1793558145641638619-38d15f35` | 2026-11-01 | 3-3 | `e120e5bb3a75` | returned | passed | run_total 69.53 s |
| `1793558247336076757-d91d1dbf` | 2026-11-01 | 3-3 | `aa310a26b5d7` | watchdog-reset | failed | run_total 65.286 s |
| `1793558556213820434-b15a959e` | 2026-11-01 | 3-3 | `d1885fa0d707` | returned | passed | run_total 64.464 s |
| `1793558596353360282-28c39811` | 2026-11-01 | 3-1 | `c6bc5b41d24c` | returned | passed | run_total 69.992 s |
| `1793558639545392070-81ba2729` | 2026-11-01 | 3-3 | `002aa7b4e94f` | returned | passed | run_total 64.651 s |
| `1793558732769026225-99c2d8da` | 2026-11-01 | 3-3 | `3f8392981f3c` | returned | passed | run_total 65 s |
| `1793558878520344931-0ec4f97b` | 2026-11-01 | 3-3 | `85f15e792e21` | watchdog-reset | failed | run_total 70.379 s |
| `1793559451655627386-914e388f` | 2026-11-01 | 3-3 | `793dab0a88f4` | watchdog-reset | failed | run_total 68.848 s, stop_phase 8 phase, stop_step 15 step, timeout_error 3 code |
| `1793560094069288734-8923c447` | 2026-11-01 | 3-3 | `727ce4bbf6f6` | returned | passed | run_total 66.774 s |
| `1793560272415337471-7f3b4f28` | 2026-11-01 | 3-3 | `9bfc97a7a416` | returned | passed | run_total 72.002 s |
| `1793560443073044909-2795e0f8` | 2026-11-01 | 3-3 | `1352dfc74887` | returned | passed | run_total 69.458 s |
| `1793560622000131271-53954059` | 2026-11-01 | 3-3 | `3a69b7709998` | returned | passed | run_total 70.126 s, gpu_jobs_completed 186 jobs |
| `1793560651607761780-3cb221f5` | 2026-11-01 | 3-1 | `1d169eb93ab4` | returned | passed | run_total 69.506 s, compute 444.437 ms, aggregate_kick_us 339.188 ms, jobs 154 jobs |
| `1793561022387122671-06be5388` | 2026-11-01 | 3-1 | `935573354591` | returned | passed | run_total 69.612 s, compute 448.492 ms, aggregate_kick_us 342.515 ms |
| `1793562362886636744-4b4fa9c2` | 2026-11-01 | 3-1 | `5fffc2831d89` | returned | passed | run_total 69.666 s, compute 444.063 ms |
| `1793562523846617254-42844119` | 2026-11-01 | 3-1 | `571bbf31e597` | returned | passed | run_total 70.92 s, compute 453.758 ms |
| `1793562798861818897-0827fa55` | 2026-11-01 | 3-1 | `db694df7c5ce` | returned | passed | run_total 69.932 s, compute 708.073 ms |
| `1793563069525024856-fae93123` | 2026-11-01 | 3-1 | `167ed18e056b` | returned | passed | run_total 69.568 s, jobs 154 jobs, compute 339.535 ms |
| `1793563416684239128-a996b815` | 2026-11-01 | 3-1 | `777d2b4b55aa` | returned | passed | run_total 69.995 s, compute 702.618 ms |
| `1793563721079634350-e908cac3` | 2026-11-01 | 3-1 | `8fbac6ef3883` | returned | passed | run_total 69.678 s, jobs 148 jobs, compute 333.483 ms |
| `1793563824693939001-7c9def1d` | 2026-11-01 | 3-3 | `ffa80959528c` | returned | passed | run_total 64.769 s |
| `1793563967717509980-ac170b9a` | 2026-11-01 | 3-3 | `ffa80959528c` | returned | passed | run_total 68.247 s, rtt_p50 104.458 µs, rtt_p99 121.083 µs, rtt_maximum 175.958 µs, submit_wall_p50 13.458 µs, submit_wall_p99 24 µs, submit_wall_maximum 75.5 µs, pipeline 9506.38 jobs/s |
| `1793563985616621662-f052bac6` | 2026-11-01 | 3-1 | `58305265a414` | returned | passed | run_total 72.232 s, compute 333.315 ms |
| `1793564152591260158-7b442d20` | 2026-11-01 | 3-1 | `62bd94efdb4f` | returned | passed | run_total 71.022 s, compute 327.617 ms |
| `1793564171325300569-9135052d` | 2026-11-01 | 3-3 | `ffa80959528c` | returned | passed | run_total 68.05 s, rtt_p50 104.417 µs, rtt_p99 120.792 µs, rtt_maximum 335.583 µs, submit_wall_p50 13.25 µs, submit_wall_p99 22.708 µs, submit_wall_maximum 76.5 µs, pipeline 9516.75 jobs/s |
| `1793564244209939257-9848a75a` | 2026-11-01 | 3-1 | `62bd94efdb4f` | returned | passed | run_total 70.818 s, compute 327.476 ms |
| `1793564362816985826-5f5fd2b5` | 2026-11-01 | 3-1 | `62bd94efdb4f` | returned | passed | run_total 69.506 s, compute 327.169 ms |
| `1793565561444800193-61cd0ed0` | 2026-11-01 | 3-1 | `6883e3180638` | returned | passed | run_total 70.14 s |
| `1793565751525688109-fee8241b` | 2026-11-01 | 3-1 | `4cdba9f5c009` | returned | passed | run_total 69.715 s, compute 497.222 ms, device 380.47 ms |
| `1793566402339564949-f2aad6a6` | 2026-11-01 | 3-1 | `dac4426c9f15` | returned | passed | run_total 17.016 s |
| `1793566602125877874-e604614d` | 2026-11-01 | 3-1 | `a816d8e295b4` | returned | passed | run_total 17.083 s |
| `1793567014678511403-498b089f` | 2026-11-01 | 3-1 | `77703b3cff35` | returned | passed | run_total 70.28 s |
| `1793567279428783460-552e5684` | 2026-11-01 | 3-3 | `9cb215e5134a` | returned | passed | run_total 64.686 s |
| `1793567368102223375-02dbc4e4` | 2026-11-01 | 3-3 | `9cb215e5134a` | returned | passed | run_total 66.926 s, rtt_p50 103.792 µs, rtt_p99 115.833 µs, rtt_maximum 247.958 µs, submit_wall_p50 3.833 µs, submit_wall_p99 11.25 µs, submit_wall_maximum 51.875 µs, pipeline 9539.78 jobs/s, irq_to_notification_return_p50 2.292 µs, irq_to_notification_return_p99 8.167 µs, irq_to_notification_return_maximum 118 µs, irq_to_wait_return_p50 3.417 µs, irq_to_wait_return_p99 11.333 µs, irq_to_wait_return_maximum 119.208 µs, irq_samples 10000 samples |
| `1793567400575391633-770ecbf2` | 2026-11-01 | 3-1 | `8cc4af2ddbc0` | returned | passed | run_total 70.548 s, compute 501.761 ms, device 384.985 ms |
| `1793567482542195083-8703e806` | 2026-11-01 | 3-3 | `93bd14285f91` | result-mismatch | failed | run_total 64.689 s |
| `1796895965976080167-c713f619` | 2026-12-10 | 3-1 | `53745476cd90` | returned | passed | run_total 21.355 s, rtt_p50 103.5 us, irq_to_notification_return_p50 4.792 us, irq_to_notification_return_p99 6 us, irq_to_notification_return_maximum 152.083 us, pipeline 9575.18 jobs/s |
| `1796895985250656318-68eed584` | 2026-12-10 | 3-1 | `55474b5811c7` | returned | passed | run_total 49.952 s, compute 1235.03 ms |
| `1796896122150278060-bab6fece` | 2026-12-10 | 3-1 | `4398816f4573` | returned | passed | run_total 20.911 s, irq_to_notification_return_p50 4.625 us, irq_to_notification_return_p99 14.042 us, rtt_p50 103.458 us |
| `1796896618589387531-fc82b0f4` | 2026-12-10 | 3-1 | `78f1c728eed2` | returned | passed | run_total 22.642 s, recoveries 1, peer_jobs 1, checksum 8840 |
| `1796951068182903285-b2530211` | 2026-12-11 | 3-1 | `0b6d1a4a709d` | returned | passed | run_total 27.662 s, rtt_p50 102.583 µs, rtt_p99 108.625 µs, submit_wall_p50 3.833 µs, submit_return_to_irq_p50 90.792 µs, irq_to_notification_return_p50 4.875 µs, irq_to_notification_return_maximum 15.792 µs, irq_to_wait_return_p50 7.958 µs, individual_pipeline 9655.75 jobs/s, paired_pipeline 12409.2 jobs/s, paired_gain 28.516 %, individual_pipeline_submit_wall 39607.8 µs, paired_pipeline_submit_wall 28216.3 µs, completed_jobs 30066 jobs, verified_words 130 words |
| `1796959219180315979-11ccdc10` | 2026-12-11 | 3-1 | `35a6881b64af` | returned | passed | run_total 23.334 s, completed_jobs 194 jobs, verified_words 130 words, complete_phase_samples 96 samples, ordinary_warm_rtt_p50 130.542 µs, timed_warm_rtt_p50 136.125 µs, warm_kick_to_kccb_lower_p50 27.083 µs, warm_kick_to_kccb_upper_p50 28.75 µs, warm_kick_to_pre_p50 42.646 µs, warm_kccb_to_pre_p50 14.754 µs, warm_pre_to_post_p50 61.714 µs, idle_reissue_gap_p50 1890.75 µs, idle_kick_to_pre_p50 36.722 µs, idle_kccb_to_pre_p50 15.021 µs, switch_kick_to_pre_p50 44.929 µs, switch_kccb_to_pre_p50 14.762 µs |
| `1797014810677471893-7e725019` | 2026-12-11 | 3-1 | `69e48a6d26e7` | returned | passed | run_total 25.729 s, serial_rtt_p50 103.1 µs, pipelined_per_job 103.8 µs, batch8_per_job 15 µs, batch64_per_job 3.72 µs, batch8_rate 66626 jobs/s, batch64_rate 268832 jobs/s, irq_to_wait_return_p50 6.708 µs, busy_retries 1 |
| `1797014866560074186-57edbfcc` | 2026-12-11 | 3-1 | `55d6b82a9d0e` | returned | passed | run_total 23.686 s, kick_to_pre_idle_p50 36.4 µs, kick_to_pre_warm_p50 44.6 µs, pre_to_post_p50 61.6 µs, ordinary_warm_rtt_p50 102.6 µs, cdm_running_before 32 /32 |
| `1797015642069763749-c088aef2` | 2026-12-11 | 3-1 | `98d613f839fd` | returned | passed | run_total 25.803 s, serial_rtt_p50 103.167 µs, batch8_per_job 15.009 µs, batch64_per_job 3.714 µs, batch64_rate 269265 jobs/s, busy_retries 0, irq_to_wait_return_p50 6.625 µs, submit_wall_p50 3.917 µs |
| `1797016034510873158-5925725e` | 2026-12-11 | 3-1 | `941d2283404a` | returned | passed | run_total 24.314 s, fp32_alu_unpatched 13.65 GMAC/s, fp32_alu_patched 19.21 GMAC/s, fp32_alu_speedup 1.408 x, integer_local_unpatched 3.49 GMAC/s, integer_local_patched 4.56 GMAC/s, integer_local_speedup 1.307 x, exact_fp32_words 131072, exact_integer_words 67584 |
| `1797016077016923447-8b50f9e0` | 2026-12-11 | 3-1 | `d75031859715` | returned | passed | run_total 44.083 s, verified_halfwords 163840, elapsed 1537 µs, jobs 5 |
| `1797018856661938876-d01b5c0d` | 2026-12-11 | 3-1 | `857991382e7a` | returned | passed | run_total 24.146 s, fp32_alu_patched 24.61 GMAC/s, fp32_alu_peak_share 76.3 %, fp32_alu_speedup 1.8 x, integer_local_patched 4.735 GMAC/s, integer_local_speedup 1.36 x |
| `1797018936764603183-2b75ca85` | 2026-12-11 | 3-1 | `9a39334e9a66` | returned | inconclusive | run_total 44.176 s, rate 1.348 GMAC/s, exact_words 1.31072e+06 |
| `1797019063711300153-8651211d` | 2026-12-11 | 3-1 | `843cfde2e6c3` | returned | passed | run_total 24.424 s, gemm_f32 6.62 GMAC/s, gemm_f16 7.77 GMAC/s, gemm_i8_f32_exact 5.58 GMAC/s, gemm_i32_exact 4.69 GMAC/s, gemm_f32_local 5.64 GMAC/s, conv2d_f32 5.08 GMAC/s, conv2d_i32_exact 3.55 GMAC/s, conv2d_f16 5.5 GMAC/s, gpu_slc_read 10.78 GB/s, gpu_dram_stream 5.05 GB/s |
| `1797019104045361102-25adb198` | 2026-12-11 | 3-1 | `11c6fe2af096` | returned | passed | run_total 24.73 s, gemm_f32 2.42 GMAC/s, gemm_f16 7.67 GMAC/s, gemm_i8_f32_exact 5.07 GMAC/s, gemm_i32_exact 2.72 GMAC/s, conv2d_f32 2.64 GMAC/s |
| `1797057668141702478-fbaf4f9f` | 2026-12-12 | 3-1 | `2a75d01b691a` | returned | passed | run_total 24.419 s, gemm_i8_f32_exact 7.173 GMAC/s, gemm_i8_outputs_exact 66048, gemm_f32 9.132 GMAC/s, gemm_i32_exact 6.213 GMAC/s, conv2d_f16 7.142 GMAC/s |
| `1797062579904221309-5d1ac21a` | 2026-12-12 | 3-1 | `d96ddfd50d7a` | returned | passed | run_total 25.065 s, gemm_i8_f32_exact 8.078 GMAC/s, gemm_i8_outputs_exact 66048, gemm_f32 9.158 GMAC/s, gemm_f32_local 7.532 GMAC/s |
| `1797921291498875331-a5f34ad7` | 2026-12-21 | 3-1 | `e5378fcb4651` | returned | passed | run_total 18.699 s, pending_peer 11 µs, recoveries 1, verified_jobs 2, words_per_job 65 words, checksum 8840 |
| `1797922227585944006-abfa87f0` | 2026-12-21 | 3-1 | `1c918ddb1e15` | returned | passed | run_total 20.341 s, pipeline 1179.3 jobs/s, pipelined 1183 jobs, gpu_total 1191 jobs, npu_jobs 0 jobs, job 886.8 µs, synced 917.2 µs, checked 4 slots, slot_words 262144, mismatches 0 |
| `1797898471624297720-2aded398` | 2026-12-22 | 3-1 | `72ac5e20863e` | returned | passed | run_total 20.198 s, jobs 40056, verified_words 520, busy_retries 0, submit_p50 3.542 µs, submit_p99 4.25 µs, serial_p50 103.667 µs, serial_p99 109.167 µs, pipeline 9610.61 jobs/s, batch8_submit_per_job 0.851 µs, batch64_submit_per_job 0.716 µs, batch8_per_job 13.058 µs, batch64_per_job 3.359 µs, gpu_off 1 |
| `1797969279046215677-fa75de33` | 2026-12-22 | 3-1 | `12a12ffa9f95` | returned | inconclusive | run_total 19.401 s, mode 3, pending_peer 10 µs, recoveries 1, verified_jobs 2, words_per_job 65 words, checksum 8840 |
| `1797969966900002761-b67f740a` | 2026-12-22 | 3-3 | `ac4e243bda93` | failure-return | failed | run_total 19.527 s, retired 11 jobs, first_sample_delay 79757 µs, thermal_rows 8 rows, high_samples 5 samples |
| `1797970182646067696-4935ea70` | 2026-12-22 | 3-3 | `0d48d432fda2` | returned | passed | run_total 19.821 s, retired 11 jobs, gpu_high 1008 MHz, high_selector 960 mV, fresh_normal 9 rows, opens 1, recoveries 0, peak 32364 mC, high_reads 5, first_median 93 us, middle_median 92 us, last_median 94 us |
| `1797970214310431635-851a29e0` | 2026-12-22 | 3-3 | `0d48d432fda2` | returned | passed | run_total 19.665 s, retired 11 jobs, gpu_high 1008 MHz, high_selector 960 mV, fresh_normal 9 rows, opens 1, recoveries 0, peak 32612 mC, gpu_low 600 MHz, low_selector 800 mV, low_reads 2, high_reads 3, down_owner 26183 us, up_owner 26193 us, down_wall 26694 us, up_wall 27000 us, first_median 92 us, middle_median 114 us, last_median 91 us |
<!-- evidence-table:end -->
