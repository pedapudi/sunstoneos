# Concurrent GPU, NPU and CPU work in one OS image

The graphics processing unit (GPU) and neural processing unit (NPU) can
run together while the CPU handles [vision and control](#vision-and-control).

## Vulkan draws took longer to confirm during inference

On port 3-1 the [Vulkan cube](gpu-vulkan-on-board.md) rendered the same
30 pairs of frames with identical shaders, matrices and pixel references.
Every frame matched. Times below are medians from submission until the
application observed the draw’s completion fence. Percentages compare
each queue with the same queue rendering without inference.

| NPU work per pair | First draw (waits) | Second draw (signals) | [Board record](../evidence/gpu-vulkan-on-board.jsonl) |
| --- | ---: | ---: | --- |
| None | 1,496 µs | 1,145.5 µs | `1797928303578387728-25ad1e8e` |
| One Mimus speech subsampling tile | 1,796 µs (+20%) | 1,426 µs (+24%) | `1797955774100901580-bb9fcec5` |
| One ShuffleNetV2 inference | 1,907.5 µs (+28%) | 1,535.5 µs (+34%) | `1797954021670157014-fc942137` |

[The first draw](../../apps/vulkan-cube/cube.c) waits for the second queue
to signal a semaphore. The CPU checks the first fence before the second,
so the intervals overlap. To reproduce the medians, split
`decoded.frame_submit_to_fence_us` in each archived
`run/result.json` into even and odd indices starting at zero.

With either model every fence took longer to confirm, yet both fences
in each pair completed before the NPU interrupt. The timings include CPU
work and the OS builds differ, so the comparison cannot isolate memory
contention. The runs lack an inference-only baseline for NPU slowdown.

## Keep bulk memory work off the control core

In a [single boot](../evidence/latency.jsonl) (`1794707177945351013-cb244af9`),
concurrent execution cut GPU vector addition throughput by 23% and NPU
rectified linear unit (ReLU) throughput by 1% relative to each device alone.
Adding five CPU streams at 6.46 GB/s cut those rates by a further 52%
and 53% respectively. These percentages apply to the small test jobs.

In the [matched CPU7 comparison](../status/latency.md#cpu7-met-the-wake-target-with-a-register-workload-on-the-same-core),
replacing a lower-priority memory stream on the control core with arithmetic
cut wake latency at the 99.99th percentile from 17.875 to 5.292 µs.
Total CPU stream throughput rose from 6.36 to 6.60 GB/s. Exclude the
control core from [bulk worker affinity masks](../application-guide.md#separating-real-time-tasks-from-bulk-memory-work)
before considering a system-wide bandwidth limit.

## Shared hardware

The GPU and NPU share three clock-gating registers on the A733. Both rely on the PCK-600 power-controller clock (Real-time Clock Control Unit `R_CCU +0x1ac` bit 0). Their Advanced High-performance Bus (AHB) clock gates share Clock Control Unit (`CCU`) `+0x5c0` bits 6 and 7 (NPU then GPU), and their Memory Bus (MBUS) gates share `CCU +0x5e0` bits 18 and 16 (NPU then GPU). The [shared resource manager](../../drivers/gpu/a733_gpu_resources.c) keeps the PCK-600 clock enabled across device releases, and a platform register lock serializes read-modify-write updates to the keyed gate words so neither driver overwrites the other's bit. The [shared-owner host check](../../checks/accelerator-shared-owner.c) exercises both retirements and rejects any sequence that drops PCK-600 or clears the NPU AHB gate when the GPU closes.

## The combined order follows the vendor sequence

The vendor Linux kernel makes both accelerators' shared bus resources permanent before either driver probes.

- **Permanent AHB and MBUS gates.** The CCU driver registers the GPU and NPU AHB and MBUS gates with `CLK_IS_CRITICAL`, enabling them once at boot and never disabling them ([GPU reference, section 4](../reference-backsolve-gpu.md), [NPU reference](../reference-backsolve-npu.md)).
- **Permanent PCK-600 clock.** The PCK-600 driver writes every domain's delay row, marks each domain active, and enables the PCK-600 clock without a disable path.

SunstoneOS reaches the same steady state by leaving the gates and the PCK-600 clock enabled once the first accelerator starts and never clearing them at release. Unlike the vendor kernel, which enables everything at boot, SunstoneOS enables each gate on first device use, so starting the second device finds its gates already set and changes no bit. The vendor GPU driver also leaves `PLL_GPU0` (the GPU Phase-Locked Loop) running (`CLK_IGNORE_UNUSED`), whereas SunstoneOS disables `PLL_GPU0` on every GPU close. Stage 1 directly measures the effect of those `PLL_GPU0` transitions while NPU jobs execute.

## The manual warns against PLL transitions during use

The A733 User Manual V1.00, section 4.1.4.1 ("Generic PLL Frequency Modulation", under "PLL Disable", page 26), warns against toggling PLLs during operation.

> It is not suggested to enable or disable the PLLs during usage, as the PLL enable/disable will lead to the disturbance among PLLs, which will cause system instability. When the clock is not required, it is recommended to set the PLL_OUTPUT_GATE bit in the PLLx_CTRL_REG as 0.

SunstoneOS's GPU close sequence clears the output gate, lock enable, PLL enable, and Low-Dropout (LDO) regulator enable in four writes ([a733_gpu_power.c](../../drivers/gpu/a733_gpu_power.c)), and the open sequence reverses that order in ten writes. Stage 1 tests that transition directly with hardware instrumentation.

- **PLL watch reads.** An image built with `SUNSTONE_ACCEL_PLL_WATCH` reads `PLL_NPU` before and after every `PLL_GPU0` write inside the GPU platform register lock ([a733_gpu_platform_native.c](../../drivers/gpu/a733_gpu_platform_native.c)).
- **Completion readback.** The NPU completion path reads `PLL_NPU` again at the first completion following any `PLL_GPU0` write ([npu-queue.c](../../apps/os/npu-queue.c)).
- **Failure criteria.** The `pll` record stores the initial `PLL_NPU` word, the bitwise OR of every difference observed from it, the count of reads with the `LOCK` bit (bit 28) clear, and the site of the first mismatch. Any word difference, lock loss, or NPU output mismatch against the simulator reference immediately fails the run.

## Stage 1: GPU, NPU and streaming in one OS image

The [accel-overlap](../../apps/accel-overlap/README.md) benchmark spans both CPU clusters (six Cortex-A55 cores on CPUs 0–5 and two Cortex-A76 cores on CPUs 6–7).

- **GPU owner and service.** Core 6 runs the main task that owns the GPU queue and waits for completions. Core 0 handles GPU Interrupt Request 95 (IRQ 95) and runs the GPU service task.
- **NPU producer.** Core 1 runs the NPU producer task that owns the NPU queue and handles NPU IRQ 97.
- **CPU memory streams.** Cores 2, 3, 4, 5, and 7 each run a worker that reads, verifies, and rewrites 4 MiB of DRAM per sweep.

Five phases execute in order (GPU alone, NPU alone, both together, both with five CPU streams, and three GPU close-and-reopen cycles while NPU jobs stay in flight under streaming). Each of the first four phases runs a serial segment followed by a pipelined segment.

- **Serial segment.** The GPU executes 2,000 vector-add jobs one at a time with rotated inputs and full output checks. Concurrently, the NPU runs single rectified linear unit (ReLU) jobs (at least 4,000 and continuing until the GPU segment finishes), comparing every output against the simulator reference.
- **Pipelined segment.** Both devices run for one second at their declared queue depths (four GPU jobs and eight NPU jobs in flight), checking the final output of each GPU slot and the final NPU output after drain.

Both devices timestamp completions using the AArch64 virtual counter (`CNTVCT`). A job's wake latency equals the counter value when the waiting task returns minus the counter value at completion interrupt entry, recorded only when the task blocked before the interrupt arrived. GPU timestamps are stored in `gpu_queue_last_irq_counter` and `gpu_queue_last_wake_counter`, and NPU timestamps use `struct ss_npu_queue_wake` when built with `SUNSTONE_NPU_WAKE_TIMING`. Each distribution fills a 2-tick histogram up to 1.365 ms while recording the overflow count and exact maximum separately.

The benchmark finishes within 25 s and halts on the first output mismatch, `PLL_NPU` change or lock loss, or thermal throttle. The host decoder ([host.py](../../apps/accel-overlap/host.py)) verifies phase durations (under 3 s each), at least 1,000 NPU completions while a GPU job was in flight across the two overlap phases, `PLL_GPU0` write counts, wake sample counts, and top CPU operating points at start and end.

### Stage 1 predictions

Predicted wake latency from interrupt handler entry to waiting task execution appears below.

| Phase | p50 | p99 | Maximum |
| --- | --- | --- | --- |
| GPU alone | 2.5–4 µs | 8–15 µs | at most 150 µs |
| NPU alone | 1.5–4 µs | 4–12 µs | 10–80 µs |
| Both, no streaming | within 1 µs of alone | | at most 30 µs above alone |
| Both, with streaming | 0.5–3 µs above alone | | 40–250 µs |

With both accelerators and five CPU streams active, predicted throughput drops 0–15% for the GPU and 5–30% for NPU ReLU jobs relative to each device alone. The PLL watch expects 42 to 52 `PLL_GPU0` writes (14 writes per close-and-reopen cycle across three cycles plus initial power-on), with at least 21 occurring while an NPU job is in flight and zero `PLL_NPU` changes. At least 95% of serial GPU jobs and at least 50% of serial NPU jobs must produce a wake sample (a 5.5 µs ReLU job can finish before the producer blocks, producing no wake). [host.py](../../apps/accel-overlap/host.py) checks every metric against these bounds.

## Stage 1b: the loss follows the number of CPU streams

The small-job sweep compares accelerator throughput losses against dependent CPU load latency across different combinations of streaming cores. Both a shared DRAM bandwidth cap and unequal bus arbitration can reduce throughput, so the control phases test whether either simple model fits the board measurements.

### The vendor sets no quality-of-service value for these masters

The vendor Linux kernel, U-Boot, and `boot0` program no Quality of Service (QoS) priority, mode, or bandwidth limit in the A733 Sunxi Bus Interconnect (NSI) for the GPU (port 6), the NPU (port 18), or CPU ports 19 and 20. Because CPU DRAM traffic routes through the AXI-to-Host-Interface (`AXI2HIF`) bridges at `0x0a030000` and `0x0a040000` outside the NSI, NSI priority settings can arbitrate between the GPU and NPU without constraining CPU traffic. SunstoneOS matches the vendor's unconfigured interconnect defaults for all three masters.

### Sustained progress

The small sweep runs both accelerators alongside five CPU memory streams for 60 seconds, while keeping the four one-second control phases. It preserves the power sequence, clocks, and queue depths, rotates GPU inputs, invalidates the first NPU output byte before submission, and checks all four GPU slots plus the final NPU tensor after drain.

At each one-second boundary, the GPU caller records elapsed ticks, both accelerator completion counts, and five independent worker sweep counts. The final sample follows full queue drain and all five worker stop acknowledgments. Passing requires forward progress from all seven sources in every one-second interval, consistent final counts, and a complete OS thermal log. Comparing mixed-phase rates against the no-stream control in the same boot isolates contention. Recording whether a GPU job was queued at each NPU completion confirms concurrent outstanding work, though neither that counter nor one-second samples prove cycle-level overlap or rule out sub-second stalls.

Result format version 9 adds a 1 kHz real-time task at priority 5 sharing a core with a priority 2 memory stream, comparing Cortex-A55 on CPU4 against Cortex-A76 on CPU7 with the same five streams, local physical timers, and unpartitioned L3 cache (both cores avoid accelerator interrupts). Adding 1 ms before the first release keeps all 60,000 deadlines inside the load window. Expired slots are counted without replay. The harness measures wake latency and read completion from each scheduled release, tracking wakes above 10 µs and reads finishing at or after the next release separately, using 2-tick buckets for p99.99 and an exact counter for the 10 µs threshold.

The [General-Purpose Analog-to-Digital Converter (`GPADC0`) service](../os-device-services.md#gpadc0) follows A733 User Manual section 18.12.6.1. It shares the thermal clock reference, holds reset while gating the bus, releases reset, opens the bus gate, configures continuous sampling of the onboard voltage divider, enables conversion last, and masks the data interrupt after the first result. The proportional-integral (PI) control loop calls `ss_adc_read_fresh` through the core-0 owner, which clears pending status and blocks on the next conversion interrupt at each release (other modes return the latest cached sample). Closing the service reasserts reset and gates the bus before releasing the lease.

The [small sweep](../../apps/accel-overlap/README.md) can also keep the lower-priority task on CPU7 running register arithmetic while CPUs 2–5 stream DRAM. The `reg7` input times ADC read return, and the `pi7` input adds a PI control calculation and times completion of the command store in RAM via a store barrier followed by a serialized counter read. Because conversion completes between release and RAM store, that interval upper-bounds sample age at the command store, though the exact analog sampling instant is unknown. The host replays recorded ADC codes to verify every command, since no physical output pin is driven.

### Vision and control

[vision-control](../../apps/vision-control/README.md) keeps the GPU and NPU startup sequence above. In saved replay and USB camera modes, the producer on the NPU interrupt core opens the [2D graphics accelerator (G2D)](../g2d-os.md#vendor-sequence-and-the-native-diff) and [video engine (VE0)](../video-decode-os.md) once, waiting for each device to return surface ownership before reuse. A centered 896 × 896 crop scales cleanly by 4× to 224 × 224, and the CPU packs the full-range BT.601 output into three 224 × 224 `UINT8` Red-Green-Blue (RGB) planes. On saved frames, the producer verifies each tensor against an independent reference and clears both output bytes before NPU submission. Replay alternates desk and dog frames whose simulator reference outputs are `ff00` and `00ff`, catching any stale output from the previous frame (the model itself does not carry class-name metadata).

After two verified warm-up frames, replay runs 1,800 frame releases and 60,000 fresh ADC conversions over one minute. CPU7 runs the 1 kHz controller and CPU6 checks independent GPU vector sums. The longest gap without a verified GPU sum includes startup and final drain, and staying under 1 s satisfies the sustained-progress criterion. Frame age spans wake delay, decode and conversion, input verification, and NPU inference. Expired releases drop immediately to prevent backlog growth, and late results are counted separately from drops and device errors.

[Native replay](../evidence/npu.jsonl) on 3-3 (`1798662267916301545-93cec921`)
matched the original RGB and output reference digest. All 1,800 frames and
60,000 control samples met their deadlines while the GPU completed 534,549
jobs. The worst frame took 19.255 ms. The pack shrank from 970,752 to
937,984 bytes. Tensor storage grew from 1,097,728 to 1,216,512 bytes.

[USB mode](../../apps/vision-control/README.md#use-a-usb-webcam) starts GPU and control tasks once a camera frame arrives, reusing the first input buffer for each incoming Joint Photographic Experts Group (JPEG) frame and returning USB transfer ownership before submitting to VE0. Timing starts at USB frame assembly and includes worker wait and copy time, reporting the final two model output bytes without reference comparison.

[CAM1 mode](../../apps/vision-control/README.md#use-cam1) warms inference with two live Camera Serial Interface (CSI) frames. It needs only the model and source marker. The CPU [packs the tensor](../camera.md#applications-acquire-frames-from-the-dma-ring) directly from a centered Bayer crop and releases the camera buffer before submitting to the NPU. The OV5647 1080p mode uses the same 896 × 896 crop dimensions as replay. The [24 MHz profile](../camera.md#csi-d-phy-and-isp-support-remain-separate-implementation-requirements) targets 30 frames/s. At 3,840 bytes per active row, DMA writes about 124 MB/s. VGA uses a 448 × 448 crop. Timing begins at the CSI frame-done interrupt and includes worker handoff wait, excluding sensor exposure. Sequence gaps and driver drops are tracked separately. The [live board results](../status/latency.md) cover queue and handoff time through the RAM command store.

### Passive cooling with live queues

The optional passive-cooling trial lowers the CPU software thermal trip point to 44 °C using the [thermal owner's sensor sequence](../thermal.md) and the [bin-4 CPU clock and rail sequence](../cpu-clock.md#the-thermal-policy-selects-operating-points), while keeping the critical limit at 110 °C and making no changes to hardware alarm thresholds, accelerator clocks, or power domains. That trial exercises polled passive cooling and queue admission (hardware IRQ 71 and critical shutdown require separate board evidence).

The run starts at top CPU operating points with all five thermal sensors fresh and both CPU sensors below 42 °C, keeping the vector add, ReLU, pointer chase, and five CPU streams from the sustained run. It allows up to 20 s to observe a thermal trip. On the first GPU admission refusal, the producer stops refilling the GPU queue and drains every accepted job (the direct GPU queue checks thermal admission on submission while allowing in-flight collection). Because a fresh passive reading permits NPU execution, CPU streams and NPU jobs continue until the intermediate CPU operating point is observed and more than one queue depth completes after refusal, then both drain and verify final outputs. Refused submissions consume no sequence number.

The harness samples CPU clock and programmed voltage reports at transitions using a 5 ms poll during waits so the thermal owner's 25 ms sampling period is resolved cleanly (a 125 ms history window can miss the step itself). Deadlines allow 2 s for the three-domain clock step (500 ms plus 100 ms per domain with scheduling margin), 200 ms per GPU job, 1 s per NPU job, 5 s for NPU producer join (including output acquisition), and 1 s each for stream and chase joins.

After draining, the trial allows up to 20 s for natural cooling and restoration, as in [thermal-perf](../../apps/thermal-perf/main.c). Each tripped CPU sensor must clear its 2 °C hysteresis, returning to fresh `NORMAL` readings and top operating points before replaying for 100 ms on the original queues with fresh output markers. The [board runner](../board-runner.md) independently verifies the thermal window, device retirement, and rail restoration.

### Placement and measurement limits

The five control phases run with no streams, CPU2 alone, CPUs 2–4, CPUs 2–5 plus CPU7, and CPU7 alone. CPU0 executes a random pointer chase across a 16 MiB buffer, timing 64 dependent loads per sample, while each stream checks and rewrites 4 MiB per sweep. Reported GB/s counts application-level reads and writes, so cache hits, line fills, and writebacks can cause physical Double Data Rate (DDR) bus traffic to differ from application GB/s.

Use the [small-sweep records](../evidence/latency.jsonl) (`1797899990885859274-de5a7821` and the original one-second sweep `1794709286170370328-b5d81897`) as a placement starting point. In both runs, one Cortex-A76 stream moved more bytes with less accelerator slowdown than three Cortex-A55 streams. Because those controls vary core count, microarchitecture, and working-set size together, they do not isolate a single hardware bottleneck, and a one-second control cannot predict sustained thermal behavior over a full minute. Measure the target application's actual deadline and copy volume before adding streaming workers.

### Deeper pipelining cannot recover the loss

Stage 1 measured each accelerator both serially and pipelined.

- **GPU.** A serial 65-element vector add took 102.8 µs from submission to return, and four jobs in flight achieved 9,558 jobs/s (104.6 µs per job). The GPU executes those tiny jobs back to back with almost pure per-job overhead (~100 µs), which stretched to 285 µs under CPU streaming.
- **NPU.** A serial ReLU job took 8.4 µs, and eight in flight sustained 5.6 µs per job. Under CPU streaming, serial time rose to 14.8 µs and pipelined time to 12.2 µs. Because depth 8 already keeps the NPU saturated in both cases, deeper queues cannot restore throughput.

Both devices therefore lose time inside each job. Without streaming, the small ReLU transfers 11,264 bytes in 5.6 µs (2.0 GB/s), well below peak DRAM bandwidth, indicating that its memory accesses wait on latency. Larger jobs amortize per-job overhead and keep more requests in flight, which Stage 1c tests below.

### Hardware features that could bound CPU bandwidth

None of these registers may be written without a coordinator-approved hypothesis. Earlier Secure-context DRAM training captures read `AXI2HIF` bridge 0 (`+0x00` to `+0x6c`) on port 3-1 in two lifetimes (`board-session-20261025-26`, `dc-capture-1` and `-2`) with identical words, showing `+0x30` and `+0x48` through `+0x5c` at 0. Both bridges, the path selector, and the `DRAM0` clock have since been read at Exception Level 1 (EL1) ([the AXI2HIF limiter](#the-axi2hif-limiter-in-the-vendor-driver)).

- **AXI2HIF bandwidth limiter (`0x0a030000` and `0x0a040000`).** Offset `+0x30` enables the limiter (bit 0) and individual limit slots (bit `16 + p`). Offsets `+0x48`/`+0x4c` hold total bandwidth and saturation, `+0x50`/`+0x54` hold read limits, and `+0x58`/`+0x5c` hold write limits (vendor `bsp/drivers/bus/sunxi-nsi.h:410`–`422` and `sunxi-nsi.c:336`–`491`, guarded by `CONFIG_AW_NSI_CPU_CHANNEL`, which is disabled in the vendor A733 configuration). `boot0` writes only `+0x18` and `+0x68`. This is the sole hardware CPU bandwidth limiter identified on the chip.
- **CPU path selector (`CPU_DA_DDR_CTRL_REG` at `0x08000200`, A733 manual 5.1.6.5).** Bit 0 set (as `boot0` leaves it) routes CPU DRAM traffic through `AXI2HIF`. Clearing bit 0 would route CPU traffic through NSI ports 19 and 20, making their port limiter (`0x02020000 + 0x200 × port`, `+0x10` mode, `+0x28` bandwidth, `+0x2c` saturation) and priority (`+0x14`) active. Whether switching this path after DRAM initialization is safe is unknown.
- **Core prefetch controls (`CPUECTLR_EL1`, `S3_0_C15_C1_4`).** On Cortex-A55, `L1PCTL` (bits 15:13) bounds outstanding L1 prefetches and `L3PCTL` (bits 12:10) sets prefetch distance (Cortex-A55 TRM B2.30). On Cortex-A76, `PF_DIS` (bit 15) disables data prefetch and `WS_THR` (bits 25:18) sets write-streaming thresholds (Cortex-A76 TRM B2.32). These curb speculative traffic without capping demand misses.
- **DSU controls.** `CLUSTERBUSQOS_EL1` (`S3_0_C15_C4_4`) sets bus QoS per scheme ID without enforcing a bandwidth cap, and `CLUSTERPARTCR_EL1` (`S3_0_C15_C4_3`) partitions L3 cache ways (DSU TRM 100453 r3p0, B1.6 and B1.12). Cortex-A76, Cortex-A55, and the A733 DSU implement no Memory System Resource Partitioning and Monitoring (MPAM).

## Stage 1c: larger jobs lose more under CPU streaming

Stage 1c repeats the Stage 1b streaming sweeps with larger accelerator payloads, growing the GPU vector add from 65 to 262,144 elements and the NPU ReLU from 11,264 to 360,448 bytes per direction. It also adds two controls. One runs each accelerator alone without streaming (measuring GPU-versus-NPU interference directly), and the other streams three interleaved 4 MiB buffers from one core (opening more DRAM rows to separate core identity from row interleaving).

### Method

The larger-job build (`SUNSTONE_ACCEL_OVERLAP_LARGE`) runs nine one-second phases.

- **GPU job.** Adds two 262,144-element arrays (2 MiB read and 1 MiB written per job) with four jobs in flight across four 1 MiB output slots. The 2 MiB input lease and 4 MiB output lease were the first multi-page GPU mappings tested on the board and succeeded cleanly.
- **NPU job.** Runs a ReLU over a 1,024 × 176 `int16` tensor (360,448 bytes read and 360,448 bytes written per job) with eight jobs in flight.
- **Output checks.** Pipelined GPU jobs clean and invalidate only the first 64 bytes of each output. After each phase, every slot executes one serial job with 64-byte maintenance and one with full 1 MiB maintenance (comparing the entire 1 MiB result against the reference). Their time difference measures the cost of 1 MiB cache maintenance. The final NPU output of each phase is verified in full.
- **Phases.** GPU alone, NPU alone, both without streaming, both under the four Stage 1b streaming sets (core 2, core 7, cores 2–4, and cores 2–5 plus 7), and both while core 2 or core 7 streams three interleaved 4 MiB areas.

The core-0 pointer-chase task remains identical to Stage 1b.

### Results

One returning run on port 3-1 at approved clocks (queue entry `1794711666388475314-76dd9c8e`, 34.4 s against a 55–70 s budget) matched every checked output, held `PLL_NPU` unchanged and locked, stayed unthrottled, and held top operating points at start and end.

Alone without streaming, the GPU achieved 225 jobs/s (4.48 ms per job, 0.7 GB/s) and the NPU achieved 10,184 jobs/s (98 µs per job, 7.3 GB/s). Running together without streaming reduced them to 64.7% (GPU) and 74.2% (NPU) of their solo rates. Streaming losses below are measured relative to the both-devices, no-streaming baseline, matching Stage 1b.

| Streaming | CPU bandwidth | Chase median | GPU loss | NPU loss | Stage 1b GPU loss | Stage 1b NPU loss |
| --- | --- | --- | --- | --- | --- | --- |
| none | 0 | 357 ns | 0 | 0 | 0 | 0 |
| core 2 | 3.86 GB/s | 488 ns | 35.6% | 35.1% | 25.4% | 11.4% |
| core 7 | 6.20 GB/s | 557 ns | 55.5% | 55.9% | 32.5% | 29.3% |
| cores 2-4 | 5.77 GB/s | 984 ns | 68.4% | 67.8% | 51.1% | 48.1% |
| cores 2-5 and 7 | 5.37 GB/s | 1,200 ns | 68.3% | 69.2% | 51.1% | 53.0% |
| core 2, three areas | 2.38 GB/s | 445 ns | 30.1% | 30.3% | | |
| core 7, three areas | 4.01 GB/s | 622 ns | 53.9% | 54.7% | | |

The table below averages the full-slot job time minus the 64-byte job time across all four slots. Without streaming, 1 MiB output maintenance adds under 1% to GPU job time. Under streaming, job-to-job variance hides that cost (as shown by the negative difference under core 7).

| Phase | GPU slot job | 1 MiB maintenance |
| --- | --- | --- |
| GPU alone | 4,484 µs | 20 µs |
| both, no streaming | 4,474 µs | 37 µs |
| core 2 | 6,373 µs | 58 µs |
| core 7 | 9,795 µs | −623 µs |
| cores 2-4 | 12,615 µs | 23 µs |
| cores 2-5 and 7 | 12,487 µs | 24 µs |
| core 2, three areas | 5,970 µs | 132 µs |
| core 7, three areas | 9,005 µs | 142 µs |

Seventeen predictions missed their pre-run ranges.

- **Solo GPU rate.** The GPU ran 225 jobs/s (0.7 GB/s) against a 300–2,000 jobs/s prediction, likely because each work item issues single 4-byte loads and leaves few memory requests in flight per workgroup.
- **Accelerator cross-interference.** Running together dropped the GPU to 64.7% and the NPU to 74.2% of solo rates (against at least 80% predicted), confounding direct comparison with Stage 1b.
- **Streaming losses.** Seven streaming losses exceeded predicted ranges (NPU under core 2, and both devices under core 7, cores 2–4, and the five-core set).
- **Pipelined job counts.** The GPU completed 48–148 pipelined jobs across the seven overlap phases against at least 200 predicted.

### Larger jobs are not a lever

Under five CPU streams, the larger jobs lost 68.3% (GPU) and 69.2% (NPU) relative to both-without-streaming, compared with 51.1% and 53.0% in Stage 1b (and 79% and 77% relative to solo rates). Increasing payload size therefore worsened relative contention loss on both accelerators.

Because the large ReLU alone moves 7.3 GB/s, it is DRAM-bandwidth-bound and directly shares total DRAM throughput with CPU streams. Combined CPU and accelerator traffic totaled 7.2–8.8 GB/s in single-area phases and 6.5–6.7 GB/s in three-area phases, compared with 5.9 GB/s without streaming. The smaller Stage 1b ReLU moved 2.0 GB/s and waited mainly on latency, losing a smaller fraction to CPU streams.

### Interleaved areas cost about the same as one area, at fewer bytes

Streaming three interleaved 4 MiB areas on one core caused accelerator losses within 6 percentage points of a single 4 MiB area while moving 35–38% fewer CPU bytes (for example, core 2 moved 2.38 GB/s versus 3.86 GB/s and slowed the GPU by 30.1% versus 35.6%). Because that control changed both open DRAM rows and transferred bytes at once, two explanations remain compatible.

- **Requesting core.** Accelerator loss depends primarily on which cores issue DRAM transactions, driven by outstanding-transaction limits or CPU-versus-accelerator arbitration, with weak dependence on row count or byte volume.
- **Rows offsetting bytes.** Additional DRAM row conflicts raise contention by roughly the amount that lower byte throughput reduces it.

Per-master NSI or DRAM-controller counters (requests, latency, and row misses) or a rate-matched streaming test would separate the two hypotheses.

**At roughly 2.4 GB/s of CPU traffic** (one Cortex-A55 core streaming three areas), both large-job accelerators lost 30%, providing the first measured point near the 1–2 GB/s typical of camera and lidar pipelines.

Under the Stage 1c decision rule, the next candidate lever was CPU-side bounding via the `AXI2HIF` limiter and `CPU_DA_DDR_CTRL_REG`, inspected read-only before any writes. Because Stages 1b and 1c showed accelerator loss tracking CPU bytes only weakly, measuring per-master outstanding requests and latency came first.

## The AXI2HIF limiter in the vendor driver

**The `AXI2HIF` limiter caps all eight CPU cores together and cannot exempt real-time cores.** The DSU (which holds the shared L3 cache and external bus ports) routes every core's DRAM misses through both `AXI2HIF` bridges. Any cap applied there also delays cache misses on real-time cores 1–7 and on core 0. Any limiter policy must therefore be judged first by worst-case wake latency on cores 1–7, with NPU throughput gains counting only if wake latency holds.

The facts below come from the vendor kernel (`drivers/bus/sunxi-nsi.c`, `sunxi-nsi.h`, `sunxi-nsi-bw.c`), device tree `sun60iw2p1.dtsi`, and vendor A733 kernel configuration.

### The limiter counts CPU traffic only

- **Separate CPU and NSI paths.** The device tree NSI node (lines 1470–1503) lists two CPU-direct masters, `cpu0` (NSI ID 19, `0x0a030000`) and `cpu1` (NSI ID 20, `0x0a040000`), sharing `cpu_direct_mux = <0x08000200 bit 0>`. The GPU (port 6), display (2), NPU (18), Image Signal Processor and CSI (16, 17), video codecs, Input/Output Memory Management Units (IOMMUs), and USB/PCIe sit on NSI ports that reach DRAM through target agents 32 and 33.
- **Bandwidth accounting.** The vendor driver sums bridge counters plus target-agent counters (`sunxi-nsi-bw.c:70`–`79`, `146`–`155`), confirming that the bridges and NSI are parallel paths into the DRAM controller.
- **DSU interleaving.** On the board, `CLUSTERCFR_EL1` reads `0x073fc237`. Bits 10:9 (`01`) report two 128-bit ACE master ports, bit 11 (`0`) reports no Accelerator Coherency Port, and bit 12 (`0`) reports no peripheral port, so no non-CPU master enters the DSU. The two `AXI2HIF` bridges connect to those two ACE ports, and the DSU selects a port per request using a hardware-configured address bit (`INTERLEAVE_ADDR_BIT` between 6 and 12, unreadable by software, DSU TRM 100453 Table A1-1), distributing every core's DRAM misses across both bridges.

### Registers, clock and units

Both bridges expose identical registers (`sunxi-nsi.h:394`–`420`).

- **Counters.** `+0x20` enable, `+0x24` clear, `+0x28` period, and `+0x80` through `+0x94` read/write requests, data, and latency.
- **Unprogrammed controls.** `+0x2c` QoS, `+0x34` priority, and `+0x38` input/output select (unwritten by vendor code for CPU-direct masters).
- **Limiter controls.** `+0x30` (`CPU_IAG_MODE`) enables the limiter (bit 0) and limit slot `p` (bit `16 + p`). Offsets `+0x48 + 8p` hold the 12-bit bandwidth word and `+0x4c + 8p` hold the 10-bit saturation word, where `p = 0` bounds total traffic, `p = 1` bounds reads, and `p = 2` bounds writes.

The bridge counting clock is `CLK_DRAM0` (`CCU 0x0c00`), preferred in every vendor rate formula (`sunxi-nsi.c:442`–`447`, `647`–`652`, `1694`–`1699`). `DRAM0` runs at `PLL_DDR ÷ 4` (`CCU` word `0x80000003`), where `PLL_DDR = PLL_REF × (N + 1) / (M + 1)` with a 2.52 GHz voltage-controlled oscillator ceiling (`ccu-sun60iw2.c`, `pll_ddr_clk`). With `PLL_REF = 24 MHz`, `boot0`'s 2,040 MHz DRAM clock puts `DRAM0` at `f = 510 MHz`, confirmed by the EL1 read below.

At `f = 510 MHz`, the vendor driver's limiter formulas (`sunxi-nsi.c:251`–`262`, `401`–`488`, never executed on A733 by the vendor) decode as follows.

- **Bandwidth word.** `256 × MB/s ÷ f` (1 unit equals `1/256` byte per `DRAM0` cycle). A request of 1,000 MB/s encodes as `501` (reading back 998 MB/s). The maximum 12-bit value `4,095` equals 8,158 MB/s per bridge, or 16.3 GB/s across both bridges (the DRAM pin rate).
- **Saturation word.** Bytes transferred in 2,630 cycles (5.16 µs) divided into 16-byte units (`321` for 1,000 MB/s), saturating its 10-bit field above 3,174 MB/s per bridge. The 16-byte divisor comes from NSI ports and is unverified for bridges, whose data counters count 64-byte units (`cpu_pmu_data_unit`).
- **Bridge split.** The vendor API divides the requested total bandwidth equally across both bridges (`sunxi-nsi.c:2061`–`2077`).

### Vendor sequence

Under one mutex per bridge (`nsi_set_cpu_rw_bwl`, `sunxi-nsi.c:401`–`488`), the vendor sequence runs three steps.

1. Read `+0x30` and write it back with bit `16 + p` cleared.
2. Write the clamped bandwidth word to `+0x48 + 8p` and the clamped saturation word to `+0x4c + 8p`.
3. If limits are enabled, write the step-1 value with bit `16 + p` and bit 0 set.

Enabling all configured limits takes one read-modify-write of `+0x30` (`nsi_set_cpu_rw_bw_en`, lines 337–395). Disabling clears bits 16–18 and bit 0 while keeping the bandwidth and saturation words intact. After initial setup, toggling the cap requires four register accesses (one read and one write of `+0x30` per bridge), costing at most 6.4 µs at the 1.6 µs per translated device access measured in [NPU full model](npu-full-model.md).

All vendor accesses to `+0x30` and `+0x48`–`+0x5c` sit behind `CONFIG_AW_NSI_CPU_CHANNEL` (unset in the vendor A733 config), including the show routine (lines 1674–1717), ioctls (2054–2080), resume (2002–2007), and a broken sysfs store (1788–1796, which passes `ia_master.ia_index` even though that field unions with the bridge's mapped pointer in `sunxi-nsi.h:53`–`66`). The shipped vendor kernel never writes the limiter, `boot0` writes only `+0x18` and `+0x68`, and SCP firmware writes only `+0x08`, `+0x18`, and `+0x68` on both bridges. With `CONFIG_AW_NSI=y`, the shipped kernel does access the bridges from Non-secure EL1 to read `0x08000200` (line 1304), map both bridges (line 1326), configure counter periods at `+0x20`–`+0x28` (lines 626–709), and read counters at `+0x80`–`+0x94` (`sunxi-nsi-bw.c`).

### Both bridges read at EL1 match boot0's values, with the limiter off

The [hardware facts probe](../hardware/a733-facts-probe.md) reads `DRAM0` clock registers, `PLL_DDR`, the path selector, and all 34 words of both bridges from Non-secure EL1 on core 0 without writing anything. One returning run on port 3-1 (queue entry `1794744873056408964-85d3ad7d`, image `d25c82783579`) established every reset value.

- **Gates and selector.** `DRAM0_CLK` (`0x02002c00`) read `0x80000003` (gate open, `PLL_DDR` source, divider 4), `DRAM0_BGR` (`0x02002c0c`) read `0x00010001` (bus gate open, reset deasserted), and `CPU_DA_DDR_CTRL_REG` (`0x08000200`) read `0x1` (CPU traffic routed through `AXI2HIF`).
- **Bridge words.** All 34 words of bridge 1 matched bridge 0, and bridge 0 offsets `+0x00`–`+0x6c` matched the earlier Secure-context capture identically (`+0x00 = 0x1`, `+0x04 = 0x20220410`, `+0x08 = 0x2`, `+0x10 = 0x101010`, `+0x14 = 0x10`, `+0x18 = 0x8002`, `+0x1c = 0x3`, `+0x2c = 0x1`, `+0x38 = 0x1`, `+0x3c = 0x4`, `+0x40 = 0x8`, `+0x44 = 0xc`, `+0x64 = 0x1`, `+0x68 = 0xffffffff`, and 0 everywhere else). Both limiter banks (`+0x30`, `+0x48`–`+0x5c`), period registers (`+0x20`–`+0x28`), and counters (`+0x80`–`+0x94`) read 0.
- **DRAM clock.** `PLL_DDR_CTRL` (`0x02002020`) read `0xf9005400`, with enable, LDO, lock enable, lock, and output gate (bits 31–27) set, `N = 0x54` (84), output divider (bits 22–20) 0, and bit 24 (`PLL_FREF_SEL`, U-Boot `clock_autogen.h`) set to select `PLL_REF`. At `PLL_REF = 24 MHz`, `PLL_DDR = 24 × 85 = 2,040 MHz` with pattern words `0` and `0x30000000` (sigma-delta modulation disabled), putting `DRAM0` at `2,040 ÷ 4 = 510 MHz`.

Non-secure EL1 therefore sees both bridges directly at `boot0`'s unthrottled reset values, which any limiter owner must restore on exit.

### A 60% cap on CPU bandwidth adds no wake time on cores 1-7

**Status — measured on the board, queue model rejected.** Cutting CPU stream bandwidth from 7.6 to 3.0 GB/s left the mean busy wake latency of cores 1–3 unchanged and made streaming cores 4 and 5 wake faster. DRAM-side queueing from CPU streams therefore does not govern wake latency on cores 1–7. The scheduler's saved-frame prefetch, which shortened mean busy wakes on every core 1–7 ([scheduler status](../status/scheduler.md), open item 11), points to L1 data-cache refills of the woken task's saved frame instead.

**Model under test.** If DRAM queueing dominated L3 misses during task wake, capping CPU bandwidth by a factor of 2.5 would lengthen each refill proportionally, predicting wake increases of +4.5 to +5.0 µs on cores 1–3, +86 to +100 µs on cores 4–5, and +27 to +106 µs on cores 6–7.

**Conditions.** One returning run on port 3-1 (queue entry `1794752040047726287-79c1bfad`, image `76a06142cd87` from commit `56bcbecea`) ran the CPU latency bar image (streaming on cores 4–7, cause/wake/scheduler traces, and L3 partitioning) across four busy sub-phases of 32 wakes per core (`U0` uncapped, `B1` capped, `B2` capped, `U3` uncapped). An EL1 task on CPU0 switched both bridges in the [vendor sequence](#vendor-sequence) between sub-phases, programming total limit bandwidth word `753` and saturation word `483` (1,500 MB/s per bridge at 510 MHz). A warm-up ran 50 ms uncapped and 50 ms at maximum words (`4,095` and `1,023`) before `U0`.

**Decision criterion.** Each core is judged by the pooled mean busy wake of `B1` and `B2` minus `U3` (which shares warm caches with the capped phases). Across three uncapped baseline runs, that difference spanned −0.23 to +0.64 µs on cores 1–3 (and −0.45 to +0.17 µs against `U0` and `U3` pooled). A rise of +2 µs or more on cores 1–3 would confirm the queueing model, while a change under 0.5 µs advances to testing a live NPU workload under the same latency bar.

| Core | B minus U3, mean of wakes (µs) | Predicted (µs) | Largest B wake minus largest U3 wake (µs) |
| --- | --- | --- | --- |
| CPU1 | -0.18 | +4.5 to +5.0 | +3.00 |
| CPU2 | -0.60 (-0.70 without the thermal service's wakes) | +4.5 to +5.0 | +3.46 |
| CPU3 | -0.35 | +4.5 to +5.0 | +2.42 |
| CPU4 | -2.44 | +86 to +100 | +2.21 |
| CPU5 | -2.98 | +86 to +100 | +32.21 |
| CPU6 | +0.77 | +27 to +106 | +8.38 |
| CPU7 | +1.85 | +27 to +106 | +8.50 |

- **Bandwidth.** Streams ran at 7.64 and 7.65 GB/s uncapped versus 3.00 and 3.07 GB/s capped, with warm-up windows at 7.81 and 7.79 GB/s (ratio 0.997), proving the cap bound while the maximum words did not.
- **Bridge operations.** Every write read back cleanly, taking 36.6–61.8 µs to set and 24.4–31.4 µs to clear (38–51% in bridge accesses). Final restore read 0 across all limiter words, confirmed by a subsequent read-only probe (queue entry `1794752114488359547-c13a4325`).
- **Warm-up drift.** `U3` minus `U0` measured −0.43, −0.32, and −0.39 µs on cores 1–3, inside the 0.5 µs threshold.

Because every wake prediction missed by roughly an order of magnitude, a single run rejected the CPU-bandwidth queueing model.

**Exit safety and decoder notes.** Every exit path zeroed `+0x30` on both bridges first. An initial submission (`1794750406816673707-79429d7a`) read `CurrentEL` inside a path reachable from Exception Level 0 (EL0) and faulted to the watchdog (leaving all limiter words at 0). Moving the store to the EL1 side of the terminal supervisor call resolved the fault, verified statically by `checks/latency-axi-cap.py` (commit `57e391760`). During warm-up, CPU0's 16 kept task selections spanned 105 ms while its 16 kept IRQ dispatches spanned 14 ms, causing 6 selections to reference overwritten IRQ ring entries. Commit `72d81b83a` updated the decoder to label overwritten origins without affecting wake values. The cap option is excluded from the production tree and can be rebuilt from commits `56bcbecea`, `57e391760`, and `72d81b83a`.

## The GPU add waits on memory four times per task

Running alone, the Stage 1c GPU vector add took 4.48 ms per job and moved 0.70 GB/s. Host analysis of the compiled shader and dispatch geometry explains the baseline time.

- **Dispatch.** Each job dispatches 8,192 workgroups of 32 lanes (one Unified Shading Cluster `USC` task per workgroup). The Imagination BXM-4-64 MC1 has one cluster, 64 USC slots, and at most 156 USC tasks (pinned Mesa `src/imagination/common/device_info/bxm-4-64.h`). Subtracting Stage 1's 103 µs per-job overhead leaves 535 ns per task (539 GPU clocks at 1,008 MHz).
- **Shader program.** The `apps/queue-add/vector_add.cl` shader used in Stages 1–1c compiled to 28 instruction groups and 10 temporary registers (it now uses inline unified-register arguments as described in [Arguments once per task](#arguments-once-per-task)). Each lane issued separate DMA accesses for the 12-byte argument block, 4 bytes of `a[i]`, 4 bytes of `b[i]`, and 4 bytes of output. Because the pinned compiler scheduler (`pco_schedule.c`) inserts a data-fence wait after each DMA operation plus a store fence, every task waited on memory four times sequentially, overlapping latency only across other resident tasks.
- **GPU page mapping.** Both leases use 256 KiB Normal-memory pages with the System-Level Cache (SLC) bypass bit set and cache coherency clear (`platform/a733/gpu_queue.c`), sending GPU cache misses and write-through stores directly to DRAM.
- **Clock and rail.** Power-on programs `PLL_GPU0` to 1,008 MHz (divider 1) with readback verification and 960 mV supply, with no GPU frequency-scaling service active.

If sequential waits alone limited the task, 535 ns across four round trips implies a round-trip latency of `134 ns × resident_tasks`. At 10 temporary registers, unified-store sizing ([GPU recognizer design](gpu-mimus-compute.md)) allows 89 tasks, so 64 USC slots would imply an implausible 8.6 µs round trip (versus a 205 ns CPU pointer chase in the same phase). Either only 2–4 tasks were resident (implying 270–540 ns latency) or a per-request rate limit bound execution (one request per lane access equals 1,048,576 requests per job at 4.2 ns each). Because widening each lane predicts the same gain under both hypotheses, separating them requires reading the GPU's NSI port request counter.

### Four elements per lane triple the GPU add

The width build (`SUNSTONE_ACCEL_OVERLAP_WIDTH`) runs the GPU-alone phase using [add4/vector_add4.cl](../../apps/accel-overlap/add4/vector_add4.cl), where each lane loads four consecutive words per input vector in one access and writes four sums in two 2-word stores across 2,048 workgroups. In the version tested below, every lane still loaded arguments individually (18 temporary registers and five serial waits per task). That behavior is now reproduced by mode 1 of the counter build.

One returning run on port 3-1 (queue entry `1794714617637336813-d6d9ac0d`) produced the results below.

| Measurement | One element per lane (stage 1c) | Four elements per lane | Predicted |
| --- | --- | --- | --- |
| Pipelined rate | 225 jobs/s (0.70 GB/s) | 676 jobs/s (2.13 GB/s) | 550-850 jobs/s |
| Serial slot job | 4,484 µs | 1,495 µs | 1.2-1.8 ms |
| 1 MiB output maintenance | 20 µs | 104 µs | |

Every output matched, no GPU fault occurred, and `PLL_NPU` and top CPU clocks held. The 3.0× speedup matches five waits moving 4× as many bytes as four waits at fixed residency, which both low residency and a per-request limit predict. Clearing SLC bypass on GPU leases remains a separate candidate requiring its own hypothesis after NSI counter behavior is established.

### NSI counters

Counting DRAM requests per job on the GPU's interconnect port separates low residency from a request-rate cap. Each NSI initiator port exposes a traffic counter bank at `0x02020000 + 0x200 × port + 0xc0` containing enable, clear, and period controls plus read-only read/write request, 16-byte data-unit, and latency counters. Port 6 belongs to the GPU and port 18 to the NPU (vendor `sunxi-nsi.h:377`–`385`, `sun60iw2p1.dtsi` `ia_pmu_data_unit`).

The counter owner ([drivers/dram/a733_nsi_counters.c](../../drivers/dram/a733_nsi_counters.c), enabled by `SUNSTONE_ACCEL_NSI_COUNTERS`, off by default) accesses only ports 6 and 18. It snapshots all eighteen words as reset values before writing, refuses any bank already enabled, programs period, disable, clear, enable, and waits 10 µs (`__nsi_pmu_timer_store_v2`), verifying every write by readback. At phase end it disables the bank, reads counters twice 10 µs apart, and restores period, clear, and enable to their saved reset values. Any readback mismatch or GPU quiesce restores programmed banks and blocks further writes. The owner writes only six control words across both banks and never touches QoS, priority, mode, or limit words. [checks/nsi-counters.c](../../checks/nsi-counters.c) tests the full sequence against a register model with injected failures at every access.

Because port 6 lives in the `GPU_TOP` power domain and port 18 lives in the NPU power domain, accessing port 6 while `GPU_TOP` is powered off can hang the interconnect. The OS guard ([drivers/dram/a733_nsi_counters_guard.c](../../drivers/dram/a733_nsi_counters_guard.c)) starts with port 6 refused until first GPU power-on and refuses all port-6 accesses whenever `GPU_TOP` is off. Before issuing a `TOP5` power-off command, the GPU power controller notifies the guard to restore the port-6 bank while power is still on. Each access sets an in-flight flag with interrupts masked before testing refusal, so a concurrent power-off blocks subsequent steps and waits at most for one active access. On the next power-on, the guard restores `CYCLE`, `CLR`, and `ENABLE` to the values saved at `OPEN` with readback verification (even if `GPU_TOP` retained programmed words across power cycling). [checks/nsi-counters-gpu-power.py](../../checks/nsi-counters-gpu-power.py) verifies all ordering, refusal, mid-call power-off, and post-power-on restore cases against a modeled `GPU_TOP`. The NPU power domain remains on after startup because local stop leaves domain 4 powered (`drivers/npu/a733_npu_startup.c`).

The application reaches the counter owner through the GPU call gateway from the GPU owner task only. An initial counter build ran four counted phases (100 ms idle, then 1 s each of GPU alone, NPU alone, and core-2 streaming) with the maximum period word (7.16 s at the 600 MHz NSI clock), followed by two 600 ms window probes (GPU alone on port 6 and NPU alone on port 18) with a 100 ms period sampled every 5 ms to determine whether counts latch only when a period expires.

One returning run on port 3-1 (queue entry `1794721288049775573-7d82471a`) confirmed that NSI counters latch at period completion.

- **Counted phases.** Every count read 0 across all four 7.16 s phases because no period finished inside the phase.
- **Window probes.** Counts remained 0 until the first period expired (100.1 ms after enable on port 6 and 101.1 ms on port 18), then stepped once per period (100.2 ms and 100.0 ms) to that period's total and held steady until the next expiry.
- **Period clock.** The NSI clock ran at 600 MHz, matching `master_clks` in the vendor device tree.
- **Verification.** Every readback matched, open and close succeeded, and GPU and NPU rates stayed in range.

Every phase that reads NSI counters must therefore configure a period shorter than the phase and sample immediately after each period boundary.

The window probes recorded the per-job counts below.

| Port and direction | Data units (16 B) | Ratio to bytes moved / 16 | Requests | Mean latency |
| --- | --- | --- | --- | --- |
| GPU, read | 201,867 | 1.54 | 102,859 | 421 ns, 29.1 requests outstanding |
| GPU, write | 131,235 | 2.00 | 32,833 | |
| NPU, read | 36,172 | 1.61 | 3,230 | |
| NPU, write | 32,790 | 1.46 | 2,690 | |

The GPU numbers fit a beat-level model of the four-elements-per-lane add where each data unit equals one 16-byte beat.

- **Vector loads.** Each lane's two 16-byte loads merge into 32,768 four-beat line requests (131,072 beats).
- **Argument loads.** Each of the 65,536 lanes loads the 12-byte argument block in a separate one-beat request (48% of total GPU port requests).
- **Stores.** Each 8-byte store occupies one 16-byte beat, producing 131,072 beats in 32,768 requests across two stores per lane.
- **Residual.** 4,555 read requests (5,259 beats) and 65 write requests (163 beats) remain.

The 1,024 × 176 NPU ReLU wrote 32,768 units (512 bytes per 352-byte row, within 0.07%) and read those units plus a 3,404-unit residual in 1,182 requests. Its 2,690 write requests matched neither 16-beat bursts (2,048) nor 256-byte boundary splits (2,944).

Both `AXI2HIF` CPU bridges (`0x0a030000` and `0x0a040000`) also expose counters at `+0x80`–`+0x94` clocked by `DRAM0` at 510 MHz, reading 0 while disabled ([both bridges read at EL1](#both-bridges-read-at-el1-match-boot0s-values-with-the-limiter-off)). No run has enabled those bridge counters via `+0x20`–`+0x28`.

### Arguments once per task

Two models still fit the four-elements-per-lane GPU counts.

- **Request-rate limit.** The GPU memory path sustains a fixed request rate (69.2 M read requests/s at 673.2 jobs/s × 102,859 requests).
- **Low residency.** Roughly two tasks remain resident at a time, each waiting sequentially on memory (at 421 ns read latency, two tasks predict 28.5 outstanding reads against 29.1 measured).

Loading arguments once per task removes the 65,536 per-lane argument reads (64% of read requests) and removes one of the five serial waits. A request-rate limit predicts at least a 1.5× job-rate gain, whereas fixed residency predicts at most 1.25× (four waits replacing five).

**Shader program.** [vector_add4_inline.cl](../../apps/accel-overlap/add4inline/vector_add4_inline.cl) uses the inline argument ABI of the [compute queue](gpu-compute-queue.md#programs-keep-the-compilers-two-pointer-register-layout), where the Programmable Data Sequencer (PDS) loads the argument block (binding 1 address, count, and mode word) into unified registers once per task. Because one GPU context holds one program per boot, a mode word selects both paths inside the same 18-temp program.

- **Mode 1 (arguments per lane).** Binding 1 points to a 12-byte descriptor loaded by every lane, reproducing the earlier four-elements-per-lane measurement.
- **Mode 0 (arguments once).** Binding 1 points directly to the input vector so no lane loads arguments.

[checks/gpu-queue-inline.py](../../checks/gpu-queue-inline.py) verifies that the queue's PDS data and program populate the unified registers expected by the compiler record.

**Counter build.** The counter build of `accel-overlap` runs eight phases (idle, GPU mode 1, GPU mode 0, NPU ReLU at widths 176, 128, 192, and 256 across 1,024 rows, and core-2 streaming). Each phase starts its workload, settles for 20 ms, and counts both NSI ports over five 100 ms periods, sampling 3 ms before and 2 ms after each period boundary while recording job counts at the same timestamps for linear interpolation. Idle and core-2 streaming serve as zero-traffic controls on ports 6 and 18. The 9,496-byte result is decoded by [host.py](../../apps/accel-overlap/host.py) and tested with modeled outcomes in [checks/accel-overlap-counters.py](../../checks/accel-overlap-counters.py).

**GPU predictions per job.** Mode 1 must repeat earlier counts within 2% and rate within 10% or the run is void. Mode 0 drops argument reads while preserving writes.

| Phase | Read requests | Read units | Write requests | Write units | Jobs/s |
| --- | --- | --- | --- | --- | --- |
| GPU mode 1 | 102,859 | 201,867 | 32,833 | 131,235 | 606-741 |
| GPU mode 0 | 35,000-40,000 (37,323) | 136,331 | 32,833 | 131,235 | Request rate 1,302-1,855, residency at most 841 |

If reads alone cap throughput, mode 0 sustains 69.2 M read requests/s (1,855 jobs/s, 2.76× mode 1, 5.8 GB/s vector traffic). If reads and writes share one cap, mode 0 sustains 91.4 M total requests/s (1,302 jobs/s, 1.93× mode 1). A speedup ratio of at least 1.5× picks the request-rate model, at most 1.25× picks residency, and values between them decide neither.

**NPU predictions per job.** Two candidate rules matched the 32,768 write units at width 176.

- **Rows rule.** Every row up to 512 bytes writes one 512-byte unit.
- **Bursts rule.** Every row rounds up to whole 256-byte bursts.

| Width | Bytes per row | Known units | Rows rule | Bursts rule |
| --- | --- | --- | --- | --- |
| 176 | 352 | 22,528 | 32,768 | 32,768 |
| 128 | 256 | 16,384 | 32,768 | 16,384 |
| 192 | 384 | 24,576 | 32,768 | 32,768 |
| 256 | 512 | 32,768 | 32,768 | 32,768 |

A rule passes if its write units match all four widths within 1% and read units match the rule plus the 3,404-unit residual within 3%. Controls must stay below 10,000 units per period on each port (0.05% of a GPU period). Under the rows rule, the tile planner ([npu-tiled-execution.md](npu-tiled-execution.md)) would prefer 256-element innermost dimensions, whereas under the bursts rule multiples of 128 elements carry no penalty.

**Results.** One returning run on port 3-1 (queue entry `1794731628675614053-3bc9fbc0`, commit `3c1d021c7`, 4.50 s from arming with 4.23 s of phases against a 55 s budget) produced the counts below.

| Phase | Read requests | Read units | Write requests | Write units | Jobs/s |
| --- | --- | --- | --- | --- | --- |
| GPU mode 1 | 102,767 | 201,687 | 32,800 | 131,107 | 699.9 |
| GPU mode 0 | 37,219 | 136,118 | 32,797 | 131,096 | 1,080.2 |
| NPU, 176 values per row | 3,228 | 36,145 | 2,688 | 32,765 | 10,189 |
| NPU, 128 | 3,100 | 24,884 | 2,048 | 20,480 | 14,654 |
| NPU, 192 | 3,612 | 37,169 | 3,072 | 30,718 | 10,257 |
| NPU, 256 | 5,149 | 45,373 | 4,097 | 40,968 | 8,189 |

All period samples landed cleanly, controls read 0 on both ports, all outputs matched, and `PLL_NPU` and top CPU clocks held.

- **GPU outcome (both models missed).** Mode 1 repeated earlier counts within 0.2% (4% faster). Mode 0 eliminated 65,548 read requests per job and raised throughput 1.54× to 1,080.2 jobs/s, exceeding residency's 1.25× ceiling while falling below the request-rate range (1,302–1,855 jobs/s). Read-request rate dropped from 71.9 M/s to 40.2 M/s, mean read latency dropped from 245.6 to 173.1 NSI cycles, and outstanding reads dropped from ~29 to ~12, ruling out a fixed port request cap in mode 0.
- **NPU outcome (both rules missed).** Neither rule fit all four widths. At widths 128, 192, and 256, each write request carried 10 units with one request per 64 values (1.25× bytes written divided by 16). At width 176, writes equaled 512 bytes per row (1.45× bytes written), so 192-element rows moved fewer write units than 176-element rows at the same job rate.

| Width | Write units, rows rule | Bursts rule | Measured | Read units predicted (rows rule) | Measured |
| --- | --- | --- | --- | --- | --- |
| 176 | 32,768 | 32,768 | 32,765 | 35,087-37,257 | 36,145 |
| 128 | 32,768 | 16,384 | 20,480 | 35,087-37,257 | 24,884 (miss) |
| 192 | 32,768 | 32,768 | 30,718 | 35,087-37,257 | 37,169 |
| 256 | 32,768 | 32,768 | 40,968 | 35,087-37,257 | 45,373 (miss) |

Inline arguments delivered a measured 1.54× GPU speedup, while the underlying GPU throughput model and NPU row-write rule remained open.

### Two descriptions fit the GPU add's rates, and neither predicts them

**Status — open, investigation closed.** Inline arguments already captured the practical GPU gain, and no further board runs are scheduled for this model question.

Computing per-task time as `(1 / rate − 103 µs) / 2,048` across the width build (676 jobs/s), counter mode 1 (699.9 jobs/s), and counter mode 0 (1,080.2 jobs/s) fits two two-parameter descriptions equally well.

- **Affine per-task cost (`a + b × read_requests_per_task`).** Mode 1 issues 50.18 read requests per task in 647.4 ns and mode 0 issues 18.17 in 401.7 ns, yielding `b = 7.67 ns` per read request and `a = 262.3 ns` (folding 16 write requests into `a`). That fit predicts 699.6 jobs/s for the width build (+3.5%) and 215–222 jobs/s for Stage 1c's one-element add (225 measured) if one-element loads merge into 36–38 line requests per task. Treating writes at the same per-request cost gives `a = 139.4 ns` and 265–275 jobs/s for the one-element add.
- **Fixed residency at measured latency.** Five 421 ns waits over 647 ns per task give 3.25 resident tasks, and four 297 ns waits over 402 ns give 2.96 resident tasks. A single-queue fit `latency = L0 / (1 − rate / capacity)` also passes through both points with `L0 = 216 ns` and capacity 148 M requests/s.

Because both models fit two parameters to two points and predict overlapping rate ranges for a one-element inline add (379–816 jobs/s versus 278–502 jobs/s), a rate-only run cannot distinguish them.

### Width 144: per-row writes, contiguous chunks or whole units for misaligned rows

At aligned widths 128, 192, and 256, NPU ReLU writes one 10-unit request per 64 values, fitting two hypotheses.

- **Form A (per row).** Each row writes `ceil(width / 64)` requests of 10 units.
- **Form B (contiguous).** Output writes in 64-value chunks across row boundaries at 10 units each.

Both missed width 176 (352 bytes per row, 32 bytes past a 64-byte boundary), which took 21 write requests and 256 units per 8 rows (versus 24/240 for A and 22/220 for B), motivating a third hypothesis.

- **Form C (whole units for misaligned rows).** Any row whose byte length is not a multiple of 64 writes a full 512-byte unit (32 units), with no request-count prediction.

Width 144 (288 bytes per row, also 32 bytes past a 64-byte boundary, graph `relu-w144` in `tools/npu-fixtures.json`) separates all three forms in phase 5 of the counter build, while the remaining phases act as repeat controls for run `1794731628675614053-3bc9fbc0`.

The four widths from run `3bc9fbc0` fit `job_time = 14.3 µs + 2.63 ns × write_units` within 2.5%.

| Width | Write units | Fit (jobs/s) | Measured (jobs/s) |
| --- | --- | --- | --- |
| 128 | 20,480 | 14,671 | 14,654 |
| 176 | 32,765 | 9,953 | 10,189 |
| 192 | 30,718 | 10,517 | 10,257 |
| 256 | 40,968 | 8,194 | 8,189 |

Predictions per job at width 144 appear below (rates within 5% of the fit, read requests estimated at `3,100 ± 5%` and read units checked against 24,884–36,145).

| Form | Write requests | Write units | Jobs/s |
| --- | --- | --- | --- |
| A | 3,072 (24 per 8 rows) | 30,720 | 10,516 (9,990-11,042) |
| B | 2,304 (18 per 8 rows) | 23,040 | 13,352 (12,684-14,020) |
| C | not predicted | 32,768 | 9,952 (9,455-10,450) |

[host.py](../../apps/accel-overlap/host.py) (verified by [checks/accel-overlap-counters.py](../../checks/accel-overlap-counters.py)) voids the run if any control misses (GPU counts within 2%, NPU control writes within 1% and rates within 5%, idle and core-2 below 10,000 units), then selects A, B, or C within 1% on width-144 write units and confirms A or B within 1% on write requests. Confirming a second width (160 after A or B, 240 after C) was required before changing the tile planner ([npu-tiled-execution.md](npu-tiled-execution.md), output row stride in descriptor word 17 of [npu-command-formats.md](../hardware/npu-command-formats.md)).

**Results.** One returning run on port 3-1 (queue entry `1794739767299812242-b733706f`, commit `bc6179ca4`, SHA-256 `5331b464…8967`, 32.9 s including 6.0 s reset against a 39.8 s budget, using state capture `1794738427185556712-c450b701` plus live FEL readback of the five NPU gate/PCK4 words) passed every control cleanly (GPU counts within 0.1%, ratio 1.544, NPU controls within 0.03%, idle and core-2 at 0) and matched no form.

| Quantity per job | Measured | A | B | C |
| --- | --- | --- | --- | --- |
| Write units | 26,623 | 30,720 | 23,040 | 32,768 |
| Write requests | 2,304 | 3,072 | 2,304 | not predicted |
| Jobs/s | 12,189 | 9,990-11,042 | 12,684-14,020 | 9,455-10,450 |

Write units reached 208 per 8 rows (versus 240 for A, 180 for B, and 256 for C), stopping the decision at `none`. Write requests matched B (18 per 8 rows, carrying 11.56 units per request versus 10 at aligned widths), throughput (12,189 jobs/s) lay within 2.8% of the job-time fit (11,860 jobs/s), read requests were 2,844 (8.3% below 3,100), and read units were 30,003. Both misaligned widths therefore moved extra write units relative to 1.25 units per 16 bytes (208 versus 180 at 144, and 256 versus 220 at 176), leaving the tile planner unchanged.

### No model of the relu's write units fits the five widths

Host analysis of all five measured widths (decoded with `tools/npu-descriptor-sweep.py`, confirming all 48 descriptor words differ solely in shape fields) tabulates per-8-row traffic after removing the fixed 28 read requests and 306 read units per job.

| Width | Row bytes | Row bytes mod 64 | Write requests | Write units | Read requests | Read units | Tile x by y | Row stride (in, out) | Plane stride | Word 19 bits 26-27 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 128 | 256 | 0 | 16 | 160 | 24 | 192 | 127 x 2 | 256, 256 | 262,144 | set |
| 144 | 288 | 32 | 18 | 208 | 22 | 232 | 127 x 2 | 288, 288 | 294,912 | set |
| 176 | 352 | 32 | 21 | 256 | 25 | 280 | 127 x 2 | 352, 352 | 360,448 | set |
| 192 | 384 | 0 | 24 | 240 | 28 | 288 | 127 x 2 | 384, 384 | 393,216 | set |
| 256 | 512 | 0 | 32 | 320 | 40 | 352 | 127 x 2 | 512, 512 | 524,288 | set |

- **Descriptor word 19 bits 26–27.** Set in all five graphs because every 1,024-row output has a total byte size divisible by 64.
- **Excess write units.** Above the aligned baseline of 1.25 units per 16 bytes, width 144 adds 28 units per 8 rows (3.5 per row) and width 176 adds 36 units per 8 rows (4.5 per row), even though both share the same 32-byte remainder mod 64 and identical row-start offsets mod 128 (`0, 32, 64, 96`). In tile layout, the second tile starts at byte 254 (not 16-byte aligned) and carries 17 values (34 bytes) at 144 versus 49 values (98 bytes) at 176.
- **Non-monotonic read requests.** Width 144 issued 22 read requests per 8 rows, fewer than width 128's 24, ruling out any monotone function of tiles or row bytes.

Exhaustive host sweeps over row/tile/contiguous splits, row-versus-tile traversal with adjacent merging, 64/128/256/512-byte request boundaries, burst/granule unit costs, and two-term linear models produced no model matching all five widths' write units within 1%. One empirical two-term formula (`0.5 × touched_64B_granules − 0.25 × partial_128B_granules`) reproduced write requests across all five points without explaining write units (predicting 18 requests per 8 rows at width 160). Because the Software Development Kit (SDK) simulator emits outputs without modeling memory transactions, separating row alignment from tile-segment effects required testing a modified output row stride on hardware.

### Stride 320: row alignment or tile segments

Padding width-144 output rows from 288 to 320 bytes aligns every row start to 64 bytes while keeping the exact 127 × 2 tile layout. [tools/npu-row-stride.py](../../tools/npu-row-stride.py) edits output row stride (descriptor word 17, bits 0–15) from 288 to 320 and widens the output tensor metadata to 160 × 1,024 values (327,680 bytes) while keeping every other word and input unchanged.

**Simulator check and containment.** `tools/npu-row-stride.py simulate` prefilled the full 532,480-byte slot write window with `0xa5` (negative as `int16`, impossible as a ReLU output) and confirmed that all 288 active bytes per row matched the compiled graph while all 32 padding bytes per row and all 204,800 trailing bytes stayed untouched. The OS allocates 81 pages (331,776 bytes) inside a dedicated 532,480-byte slot window (528,384-byte tensor bound plus 64 bytes, page-rounded), so writes past the window fault in the NPU MMU and no other task shares unused slot pages.

**Prefill and cache maintenance.** When a graph's reference exceeds its input length, the application prefills the output tensor with `0xa5` at registration and marks it dirty. `ss_npu_queue_submit` cleans and invalidates dirty ranges to the point of coherency before the first job (`clean_dirty` in [npu_app_queue.c](../../runtime/npu_app_queue.c), `CPU_CLEAN_INVALIDATE` in [npu-queue.c](../../apps/os/npu-queue.c)), and `ss_npu_queue_acquire_handle` cleans and invalidates again before CPU verification of both data and `0xa5` padding ([checks/npu-app-queue.c](../../checks/npu-app-queue.c)).

**Predictions per 8 rows (× 128 per job).** Phase 5 ran the stride-320 graph under the width-144 control and 1% write-unit decision rules.

| Outcome | Write units | Write requests | Jobs/s |
| --- | --- | --- | --- |
| Alignment, 1.25 units per 16 bytes | 180 (23,040 per job) | not predicted | 12,684-14,020 |
| Alignment, 16-byte beats plus 2 per request, 3 requests per row | 192 (24,576) | 24 (confirms this form) | 12,035-13,302 |
| Tile segments | 208 (26,623), matching compiled 144 | reported | 11,580-12,798 |

Alignment would justify padding output row strides to 64-byte multiples (saving 7.7–13.5% write traffic for 11% memory, validated next on width 176 at stride 384), whereas tile segments or no match leaves the tile planner unchanged.

**Results.** One returning run on port 3-1 (queue entry `1794741599502372637-a81ae704`, commit `579f6163e`, SHA-256 `84157dd8…d87e`, 2026-11-15T11:20:08Z to 11:20:42Z, 34.1 s including 6.0 s reset against a 38.9 s budget, admitted from capture `1794739767299812242-b733706f` plus live FEL readback) passed every control (GPU counts within 0.1%, ratio 1.543, widths 176 and 128 within 0.03%, width 256 counts within 0.01% and rate 7,793 jobs/s within 4.8% of 8,189, controls at 0, all `0xa5` padding bytes intact) and matched no predicted outcome.

| Quantity (per 8 rows) | Measured | Alignment, 1.25 per 16 bytes | Alignment, beats plus 2 | Tile segments |
| --- | --- | --- | --- | --- |
| Write units | 232 (29,693 per job) | 180 | 192 | 208 |
| Write requests | 20 | not predicted | 24 | reported |
| Jobs/s | 11,583 | 12,684-14,020 | 12,035-13,302 | 11,580-12,798 |

Padding width-144 rows to 320 bytes increased write units by 11.5% (from 208 to 232 per 8 rows) and write requests from 18 to 20, while reads repeated the compiled graph (22 requests and 232 units per 8 rows, or 2,844 and 30,001 per job) and throughput reached 11,583 jobs/s (7.0% above the 10,823 jobs/s fit). Aligning output rows to 64 bytes therefore increased write traffic at width 144, and the tile planner remains unchanged.

## Stage 2: DMA completion timing

Direct memory access (DMA) completion latency is tracked as a separate qualification stage ([memory-dma.md](../status/memory-dma.md), [latency.md](../status/latency.md)). Since the original Stage 2 plan was drafted, two prerequisites have landed in the OS while physical completion-latency timing remains open.

- **Interrupt-driven DMA0 owner implemented.** [apps/os/dma.c](../../apps/os/dma.c) now runs DMA0 (GIC Interrupt ID 143, channel 0 for I2S0 audio and channel 1 for RAM-to-RAM copies up to 4 KiB) under a single core-0 owner task using precise deadline waits (`sunstone_deadline_wait_until`) with no 1 ms fallback poll. The ISR masks INTID 143, latches `irq_pending`, and notifies the core-0 owner, which stops channel 1, invalidates the destination cache lines, and wakes the waiting client task (`copy_wake`).
- **Board-verified DMA0 RAM copies.** Port 3-3 has completed interrupt-driven DMA0 RAM copies on hardware (`1797991683794349139-64b8d53c` for 4,096-byte and shifted 1,025-byte copies from offset 77 to 157 with intact margins and zero idle wakes over 1 s, and `1797978113374110375-4289bbcf` for a 1,028-byte copy during stereo I2S0 loopback), in addition to 22,932 high-address copies at `0x300600000` beside GPU and NPU load on port 3-1 (`1797229136034569685-8c043b82`).
- **Open timing qualification.** Measuring IRQ-to-client completion latency against the 250 µs budget and scheduler wake latency under combined CPU and DMA load remains open ([latency.md](../status/latency.md)). Host thread tests (case 10 of `checks/accelerator-shared-owner.py`) also exercise NPU local stop alongside DMA0 owner verification.

## Stage 3b: NPU jobs on the service core add no wake time on cores 1-7

Because capping CPU DRAM bandwidth did not change wake latency on cores 1–7, DRAM queueing from CPU traffic does not drive their wake tail. Stage 3b places the NPU interrupt (INTID 97), NPU owner tasks, and NPU job producer on CPU0 (the service core) alongside CPU memory streams to measure both whether NPU traffic lengthens wakes on cores 1–7 and how much NPU throughput survives the streams. **Status — measured on the board across three runs.**

### Image

The `ret-latency-npu` recipe in `tools/gate_images.py` builds the cores 1–7 latency bar image (CPU0 tick releasing CPUs 0 and 5, CPUs 4–7 streaming, cause/wake/scheduler traces) with `SUNSTONE_LATENCY_NPU`.

- **Core placement.** [cmake/a733-os.cmake](../../cmake/a733-os.cmake) sets `OS_NPU_CORE=0u`, routing INTID 97 and the NPU boot, client, and runtime tasks to CPU0 (default is CPU1). [checks/latency-npu.py](../../checks/latency-npu.py) verifies that the linked interrupt route matches task affinities in `os_npu_start` and the route required by `os_npu_irq_bind`.
- **Graph.** Stage 1b's 16 × 176 `int16` ReLU (`tools/npu-fixtures.json`, 5,632 bytes in and out, eight jobs in flight), pinned to byte-identical input regions verified by `checks/latency-npu.py`.
- **Producer.** `apps/latency/npu.c` runs at EL0 on CPU0 at priority 2 (below the wake tasks), opening the queue before the idle phase and closing it after the busy phase so setup stays outside measured windows, and verifying the final output of each burst against the simulator reference.

### Phases

1. Idle phase with the NPU open and idle.
2. NPU-alone window (200 ms of continuous jobs with no streams, starting after 64 warm-up completions).
3. Streaming starts on cores 4–7.
4. Busy phase in four sub-phases of 32 wakes per core (`N0` NPU off, `P1` on, `P2` on, `N3` off). One continuous NPU burst spans `P1` and `P2`, reaching 64 completions before `P1` opens and draining completely before `N3` begins.

Each window records start and end timestamps, completed job counts, and stream sweeps at both edges. The NPU result section carries its own footer (`apps/latency/npu.h`), and `apps/latency/host.py` rejects any run where an off sub-phase ran a job, a burst spilled outside its window, a stream moved during NPU-alone, or an output mismatched.

Nested deadlines inside the 8 s run budget allow 2 s for open and registration, 1 s per job, 100 ms warm-up, 100 ms drain, 250 ms per busy sub-phase, and 1 s close (with failures stopping with detail codes `0xd01` through `0xd0e`, total runtime about 5 s).

### Predictions and judgement

`apps/latency/npu-judge.py` computes, for each core, the mean wake in the on sub-phases (`P1` and `P2`) minus the mean wake in the following off sub-phase (`N3`), averaged across three runs.

- **Cores 1–3.** Mean on-minus-off stays below +0.5 µs (a rise of +2 µs or more would indicate DRAM-controller contention lengthening wakes).
- **Cores 4, 6, and 7.** Mean difference stays inside the in-run null (`N3` minus `N0`).
- **Largest wakes.** Maximum wake in on sub-phases exceeds `N3` maximum by at most 3 µs per core.
- **NPU alone.** 160,000–195,000 jobs/s (within 10% of Stage 1's 177,768 jobs/s on CPU1).
- **NPU loss.** 45–60% lower rate beside four streams (informational measurement).
- **CPU0 and CPU5.** CPU0's largest busy wake measures the cost of hosting the NPU on CPU0. CPU5 is released by CPU0's tick and is reported separately without judgement.

### Results

**Conditions.** Three returning runs on port 3-1 (`1794768349005512237-d9663a1e`, `1794768381004364085-1649bff4`, and `1794768411282102304-ff080e61`, image `9e1db0391c1b` from commit `f9523c0dd`, 24.9–26.2 s total including 6.5 s upload/launch) at approved clocks (CPU-L 1,794 MHz, CPU-B 2,002 MHz, DRAM 2,040 MHz, NPU 852 MHz at 800 mV).

**Wakes.** Values below show the three-run mean of `(P1, P2) − N3` with the per-run range in parentheses.

| Core | On minus off, mean of wakes (µs) | Zone | Largest on wake minus largest off wake (µs) | In-run null N3 minus N0 (µs) |
| --- | --- | --- | --- | --- |
| CPU1 | -0.84 (-1.00 to -0.67) | under 0.5 | +1.83 | -0.59 |
| CPU2 | -0.66 (-0.87 to -0.37) | under 0.5 | +1.08 | -0.63 |
| CPU3 | -0.53 (-0.66 to -0.37) | under 0.5 | +1.92 | -0.69 |
| CPU4 | +0.77 (+0.62 to +0.88) | inside the null | -0.17 | +0.02 (-1.59 to +1.17) |
| CPU6 | -0.10 (-0.59 to +0.35) | inside the null | +3.17 | -0.54 (-1.36 to +0.30) |
| CPU7 | -0.36 (-0.60 to -0.22) | inside the null | +0.67 | -0.26 (-1.08 to +0.39) |
| CPU5, released by CPU0's tick, not judged | +0.61 (+0.04 to +1.41) | outside the null | +7.71 | -1.56 (-2.33 to -1.17) |

Mean wake latency on cores 1–3 was shorter with the NPU active in every run (CPU2 remained −0.66 µs even after excluding thermal-service ticks), and maximum on wakes exceeded `N3` maxima by at most 1.92 µs on cores 1–3 and 3.17 µs on CPU6.

**NPU throughput and streams.**

- **NPU alone.** 142,975 to 143,020 jobs/s across the three runs (0.03% spread, 6.99 µs per job versus 5.63 µs in Stage 1), missing the 160,000–195,000 prediction. These runs do not separate CPU0's tick/service work from scheduler and wake-segment trace overhead.
- **NPU beside four streams.** 77,228 to 78,377 jobs/s (45.2–46.0% below solo rate, inside the 45–60% range).
- **Streams.** Off sub-phases ran 7.56–7.82 GB/s and on sub-phases ran 6.88–7.07 GB/s, losing roughly the ~0.87 GB/s consumed by 77,000 NPU jobs/s.
- **Setup.** Queue open took 107.6 ms and close took 1.0 ms outside measured windows, with zero output mismatches and zero jobs in off sub-phases.

**CPU0 wakes.** In these three runs, CPU0's largest recorded busy wake was 44.96 µs on versus 50.79 µs off, covering only idle-to-busy releases because `admitted` in `apps/latency/workload.c` skipped releases arriving while CPU0 executed the NPU producer or owner (stretching 32 CPU0 samples to 87–138 ms with up to 15-tick gaps while CPU5 stayed at 1 ms). Subsequent runs on port 3-1 (`1796746479575076983-c23a6ee1` and `1796746532382002926-7c8900ed`, documented in [latency status](../status/latency.md) and [service placement](service-placement.md#stage-3-the-board-measurement-shows-no-gain-from-spreading)) sampled every busy-phase release on CPU0 including NPU preemption, measuring 41.92 µs maximum with NPU jobs versus 34.00 µs without (excluding the 60.50 µs first busy wake) and means of 27.7–28.3 µs with NPU versus 20.8–22.7 µs without.

**Conclusion.** Hosting 77,000 NPU jobs/s on CPU0 does not lengthen wake latencies on cores 1–7, confirming that NPU-versus-CPU contention in the DRAM controller does not set their wake tail. The NPU retains 54% of its solo rate beside four streaming cores. Separating the cause of the 20% lower NPU-alone rate on CPU0 (background OS work versus diagnostic tracing) remains open.

### Host evidence

`checks/latency-npu.py` runs the `latency-npu-model` recipe under QEMU's multi-threaded Tiny Code Generator (TCG), substituting a stand-in NPU device that completes one job at a time on CPU0's virtual timer interrupt. The board decoder parses every section except hardware cause events (absent in QEMU), verifies the linked INTID 97 route in both images, and runs `npu-judge.py` on the decoded output. Because QEMU timings differ from physical silicon, this check provides functional verification only.
