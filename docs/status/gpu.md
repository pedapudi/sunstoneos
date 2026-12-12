# GPU

**Status: implemented.**

The PowerVR firmware lifecycle, queues, compute jobs, local memory and recovery paths have software evidence. Recognition on the GPU is slower than on the CPU alone.

**Software evidence:** host, emulator, source.

**Board-qualified scope:** Firmware lifecycle, finite queue workloads and one
reference recognition input, including exact FP32 sums; four changed-input
generic local-memory GEMMs pass on port 3-1. A zero-element vector shader
completes 20,064 jobs per measured input on port 3-3 (submission median 3.833 us
on the admitted ring). General GPU coverage remains unqualified.

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| Firmware lifecycle, finite queue workloads, recovery paths | qualified on the board | Normal retirement on ports 3-1 and 3-3 | [gpu.jsonl](../evidence/gpu.jsonl); [gpu-compute-queue.md](../designs/gpu-compute-queue.md) |
| Reference recognition input with exact FP32 sums; four changed-input local-memory GEMMs | qualified on the board | Port 3-1 | [gpu.jsonl](../evidence/gpu.jsonl); [gpu-compute-local-memory.md](../designs/gpu-compute-local-memory.md) |
| Caller-side submission and interrupt completion | qualified on the board | 20,064 jobs per input; submission median 3.833 us; round trip about 104 us; budgets unmet | [gpu-fast-path.md](../designs/gpu-fast-path.md) |
| Vulkan compute, transfer and consecutive command-buffer batching | qualified on the board | Exact filter at 1.340 GMAC/s, with 40 jobs and five KICKs; exact two-job compute-to-transfer | [Vulkan compute throughput](../designs/gpu-vulkan-on-board.md#vulkan-compute-throughput) |
| Queue programs that receive their arguments in registers once per task (inline argument ABI) | one-element add qualified on the board; four-elements-per-lane add host-tested | One-element add on port 3-1: exact outputs over 11 jobs, median 119 µs per job against 120 µs per lane; the four-elements-per-lane add's inline form ships only in the GPU-width build of accel-overlap and has not run, so it qualifies the next time that build runs | [gpu-compute-queue.jsonl](../evidence/gpu-compute-queue.jsonl); [gpu-compute-queue.md](../designs/gpu-compute-queue.md#programs-keep-the-compilers-two-pointer-register-layout) |
| OS owner notifications and precise deadlines | one native lifecycle session passes | Ten owner cycles and one peer job; modeled quiet owner: 1,000 to zero wakes/s; physical counters span the whole lifecycle | [Owner waits](../designs/gpu-owner-events.md), [owner evidence](../evidence/gpu-owner-events.jsonl) |
| Recognition on the GPU | qualified on the board | 327.476 ms against 135.474 ms CPU-only, 33.5 percent of the linear work on the GPU | `gpu-recognition-vs-cpu-only` |
| Recognition placement, hook and bounded replies | host-tested | Modeled 0.818 s against the 0.4435 s goal | [gpu-recognition.md](../designs/gpu-recognition.md); [gpu-recognition-wait.md](../designs/gpu-recognition-wait.md); [recognition-dispatch.md](../designs/recognition-dispatch.md) |
| Composition with CPU clocks, eight workers, NPU and resident card | host-tested | No hardware run | [gpu-cpu-clock.md](../designs/gpu-cpu-clock.md); [gpu-eight-workers.md](../designs/gpu-eight-workers.md); [os-gpu-npu.md](../designs/os-gpu-npu.md); [resident-gpu.md](../designs/resident-gpu.md) |
| Operating-point change (600 and 1008 MHz) | host-tested | Three firmware commands per transition | [gpu-performance.md](../designs/gpu-performance.md) |
| GPU-master traffic counters | host-tested | No board result | [gpu-nsi-traffic.md](../designs/gpu-nsi-traffic.md) |
| CPU and GPU split of each linear call | modeled | 1.75% predicted saving with ideal overlap at the measured packed replay rate. CPU-only stays selected. | [CPU placement](../designs/gpu-operand-layout.md#cpu-placement-bound) |
| Replay of recorded Vulkan frames (render path) | one triangle qualified on the board, 100 frames per render target | 64 x 64 triangle: last image inside the exact model and identical to llvmpipe, all 100 images identical; per frame on a built target 400 µs median (495 µs maximum) from kick to completion read and 0.59 ms median (0.69 ms maximum) per call; 8.7 ms to build the target, 0.46 ms to release it; free-list growth host-checked only | [gpu-graphics.jsonl](../evidence/gpu-graphics.jsonl); [gpu-graphics.md](../designs/gpu-graphics.md#the-board-stage-needs-a-render-path-in-the-os-image) |
| Firmware objects and Mesa synchronization | One allocated render target and ordinary FENCE equality verified on the A733. Concurrent targets, identity-routed growth and reset, and C translation for all three engines have host checks. | With the word at 2, a wait for 2 took 418 µs. A wait for 1 finished 283 µs after the CPU released it. The GPU receipt counted three frames. | [FENCE evidence](../evidence/gpu-vulkan-on-board.jsonl), [Mesa port](../designs/gpu-vulkan-on-board.md) |
| Sustained concurrent workloads, stuck-device recovery, thermal throttling, critical-temperature protection, general graphics | open | None | None |

## Compute roofline

The GPU is an Imagination BXM-4-64 MC1 (BVNC 36.56.104.183): one cluster, one shader core of 16 ALU pipelines, each with two FP32 multiply-add units. The vendor rates it at 64 FP32 and 128 FP16 operations per clock. At the driver's 1008 MHz (`include/a733_gpu_opp.h:12`) the FP32 peak is 32.3 billion multiply-accumulates per second (GMAC/s) and the FP16 peak is 64.5 GMAC/s. Eight CPU cores compute recognition's linear layers at 30.4 GMAC/s, so the GPU's FP32 peak is 1.06 times the CPU rate.

The 32-bit DRAM at 2040 MHz transfers at most 16.32 GB/s. One CPU core
reads 14.8 GB/s. Every recognition shape reuses each weight byte over
90 or more rows, giving 22 to 56 MACs per byte of unique traffic. That
traffic fits at the phase-0 issue ceiling if each byte is transferred
once. The layout still pays for repeated device accesses and
coefficient-store service.

The recognition reference reaches 2.61 GMAC/s with the pinned integer shader on its original job shapes. The factors for that reference multiply as follows:

| Stage | Rate (GMAC/s) | Factor | Cause and source |
| --- | ---: | ---: | --- |
| FP32 peak | 32.3 | | 16 pipelines, two multiply-adds each, 1008 MHz |
| Pinned compiler issue limit | 16.1 | 2.0 | Mesa's PCO compiler (revision `86c7176d`) places one instruction in each instruction group (`pco_group_instrs.c:212-215`) and maps a multiply-add to phase 0 only (`pco_map.py:1947-1958`). The instruction set also encodes a phase-1 multiply-add (`pco_map.py:925`) that the compiler never emits. |
| Shader instruction count | 4.78 | 3.4 | The exact int16-by-int8 shader spends 216 instruction groups per 64 multiply-accumulates per lane, mostly unpacking bytes and half-words, address arithmetic and loads (mimus `docs/sunstoneos-gpu-device-execution.md`). |
| Per-job dispatch | 4.44 | 1.08 | 148 jobs at the 104 µs empty-job interval take 15.4 ms of the 216.7 ms device time. |
| Remaining stalls | 2.61 | 1.7 | Load waits, occupancy and row padding to multiples of 16; no measurement separates them. |

Exact integer sums cannot use the FP16 rate: an int16 activation does not fit the 11-bit FP16 significand, and the pinned compiler has no FP16 sum-of-products instruction. With exact sums the GPU therefore cannot exceed eight CPU cores on these shapes, so CPU-only recognition stays selected. Splitting each linear call between the CPU and the GPU at the 104 µs dispatch interval saves an estimated 3.9 percent of recognition time at the shader's issue limit, 9.9 percent at the compiler's limit and 14.7 percent at the FP32 peak. These estimates allocate the measured CPU time by multiply-accumulate count.

The firmware spends about 100 µs on each compute task, even for an empty kernel: 36-45 µs from KICK to job start and 62 µs from start to end. Disabling firmware clock gating and raising the context priority leave both intervals unchanged. A batched submission therefore chains its dispatches through the CDM control stream behind one KICK and one firmware task. On port 3-1 this costs 103.1 µs per job at one dispatch per submission, 15.0 µs per job at 8 and 3.72 µs per job at 64 (268,832 jobs/s). See [GPU fast path](../designs/gpu-fast-path.md#qualified-figures).

The PCO overlay pairs independent FP32 multiply-adds, removes the zero-width select for constant nonzero integer extracts and overlaps independent loads. The board fixture reaches 20.32 GMAC/s on the eight-chain FP32 kernel, 63.0% of FP32 peak. The full-range 128 × 128 × 1,024 integer fixture reaches 2.724 GMAC/s with coefficient staging, 16.9% of the single-phase integer issue bound. [PowerVR compute throughput](../designs/gpu-compute-throughput.md#issue-and-wait-limits)

The general co-issue grouper in the SDK's Mesa patches pairs float, integer, move, unpack and pack instructions across the three instruction phases. Paired multiply-add groups slow down when their six source reads collide in the unified store's eight banks, and loop-edge accumulator copies cost registers and therefore resident tasks. With bank-aware accumulator allocation, loop-edge copy coalescing and overlapped independent vector loads, port 3-1 measures a register-resident FP32 kernel at 24.61 GMAC/s against 13.65 with the unpatched compiler (1.80 times, 76.3% of FP32 peak) and the integer local-memory GEMM at 4.74 against 3.49 GMAC/s (1.36 times), with exact outputs. The 32-tap filter stays at 1.35 GMAC/s because its job is bound by dependent load waits. Vulkan and OpenCL FP16 vectors compile, and the unpack, pack and paired multiply-add groups they produce are bit-exact on the GPU over 163,840 binary16 results. The two-lane FP16 sum-of-products instruction stays unavailable because the pinned compiler does not encode it. [PowerVR co-issue](../designs/gpu-pco-coissue.md)

The exact replay of 148 recognition grids reaches 3.199 GMAC/s with
packed coefficients and default SLC caching. Expanding both operands and reading weights
directly cuts the issue count from 231 to 188 groups per 64 MACs,
yet lowers the board rate to 2.410 GMAC/s as coefficient traffic rises.
CPU-only placement remains selected. [Operand layout and CPU placement](../designs/gpu-operand-layout.md)

The SDK's GPU layout helpers convert operands once at model load into tile layouts for GEMM, convolution, element-wise and reduction shaders. On port 3-1 with the SDK compiler, the exact outputs run at 6.62 GMAC/s for FP32 GEMM, 7.77 for FP16 GEMM, 5.58 for int8 GEMM with exact sums, 4.69 for exact int32 GEMM, 5.08 for FP32 convolution and 5.50 for FP16 convolution. GPU reads reach 10.78 GB/s from the system-level cache and 5.05 GB/s streaming from DRAM, which bound kernels that do not reuse operands from local memory or registers. [GPU compute layout](../designs/gpu-compute-layout.md)

## Open work

1. Correct the queue-add submission expectation to schema `sunstone-board-expect-u32-v1` (12 output words and bounds), check it without USB, and request one new queued entry. Keep the failed entry as it is.
2. Run the built recognition image with the same model, input and placement as the 154-job baseline, then compare recognition time against the pinned baseline.
3. Calibrate the GPU-master traffic counters (`SUNSTONE_GPU_NSI_PMU`; host-checked, no board result) before reporting measured bytes.
4. Revisit the CPU and GPU split now that batched dispatch costs 15.0 µs per job at 8 per submission; the remaining condition is a shader at about 0.3 times the CPU rate per multiply-accumulate.
5. Select the fastest qualified shader; the shared byte-split screen is rejected (`gpu-shader-byte-split-screen`).
6. Qualify sustained concurrent workloads, arbitrary stuck-device recovery, thermal throttling, critical-temperature protection and graphics beyond the replayed triangle.
7. Qualify sustained notification-driven lifecycle, no-work idle rates and WFI residency. Preserve the registered GPU stop and returning failure proofs.
8. Make `-DSUNSTONE_GPU_SINGLE_CORE_APPLICATION=ON` configure on its own, or state what it needs: alone it stops with `Single-core GPU mode requires supervised compute or copied draw` (cmake/a733-gpu-application.cmake).

## Evidence

Board results are records in [gpu.jsonl](../evidence/gpu.jsonl); add one with `tools/evidence.py add`. Earlier prose evidence and the built images with their README paths are in [the historical log](../history/status-gpu-20261101.md#built-images-approvals-and-shared-files). Design records for the GPU designs are in `gpu-recognition.jsonl`, `gpu-recognition-wait.jsonl`, `gpu-compound-followup.jsonl`, `gpu-cpu-clock.jsonl`, `gpu-eight-workers.jsonl`, `gpu-exact-sum-caller.jsonl`, `gpu-nsi-traffic.jsonl`, `gpu-performance.jsonl`, `resident-gpu.jsonl`, `os-gpu-npu.jsonl` and `recognition-dispatch.jsonl` under `docs/evidence/`.

<!-- evidence-table:begin -->
57 records in `docs/evidence/gpu.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
