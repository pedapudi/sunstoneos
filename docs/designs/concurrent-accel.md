# Concurrent GPU, NPU and CPU work in one OS image

The board runs GPU and NPU queues together with five CPU streams. The
[application](../../apps/accel-overlap/README.md) measures how much work each
device finishes when the CPU competes for memory bandwidth. This matters for
robotics workloads that process sensors while running inference. The separate
serial test measures the delay from a completion interrupt to the waiting task
running again. See [application status](../status/application.md) and
[completion timing](../status/latency.md) for the scope of those results.

## Shared hardware

Both devices use the PCK-600 clock (R_CCU `+0x1ac` bit 0). Their AHB gates
share CCU `+0x5c0` bits 6 and 7 and their MBUS gates share `+0x5e0` bits 18
and 16 respectively, in NPU then GPU order. The
[resource manager](../../drivers/gpu/a733_gpu_resources.c) keeps the shared
clock on across releases. The register lock protects both drivers from
losing the other device's update when writing a keyed gate word. The
[shared-owner check](../../checks/accelerator-shared-owner.c) exercises both
retirements and rejects dropping PCK or clearing the NPU AHB gate on GPU release.

## The combined order follows the vendor sequence

The vendor kernel makes both devices' shared resources permanent before either driver loads:

- The CCU driver registers the GPU AHB and MBUS gates and the NPU AHB and MBUS gates as `CLK_IS_CRITICAL`, so the clock
  framework enables them once and never disables them ([GPU reference, section 4](../reference-backsolve-gpu.md);
  [NPU reference, kernel clock and power-domain registration](../reference-backsolve-npu.md)).
- The PCK-600 driver writes every domain's delay row, registers each domain as on and enables the PCK clock without a
  release path.

SunstoneOS keeps the same end state: the gates and the PCK clock stay on after the first device starts, and no release
clears them. The difference is the order of first use. The vendor enables everything at boot; SunstoneOS enables each gate
when the first device that needs it starts. Starting the second device then finds its gates already on and its update
changes no bit. The vendor GPU driver also leaves PLL_GPU0 running (`CLK_IGNORE_UNUSED`); SunstoneOS stops it at every GPU
close, which is the transition stage 1 measures.

## The manual warns against PLL transitions during use

The A733 User Manual V1.00, section 4.1.4.1 "Generic PLL Frequency Modulation", under its sub-heading "PLL Disable"
(page 26), states:

> It is not suggested to enable or disable the PLLs during usage, as the PLL enable/disable will lead to the disturbance
> among PLLs, which will cause system instability. When the clock is not required, it is recommended to set the
> PLL_OUTPUT_GATE bit in the PLLx_CTRL_REG as 0.

The GPU close sequence clears the output gate first, then the lock enable, the PLL enable and the LDO enable
([a733_gpu_power.c](../../drivers/gpu/a733_gpu_power.c)), and the open sequence reverses it: four writes to stop, ten to
start. Stage 1 accepts the warning for its run and measures its effect:

- An image built with `SUNSTONE_ACCEL_PLL_WATCH` reads PLL_NPU before and after every PLL_GPU0 write, inside the GPU
  platform's register lock ([a733_gpu_platform_native.c](../../drivers/gpu/a733_gpu_platform_native.c)).
- The NPU completion path reads PLL_NPU again at the first completion after such a write
  ([npu-queue.c](../../apps/os/npu-queue.c)).
- The ring's `pll` record keeps the first word read, the OR of every difference from it, the count of reads with the LOCK
  bit (bit 28) clear, and the site of the first read that differed. The application fails the run on any difference or
  lock loss, and on any NPU output that differs from the simulator reference.

## Stage 1: GPU, NPU and streaming in one OS image

The application [accel-overlap](../../apps/accel-overlap/README.md) uses both CPU clusters.

- Core 6 runs the main task, which owns the GPU queue and waits for its completions. Core 0 handles IRQ95 and runs the GPU service.
- Core 1 runs the NPU producer, which owns the NPU queue and waits for its completions. IRQ97 is routed to core 1.
- Cores 2, 3, 4, 5 and 7 each run a streaming worker that reads, checks and rewrites 4 MiB of DRAM per sweep.

Five phases run in order: the GPU alone, the NPU alone, both, both with streaming, and three GPU close-and-reopen cycles
while NPU jobs stay in flight under streaming. Each of the first four phases has a serial segment and a pipelined segment:

- **Serial.** 2,000 GPU jobs, one at a time, each with rotated inputs and a checked output. The NPU runs single relu jobs,
  at least 4,000 and until the GPU segment ends, each output compared with the simulator reference.
- **Pipelined.** One second at the declared depths, four GPU jobs and eight NPU jobs in flight. The last output of each GPU
  slot and the last NPU output are checked.

Both devices stamp on CNTVCT. The wake latency of a job is the counter at the wait's return minus the counter at the entry
of the completion interrupt handler, kept only when the wait blocked and the notification completed the fence. The GPU's
stamps are `gpu_queue_last_irq_counter` and `gpu_queue_last_wake_counter`; the NPU's are `struct ss_npu_queue_wake` in an
image built with `SUNSTONE_NPU_WAKE_TIMING`. Each distribution is a histogram of 2-tick buckets up to 1.365 ms, with the
count above it and the true maximum kept separately.

The run ends within 25 s. The application
stops at the first output mismatch, PLL_NPU difference or lock loss, or thermal throttle. The decoder checks the other
limits from the result: each phase within 3 s, at least 1,000 NPU completions while a GPU job was in flight in the two
overlap phases together, the PLL write counts, wake sample counts and the top CPU point at the start and end.

### Stage 1 predictions

Wake latency, from the interrupt handler's entry to the waiting task running:

| Phase | p50 | p99 | Maximum |
|---|---|---|---|
| GPU alone | 2.5–4 µs | 8–15 µs | at most 150 µs |
| NPU alone | 1.5–4 µs | 4–12 µs | 10–80 µs |
| Both, no streaming | within 1 µs of alone | | at most 30 µs above alone |
| Both, with streaming | 0.5–3 µs above alone | | 40–250 µs |

Throughput with both devices and streaming, against each device's own phase alone: the GPU 0–15% lower, the NPU relu jobs
5–30% lower. The PLL watch sees 42 to 52 PLL_GPU0 writes (14 for each of three cycles, plus the first power-on when the ring
opened before it), at least 21 of them with an NPU job in flight, and no change in PLL_NPU. At least 95% of the serial GPU jobs
and at least half of the serial NPU jobs give a wake sample: a relu job takes about 5.5 µs and can finish before the
producer blocks, and such a job has no wake to measure. The decoder
([host.py](../../apps/accel-overlap/host.py)) compares every value with these ranges.

## Stage 1b: the loss follows the number of CPU streams

The small sweep compares the loss in accelerator throughput with the cost
of dependent CPU loads. A shared bandwidth limit and unequal access to the
bus can both hurt throughput. The controls test whether either simple model
explains the observed rates.

### The vendor sets no quality-of-service value for these masters

The vendor kernel, U-Boot and boot0 write no NSI (the A733's bus interconnect) priority, mode or bandwidth limit for the
GPU (port 6), the NPU (port 18) or the CPU ports (19 and 20). CPU traffic reaches DRAM through the AXI2HIF bridges at
0x0a030000 and 0x0a040000 and does not pass through the NSI, so an NSI priority can rank the GPU against the NPU but not
against the CPU. Our settings already equal the vendor's for all three masters.

### Sustained progress

The small sweep runs both accelerators with five CPU workers for a minute.
The four controls still run for one second each. The application keeps the same power
sequence, requested clocks and queue depths. Each phase rotates the GPU inputs and invalidates
the first NPU output byte before submission. After drain the application
checks all four GPU slots and the final NPU tensor.

At each one-second boundary the GPU caller records elapsed ticks, both
completion counts and five independent worker counts. The final observation
follows both drains and all five stop acknowledgements. Require progress from
all seven sources in each interval, matching final counts and a complete
thermal report from the OS. Compare rates with the no-stream phase in the same
boot. A queued GPU job at NPU completion measures outstanding work. Neither
the queue count nor these samples can establish cycle-level overlap or rule
out subsecond stalls.

Version 9 adds a 1 kHz task at priority 5, sharing a core with its priority
2 stream. Compare the A55 on CPU4 with the A76 on CPU7 using the same five
streams, local physical timer and unpartitioned cache. Both CPUs avoid
the accelerator interrupts. The result records the actual CPU. The extra millisecond before the first release keeps
all 60,000 response deadlines inside the load window. Use the normal local
timer and absolute releases. Count expired slots without replay. Measure
wake and read completion from each release, with separate counts for wakes
over 10 µs and reads finishing at or after the next release. The p99.99
estimate uses two-tick buckets. Use the exact count at the 10 µs boundary.

The [GPADC0 service](../os-device-services.md#gpadc0) follows A733 manual
§18.12.6.1. It shares the thermal reference, holds reset with the bus gated,
releases reset, enables the gate and configures continuous sampling of the
onboard divider. It enables conversion last and masks the data interrupt
after the first result. The PI loop calls `ss_adc_read_fresh` through the
owner on core 0. The owner clears pending status and waits for the next
conversion interrupt at each release. Other modes read the latest code.
Close reasserts reset and gates the bus before releasing the lease.

The [small sweep](../../apps/accel-overlap/README.md) can keep the
lower-priority task on CPU7 busy with register arithmetic while CPUs 2–5
stream. The `reg7` input times ADC return. The `pi7` input keeps that load
and adds a proportional–integral command at each valid release. It times
completion of the command store in RAM with a store barrier followed by
the serialized counter read. Conversion completes between release and
store, so the interval also bounds the age of the completed conversion
at the store. The analog sampling instant is unknown. The host replays
the recorded ADC codes and checks every command. No pin carries the output.

### Vision and control

[vision-control](../../apps/vision-control/README.md) keeps the GPU and NPU
startup order above. For replay and USB, the producer on the NPU interrupt core opens
[G2D](../g2d-os.md#vendor-sequence-and-the-native-diff) and
[VE0](../video-decode-os.md) once. It waits for each device to return ownership
before reusing a surface. A centered 896 × 896 crop gives an exact fourfold
reduction. The CPU packs the full-range BT.601 result into the graph's three
224 × 224 UINT8 planes in RGB order. On saved frames the producer verifies each tensor against an independent
reference and overwrites both output bytes before submission. Replay alternates
a desk and a dog. The simulator returns `ff00` for the desk and `00ff` for
the dog, so a result left over from the preceding frame fails the comparison.
The model does not document its class labels.

After two checked warmup frames, replay starts 1,800 frame releases and
60,000 fresh ADC conversions. CPU7 runs the controller. CPU6 checks independent
vector sums. The longest interval without a checked sum includes startup and
the final gap inside the minute. A gap under a second establishes the sustained
progress criterion above. Frame age includes wake delay, conversion, input
verification and inference. Drop an expired release instead of building a
backlog. Count late results separately from drops and device failures.

[USB mode](../../apps/vision-control/README.md#use-a-usb-webcam) starts
the same GPU and control work after receiving a camera frame. Each new
JPEG reuses the first input buffer. The application returns USB ownership
before submitting to VE0. The clock starts at USB assembly and includes
the wait for the worker and the copy. The application reports the last
two model output bytes without comparing them to the saved answers.

[CAM1 mode](../../apps/vision-control/README.md#use-cam1) warms inference
with two live frames. It needs only the model and source marker. It skips
VE0, G2D and the replay buffers. The CPU takes a centered 448 × 448 crop
from each VGA Bayer frame and packs each
2 × 2 BGGR cell into one RGB pixel, averaging green. It releases the frame
before submitting the tensor to the NPU. Timing starts at the CSI frame-done interrupt
or USB frame assembly and includes the wait for the worker. Exposure
precedes both observations. Sequence gaps and driver drops are separate.
The [live result](../status/latency.md) includes queue and handoff time.
It measures the control path through the RAM command store.

### Passive cooling with live queues

The optional small-job trial lowers the CPU software trip to 44 °C. It
uses the [thermal owner's existing sensor sequence](../thermal.md) and
the [bin-4 CPU clock and rail sequence](../cpu-clock.md#the-thermal-policy-selects-operating-points).
The critical limit stays at 110 °C. No change to hardware alarm thresholds,
accelerator clocks or power domains is requested. This exercises the
polled policy and queue admission. IRQ71 and critical shutdown need separate
evidence.

Start at the top CPU points with all five sensors fresh and both CPU readings
below 42 °C. Keep the same small vector add, ReLU, dependent-load chase and
five streams as the sustained run. Allow 20 s to observe a trip. On the
first GPU admission refusal, stop refilling and collect every accepted job.
The direct queue checks thermal admission only on submission. Collection
still works. A fresh passive reading allows NPU work. Keep the CPU streams
and NPU active until the intermediate CPU point is visible and more than
one queue depth has completed since refusal. Then stop refilling, drain
and check the final outputs. A refused job consumes no sequence number.

Sample the CPU owner's clock and programmed voltage report at transitions.
During waits, a 5 ms check interval resolves the thermal owner's 25 ms
sampling period. The usual 125 ms history can miss the transition itself.
Allow 2 s for the three-domain step, covering 500 ms plus 100 ms per
domain with scheduling margin. Keep the existing per-job limits of 200 ms
for GPU execution and 1 s for the NPU. The NPU producer has 5 s to join,
including output acquisition. Stream and chase joins each have 1 s.

Allow 20 s for natural cooling and restoration, as in
[thermal-perf](../../apps/thermal-perf/main.c). Each tripped CPU sensor
must clear its 2 °C hysteresis. Require fresh NORMAL readings and top
points before replaying for 100 ms with the original queues and new
output markers. This gives many jobs at the measured rates with little
additional heating. The [runner](../board-runner.md) checks the full
thermal window, device retirement and rail restoration independently.

### Placement and measurement limits

The five phases use no streams, CPU2, CPUs 2–4, CPUs 2–5 and 7, then CPU7.
CPU0 follows a random cycle through a 16 MiB region, timing 64 dependent
loads per sample. Each stream checks and rewrites 4 MiB per sweep. The
reported GB/s counts application reads and writes. Cache hits, line fills
and writebacks can make physical DDR traffic differ from that count.

Use the [small sweep records](../evidence/latency.jsonl)
(`1797899990885859274-de5a7821` and the original one-second sweep
`1794709286170370328-b5d81897`) to choose a starting placement. One A76
stream moved more bytes with less accelerator interference than three A55
streams in both runs. The controls differ in worker count, core type and
working set. They cannot identify a single hardware cause. The five-worker
minute also differs in duration. A one-second control cannot predict how a
single worker will perform after heating up. Measure the actual application's
deadline and copy volume before increasing parallelism.

### Deeper pipelining cannot recover the loss

Stage 1 measured each device both serially and pipelined:

- **GPU.** A serial job took 102.8 µs from submission to return. Four jobs in flight gave 9,558 jobs/s, or 104.6 µs per
  job, so the GPU runs jobs one after another and the depth adds nothing. A 65-element add costs about 100 µs, almost
  all of it per-job work, and under streaming that per-job work stretched to 285 µs.
- **NPU.** A serial job took 8.4 µs; eight in flight kept the NPU busy at 5.6 µs per job. Under streaming the serial job
  took 14.8 µs and the pipelined job 12.2 µs. The device stays busy at depth 8 in both cases, so a deeper queue cannot
  raise the rate.

Both devices therefore lose time inside each job. The relu job moves 11,264 bytes in 5.6 µs (2.0 GB/s) without streaming,
far below what DRAM delivers, so the job's own memory accesses wait on latency. A larger job amortizes per-job work, and
larger transfers keep more requests in flight. Stage 1c measured larger jobs and found that they lose more.

### Hardware features that could bound CPU bandwidth

None of these registers may be written without a hypothesis that the coordinator approves. The DRAM training capture
read AXI2HIF bridge 0 at +0x00 to +0x6c on port 3-1 in two lifetimes (`board-session-20261025-26`, `dc-capture-1` and `-2`),
from boot0's Secure context, with identical words; +0x30 and +0x48 to +0x5c read 0. Both bridges, the path select and
the DRAM0 clock have since been read at EL1 ([the AXI2HIF limiter](#the-axi2hif-limiter-in-the-vendor-driver)).

- **AXI2HIF bandwidth limiter**, at 0x0a030000 and 0x0a040000. +0x30 enables the limiter (bit 0) and each limit (bit
  16+p). +0x48 and +0x4c hold the bandwidth and saturation for the total, +0x50 and +0x54 for reads, +0x58 and +0x5c for
  writes. Source: the vendor kernel's bsp/drivers/bus/sunxi-nsi.h lines 410-422 and sunxi-nsi.c lines 336-491, built
  only with `CONFIG_AW_NSI_CPU_CHANNEL`, which the vendor A733 configuration leaves off. Boot0 writes +0x18 and +0x68 only.
  This is the only hardware bound on CPU bandwidth found.
- **CPU path select**, `CPU_DA_DDR_CTRL_REG` at 0x08000200 (A733 manual 5.1.6.5). Bit 0 set sends CPU traffic through
  AXI2HIF, and boot0 sets it. Cleared, CPU traffic would pass through NSI ports 19 and 20, whose limiter (port base
  0x02020000 + 0x200 × port: +0x10 mode, +0x28 bandwidth, +0x2c saturation) and priority (+0x14) would then apply.
  Whether the path may change after DRAM initialization is unknown.
- **Core prefetch controls**, `CPUECTLR_EL1` (S3_0_C15_C1_4). On the A55, L1PCTL (bits 15:13) bounds outstanding L1
  prefetches and L3PCTL (bits 12:10) sets the prefetch distance (Cortex-A55 TRM B2.30). On the A76, PF_DIS (bit 15)
  disables data prefetch and WS_THR fields (bits 25:18) set the write-streaming thresholds (Cortex-A76 TRM B2.32). These
  reduce speculative traffic; they do not cap demand traffic.
- **DSU controls.** CLUSTERBUSQOS_EL1 (S3_0_C15_C4_4) sets a quality-of-service value per scheme ID on the bus and limits
  nothing; CLUSTERPARTCR_EL1 (S3_0_C15_C4_3) partitions L3 ways (DSU TRM 100453 r3p0, B1.6 and B1.12). The A76, A55 and
  DSU implement no MPAM.

## Stage 1c: larger jobs lose more under CPU streaming

Stage 1c repeats the stage-1b streaming sets with larger jobs: the GPU add grows from 65 to 262,144 elements and the
relu from 11,264 to 360,448 bytes per direction. It also adds two controls. Each device runs
alone without streaming, which measures how much the two devices slow each other. One core streams three interleaved
4 MiB areas instead of one, which opens more DRAM rows from the same core and separates the requesting core from row
interleaving.

### Method

The larger-job build of accel-overlap (`SUNSTONE_ACCEL_OVERLAP_LARGE`)
runs nine one-second phases:

- **GPU job.** An add of two 262,144-element arrays: 2 MiB read and 1 MiB written per job, four jobs in flight in four
  1 MiB output slots. The GPU input lease is 2 MiB and the output lease 4 MiB, the first GPU leases on the board larger
  than one page; context creation and mapping succeeded.
- **NPU job.** A relu over a 1024 × 176 int16 tensor: 360,448 bytes read and 360,448 written per job, eight in flight.
- **Output checks.** Pipelined GPU jobs clean and invalidate only the first 64 bytes of each output. After each phase,
  every slot runs one serial job with that 64-byte range and one with the whole 1 MiB slot, and the second output is
  compared with its reference in full. The time difference between the two jobs is the cost of the 1 MiB output
  maintenance. The last NPU output of each phase is compared in full.
- **Phases.** GPU alone, NPU alone, both with no streaming, then both under the stage-1b streaming sets (core 2, core 7,
  cores 2-4, and cores 2-5 and 7), then both while core 2 or core 7 streams three interleaved areas.

The chase task on core 0 is unchanged from stage 1b.

### Results

One returning run on port 3-1 at the approved points (entry `1794711666388475314-76dd9c8e`, 34.4 s against a budget
of 55-70 s). Every compared output matched its reference, PLL_NPU kept its word and lock, no phase throttled and the top
point held at the start and end.

Without streaming, the GPU ran 225 jobs/s alone (4.48 ms per job, 0.7 GB/s) and the NPU 10,184 jobs/s alone (98 µs per
job, 7.3 GB/s). Together they ran at 64.7% (GPU) and 74.2% (NPU) of those rates. Losses below are against the phase with
both devices and no streaming, as in stage 1b.

| Streaming | CPU bandwidth | Chase median | GPU loss | NPU loss | Stage 1b GPU loss | Stage 1b NPU loss |
|---|---|---|---|---|---|---|
| none | 0 | 357 ns | 0 | 0 | 0 | 0 |
| core 2 | 3.86 GB/s | 488 ns | 35.6% | 35.1% | 25.4% | 11.4% |
| core 7 | 6.20 GB/s | 557 ns | 55.5% | 55.9% | 32.5% | 29.3% |
| cores 2-4 | 5.77 GB/s | 984 ns | 68.4% | 67.8% | 51.1% | 48.1% |
| cores 2-5 and 7 | 5.37 GB/s | 1,200 ns | 68.3% | 69.2% | 51.1% | 53.0% |
| core 2, three areas | 2.38 GB/s | 445 ns | 30.1% | 30.3% | | |
| core 7, three areas | 4.01 GB/s | 622 ns | 53.9% | 54.7% | | |

The figures below are the mean over the four slots of the whole-slot job time minus the 64-byte job time. Without
streaming the 1 MiB output maintenance costs under 1% of the GPU job. Under streaming the difference is below the
variation between serial jobs, so this run does not resolve it.

| Phase | GPU slot job | 1 MiB maintenance |
|---|---|---|
| GPU alone | 4,484 µs | 20 µs |
| both, no streaming | 4,474 µs | 37 µs |
| core 2 | 6,373 µs | 58 µs |
| core 7 | 9,795 µs | −623 µs |
| cores 2-4 | 12,615 µs | 23 µs |
| cores 2-5 and 7 | 12,487 µs | 24 µs |
| core 2, three areas | 5,970 µs | 132 µs |
| core 7, three areas | 9,005 µs | 142 µs |

The negative value under core 7 shows that variation directly.

Seventeen predictions missed:

- The GPU ran 225 jobs/s alone, against 300-2,000, which moves 0.7 GB/s. One unmeasured explanation is that each work
  item loads one 4-byte word, so few requests are in flight per group.
- Together, the GPU kept 64.7% and the NPU 74.2% of their alone rates, against at least 80%. The two devices slow each
  other, so the comparison with stage 1b is confounded.
- Seven streaming losses exceeded their ranges: the NPU under core 2, and both devices under core 7, cores 2-4 and the
  stage-1 set.
- The GPU completed 48-148 pipelined jobs in each of the seven phases that run both devices, against at least 200.

### Larger jobs are not a lever

At the stage-1 set the large jobs lost 68.3% (GPU) and 69.2% (NPU), against 51.1% and 53.0% for the stage-1b jobs.
Against the alone rates the losses are 79% and 77%. The decision rule labels both devices worse.

The large relu moves 7.3 GB/s alone, so it is bandwidth-bound and shares the DRAM total with the CPU streams. CPU
streams plus accelerator traffic came to 7.2-8.8 GB/s in the single-area streaming phases and 6.5-6.7 GB/s in the
interleaved ones, against 5.9 GB/s with no streaming. The stage-1b relu moved 2.0 GB/s and waited on latency, so a
CPU stream would take less from it; this run did not measure that directly.

### Interleaved areas cost about the same as one area, at fewer bytes

Three interleaved areas on one core cost within 6 points of a single area on that core, while moving 35-38% fewer bytes:
core 2 moved 2.38 GB/s instead of 3.86 GB/s and cost 30.1% instead of 35.6% (GPU). The decision rule labels this
result "requesting cores, not row interleaving". The comparison changed two things at once, more open rows and fewer
bytes, so two readings fit it:

- **Requesting core.** The loss follows which cores request DRAM, through a limit on outstanding transactions or
  arbitration between the CPU path and the accelerators. Rows and bytes both matter little.
- **Rows offset bytes.** More open rows raise the loss by about as much as fewer bytes lower it.

DRAM-controller or NSI counters of requests, latency and row misses would separate the two; a run at equal bytes would
also separate them.

**At about 2.4 GB/s of CPU traffic**, one A55 core streaming three areas, both large-job devices lost 30%. This is the
first measured point near the 1-2 GB/s that a camera and lidar workload moves.

Under the stage-1c decision rule the next lever is CPU-side bounding: the AXI2HIF limiter and `CPU_DA_DDR_CTRL_REG`
listed under stage 1b, read without writes. That limiter bounds bytes per period, while stages 1b and 1c both show a
loss that follows bytes weakly. A counter run that measures outstanding requests and latency per master would show
whether a byte limit can help before any limiter write.

## The AXI2HIF limiter in the vendor driver

**The limiter bounds the eight CPU cores together, so it cannot exempt the real-time cores.** The DSU (the cluster's
shared unit, which holds the L3 cache and the bus ports) sends every core's DRAM traffic through both AXI2HIF bridges.
A bandwidth cap on the bridges therefore also delays the cache misses of cores 1-7 and of the core-0 chase. Any policy
that applies the cap is judged first by the worst-case latency on cores 1-7 with the cap on, and NPU throughput counts
only under that bar.

The sources are the vendor kernel's `drivers/bus/sunxi-nsi.c`, `sunxi-nsi.h` and `sunxi-nsi-bw.c`, the A733 device
tree `sun60iw2p1.dtsi` and the vendor A733 kernel configuration.

### The limiter counts CPU traffic only

- The device tree's NSI node (lines 1470-1503) names two CPU-direct masters: `cpu0` (NSI id 19) with registers at
  0x0a030000 and `cpu1` (id 20) at 0x0a040000. Both use `cpu_direct_mux = <0x08000200 bit 0>`. The GPU (port 6),
  display (2), NPU (18), ISP and CSI (16, 17), video units, IOMMUs and USB/PCIe are NSI ports, which reach DRAM through
  the target agents (ports 32 and 33).
- The vendor driver computes DRAM bandwidth as the bridge counters plus the target-agent counters
  (`sunxi-nsi-bw.c` lines 70-79 and 146-155). The bridges and the NSI are separate paths to the DRAM controller.
- `CLUSTERCFR_EL1` reads 0x073fc237 on the board (the scheduler latency report). Bits 10:9 = 01 mean two 128-bit ACE
  master ports, bit 11 = 0 means no accelerator coherency port, and bit 12 = 0 means no peripheral port, so no device
  enters through the DSU. The two bridges are the two ACE ports. The DSU sends each request to one port by one bit of
  its physical address (`INTERLEAVE_ADDR_BIT`, a build parameter between 6 and 12 that software cannot read; DSU TRM
  100453, Table A1-1), so every core's traffic reaches both bridges.

That every core reaches both bridges rests on these sources and on the one measured register.

### Registers, clock and units

Each bridge has the same words (`sunxi-nsi.h` lines 394-420):

- +0x20, +0x24, +0x28: counter enable, clear and period. +0x80 to +0x94: read and write requests, data and latency.
- +0x2c QoS, +0x34 priority and +0x38 input/output select, which the vendor writes for no CPU-direct master.
- +0x30 (`CPU_IAG_MODE`): bit 0 enables the limiter and bit 16+p enables limit p.
- +0x48 + 8p: bandwidth, 12 bits. +0x4c + 8p: saturation, 10 bits. Limit p = 0 bounds the total, 1 the reads and 2
  the writes.

The counting clock is the device tree's `cpu_direct` clock, `CLK_DRAM0` (CCU 0x0c00). Every rate computation in the
driver prefers it (`sunxi-nsi.c` lines 442-447, 647-652 and 1694-1699). DRAM0 runs at PLL_DDR ÷ 4 (CCU word
0x80000003). PLL_DDR is PLL_REF × (N+1)/(M+1), with its VCO at most 2.52 GHz (`ccu-sun60iw2.c`, `pll_ddr_clk`). With
PLL_REF at 24 MHz, boot0's reported 2,040 MHz DRAM clock puts DRAM0 at 510 MHz, which the EL1 read below confirms.

The vendor's arithmetic (`sunxi-nsi.c` lines 251-262 and 401-488), which the vendor never ran on the A733, at
f = 510 MHz:

- Bandwidth word = 256 × MB/s ÷ f, so one unit is 1/256 byte per DRAM0 cycle. 1,000 MB/s gives 501, which the
  driver reads back as 998 MB/s. The largest word, 4,095, is 8,158 MB/s per bridge; two bridges together reach
  16.3 GB/s, the DRAM pin rate.
- Saturation word = the bytes of 2,630 cycles (5.16 µs) in 16-byte units: 321 for 1,000 MB/s. The word reaches its
  10-bit limit above 3,174 MB/s per bridge. The 16-byte unit is the NSI ports' unit and is unverified for the bridges,
  whose counters count 64-byte units (device tree `cpu_pmu_data_unit`).
- The vendor's limit request divides the asked total between the bridges (`sunxi-nsi.c` lines 2061-2077).

### Vendor sequence

For each bridge, under one mutex (`nsi_set_cpu_rw_bwl`, `sunxi-nsi.c` lines 401-488):

1. Read +0x30 and write it back with bit 16+p clear.
2. Write the bandwidth word to +0x48 + 8p and the saturation word to +0x4c + 8p, each clamped to its width.
3. If limits are enabled, write the value of step 1 with bit 16+p and bit 0 set.

Enabling all configured limits is one read-modify-write of +0x30 that sets bit 0 and the limit bits
(`nsi_set_cpu_rw_bw_en`, lines 337-395). Disabling clears bits 16-18 and bit 0 and leaves the bandwidth and saturation
words. A policy that writes those words once can therefore switch the cap with one read and one write of +0x30 per
bridge: four device accesses, at most 6.4 µs at the 1.6 µs per access measured for translated register accesses
([NPU full model](npu-full-model.md)).

Every access to +0x30 and +0x48 to +0x5c is in these functions, their show routine (lines 1674-1717), the limit
ioctls (lines 2054-2080), the `cpu_rw_bwl` sysfs store (lines 1788-1796) and resume (lines 2002-2007). The sysfs store
cannot work with this device tree: it passes `ia_master.ia_index`, which shares a union with the bridge's mapped
address (`sunxi-nsi.h` lines 53-66), as the limit number. All of them build only with `CONFIG_AW_NSI_CPU_CHANNEL`, which
the vendor A733 configuration leaves unset, so the shipped kernel never writes the limiter. Boot0 writes +0x18 and
+0x68 only, and the SCP firmware writes +0x08, +0x18 and +0x68 on both bridges.

The shipped kernel (`CONFIG_AW_NSI=y`) does reach the bridges from Non-secure EL1 without the limiter code: it reads
0x08000200 at probe (line 1304), maps both bridges (line 1326), writes +0x20 to +0x28 when a user sets the counter
period (lines 626-709) and reads +0x80 to +0x94 in its bandwidth, latency and request reports (`sunxi-nsi-bw.c`).

### Both bridges read at EL1 match boot0's values, with the limiter off

The hardware facts probe ([facts probe](../hardware/a733-facts-probe.md)) reads the DRAM0 clock words, PLL_DDR, the
path select and both bridges at EL1 on core 0 and writes nothing. One returning run on port 3-1 (queue entry
`1794744873056408964-85d3ad7d`, image `d25c82783579`) returned normally, and the facts file holds every word.

- **Gates.** DRAM0_CLK `0x02002c00` reads 0x80000003 (gate open, source PLL_DDR, divider 4), DRAM0_BGR `0x02002c0c`
  reads 0x00010001 (bus gate open, reset deasserted) and the path select `0x08000200` reads 0x1. All three opened,
  so CPU traffic takes the bridges and the probe read every bridge word.
- **Bridges.** All 34 words of bridge 1 equal those of bridge 0, and bridge 0's +0x00 to +0x6c equal the Secure-context
  capture word for word: +0x00 0x1, +0x04 0x20220410, +0x08 0x2, +0x10 0x101010, +0x14 0x10, +0x18 0x8002, +0x1c 0x3,
  +0x2c 0x1, +0x38 0x1, +0x3c 0x4, +0x40 0x8, +0x44 0xc, +0x64 0x1 and +0x68 0xffffffff; every other word reads 0. The
  limiter words read 0: +0x30 and +0x48 to +0x5c on both bridges. The counters +0x80 to +0x94 read 0, with the period words
  +0x20 to +0x28 at 0.
- **Clock.** PLL_DDR_CTRL `0x02002020` reads 0xf9005400. Enable, LDO, lock enable, lock and output gate (bits 31 to
  27) are set, N = 0x54 and the output divider (bits 22 to 20) is 0. Bit 24, which the hypothesis did not predict, is
  PLL_FREF_SEL (U-Boot's `clock_autogen.h` for sun60iw2p1): set, the PLL takes PLL_REF rather than the crystal, as the
  kernel's clock tree also says. No run has read PLL_REF; at the 24 MHz that boot0's DRAM report implies, PLL_DDR =
  24 × 85 = 2,040 MHz. The pattern words read 0 and 0x30000000; pattern 0's enable bit (31) is clear, so the PLL runs
  without sigma-delta modulation. DRAM0, and with it the limiter's counting clock, runs at 2,040 ÷ 4 = 510 MHz, the
  rate the units above assume.

Non-secure EL1 therefore sees both bridges, which hold boot0's values with every limit disabled. These words are the
reset values that a limiter owner restores.

### A 60% cap on CPU bandwidth adds no wake time on cores 1-7

**Status: measured on the board; the queue model is rejected.** A limiter that cut the CPU streams from 7.6 to
3.0 GB/s left the mean busy wake of cores 1-3 unchanged, and the streaming cores 4 and 5 woke faster under the cap.
Queueing at the DRAM side from CPU traffic does not set the wake time of cores 1-7. The scheduler's woken-frame
prefetch, which lowered the mean busy wake on every one of CPUs 1-7 ([scheduler status](../status/scheduler.md),
open item 11), points to L1D refills of the woken task's saved frame instead.

**Model under test.** Each wake path misses in L3 a few times. If DRAM-side queueing sets those refills' cost, a cap
that cuts CPU bandwidth to a fraction of its uncapped value lengthens each refill by the ratio of uncapped to capped
bandwidth. For the cap below that ratio is 2.5. The model therefore predicted wakes longer by 4.5 to 5.0 µs on
cores 1-3, 86 to 100 µs on cores 4 and 5, and 27 to 106 µs on cores 6 and 7.

**Conditions.** One returning run on port 3-1 (queue entry `1794752040047726287-79c1bfad`), image `76a06142cd87`
built from commit 56bcbecea. The image is the CPU latency bar image: the latency application with streaming on
cores 4-7, the cause, wake-segment and scheduler traces, and an L3 partition. Its busy phase is
split into four sub-phases of 32 wakes per core, uncapped, capped, capped, uncapped (U0, B1, B2, U3). A task at EL1 on
CPU0 writes both bridges in the [vendor sequence](#vendor-sequence) between sub-phases. The cap sets the total limit
on each bridge to bandwidth word 753 and saturation word 483, which is 1,500 MB/s per bridge at the 510 MHz counting
clock. Before the busy phase a warm-up runs the streams for 50 ms uncapped and 50 ms under the largest words (4,095
and 1,023), so the first capped sub-phase does not pay for the limiter's first use.

**Judgement.** For each core the verdict is the mean busy wake of B1 and B2 pooled, minus the mean of U3. U3 follows
the caps, so it shares their warm caches. In three runs of the bar image without a cap, the mean difference on
cores 1-3 spans -0.23 to +0.64 µs against U3 and -0.45 to +0.17 µs against U0 and U3 pooled; that spread is the
resolution. A difference of 2 µs or more on cores 1-3 would confirm the
model, and one under 0.5 µs makes a full NPU workload under the same latency bar the next stage.

**Results.**

| Core | B minus U3, mean of wakes (µs) | Predicted (µs) | Largest B wake minus largest U3 wake (µs) |
| --- | --- | --- | --- |
| CPU1 | -0.18 | +4.5 to +5.0 | +3.00 |
| CPU2 | -0.60 (-0.70 without the thermal service's wakes) | +4.5 to +5.0 | +3.46 |
| CPU3 | -0.35 | +4.5 to +5.0 | +2.42 |
| CPU4 | -2.44 | +86 to +100 | +2.21 |
| CPU5 | -2.98 | +86 to +100 | +32.21 |
| CPU6 | +0.77 | +27 to +106 | +8.38 |
| CPU7 | +1.85 | +27 to +106 | +8.50 |

- **Bandwidth.** The streams ran at 7.64 and 7.65 GB/s uncapped and 3.00 and 3.07 GB/s capped; the 50 ms warm-up
  windows ran at 7.81 and 7.79 GB/s, a ratio of 0.997. The cap therefore bound, and the largest words did not.
- **Bridge operations.** Every operation completed and read back what it wrote. Setting the cap took 36.6 to
  61.8 µs and clearing it 24.4 to 31.4 µs, of which 38 to 51 percent was bridge accesses. The final restore read every
  limiter word back as 0, and a read-only probe afterwards read +0x30 and +0x48 to +0x5c as 0 on both bridges (queue
  entry `1794752114488359547-c13a4325`).
- **Warm-up.** U3 minus U0 is -0.43, -0.32 and -0.39 µs on cores 1-3, inside the 0.5 µs threshold.

Every wake prediction missed by about ten times the uncapped spread, so one run settles the stage.

**Exits.** Every way out of the cap image wrote 0 to +0x30 on both bridges first. A first submission of the image
(queue entry `1794750406816673707-79429d7a`) placed that store behind a `CurrentEL` read in a function that the
terminal tasks call at EL0. The read faulted and the board returned through the watchdog; a read-only probe then
found every limiter word at 0. The image that ran moves the store to the EL1 side of the terminal's supervisor call.
A static check over the linked image (`checks/latency-axi-cap.py` at commit 57e391760) shows that no path from an
EL0 task entry reaches either store, and it refuses the faulting version.

**Decoder.** The latency decoder refused the run's first result although the image returned cleanly. CPU0 selects
rarely during the warm-up, so its 16 kept selections reach back about 105 ms while its 16 kept IRQ dispatches span
14 ms, and 6 selections named dispatches that the IRQ ring had overwritten. The image flags lost IRQ history only
when the loss covers the wake itself. The decoder now names such a selection as having an overwritten origin
(commit 72d81b83a); no wake value depends on that field.

The cap option is not in the tree. Commits 56bcbecea, 57e391760 and 72d81b83a rebuild the image, its check and its
decoder.

## The GPU add waits on memory four times per task

Alone, the stage-1c GPU add ran 4.48 ms per job and moved 0.70 GB/s. The time comes from the program and the
dispatch, as host analysis of the program and the queue shows:

- **Dispatch.** A job runs 8,192 workgroups, each one 32-lane task. The BXM-4-64 MC1 has one cluster, 64 USC slots
  and at most 156 USC tasks (pinned Mesa `src/imagination/common/device_info/bxm-4-64.h`). Less the 103 µs per-job
  overhead that a three-task job measured in stage 1, each task takes 535 ns, 539 GPU clocks at 1008 MHz.
- **Program.** The compiled `apps/queue-add/vector_add.cl` that stages 1 to 1c ran is 28 instruction groups with 10
  temps. (The add now takes its arguments in unified registers once per task, as described in "Arguments once per
  task" below.) It loads the argument words, `a[i]` and `b[i]`, and stores the sum, each through one DMA access of 4 bytes per lane (12 for the
  arguments). The pinned compiler's scheduler (`pco_schedule.c`) puts a data-fence wait after every DMA access and an
  extra fence after the store, so a task waits on memory four times in series. Only other resident tasks overlap
  those waits. No host source determines whether the hardware merges the 32 lanes' accesses into line requests.
- **GPU mapping.** Both leases use 256 KiB pages with the SLC-bypass bit set and the cache-coherent bit clear
  (`platform/a733/gpu_queue.c`), so every load that misses the GPU's own cache and every write-through store goes to
  DRAM. The mapping is ordinary memory, not device memory.
- **Clock.** Power-on programs PLL_GPU0 to 1008 MHz and the GPU clock to that source with divider 1, and checks both
  by readback. The run's image started no GPU performance service, the only path that changes the rate. The GPU supply read 960 mV, the
  1008 MHz point, at return. The run recorded no per-phase clock.

If the waits bound the task, 535 ns equals four memory round trips divided by the resident tasks, so the round trip
is 134 ns times the resident tasks. The unified-store sizing of [the GPU recognizer design](gpu-mimus-compute.md)
allows 89 tasks at 10 temps, so the 64 USC slots would bound residency, and the round trip would be 8.6 µs, against a
205 ns CPU chase in the same phase. The waits therefore do not explain the time at full residency. Either few tasks
are resident (2-4 tasks give a 270-540 ns round trip), or a per-request limit binds: one request per lane access
gives 1,048,576 requests per job, 4.2 ns each. A wider program cannot separate the two, because both predict the
same gain. The request count of the GPU's NSI port can, if those counters count live on the board, which is not yet
shown. No vendor figure for this GPU's buffer bandwidth exists in the datasheet, the manual or the pinned GPU sources.

### Four elements per lane triple the GPU add

The width build of accel-overlap (`SUNSTONE_ACCEL_OVERLAP_WIDTH`) runs the GPU-alone phase with
[add4/vector_add4.cl](../../apps/accel-overlap/add4/vector_add4.cl). Each lane loads four consecutive words of each
vector with one access and stores the four sums with two 2-word stores, so a job runs 2,048 workgroups. The program
that this run used loaded its arguments in every lane; it had 18 temps and five serial memory waits per task. The
add now takes its arguments in unified registers once per task, and the counter build's per-lane mode reproduces the
earlier form.

One returning run on port 3-1 (entry `1794714617637336813-d6d9ac0d`) gave:

| Measurement | One element per lane (stage 1c) | Four elements per lane | Predicted |
|---|---|---|---|
| Pipelined rate | 225 jobs/s (0.70 GB/s) | 676 jobs/s (2.13 GB/s) | 550-850 jobs/s |
| Serial slot job | 4,484 µs | 1,495 µs | 1.2-1.8 ms |
| 1 MiB output maintenance | 20 µs | 104 µs | |

Every compared output matched its reference, the run returned with no GPU fault, PLL_NPU kept its word and lock, and
the top point held. The gain of 3.0 times matches five waits carrying four times the bytes of four waits, at unchanged
residency. Few resident tasks and a per-request limit both predicted this gain, so the run does not separate them;
the request count per job of the GPU's NSI port can.

Mapping the leases without SLC bypass, so that GPU misses can use the system-level cache, is a separate candidate. It
needs its own hypothesis after the NSI counters are shown to count.

### NSI counters

The request count per job on the GPU's interconnect port separates the two explanations. The A733 interconnect (NSI)
gives each initiator port a bank of traffic counters at 0x02020000 + 0x200 × port + 0xc0: an enable word, a clear
word, a period word, and read-only counts of read and write requests, data (16-byte units) and latency. Port 6 is the
GPU and port 18 the NPU (vendor sunxi-nsi.h lines 377-385; sun60iw2p1.dtsi ia_pmu_data_unit).

The counter owner ([drivers/dram/a733_nsi_counters.c](../../drivers/dram/a733_nsi_counters.c), OS option
`SUNSTONE_ACCEL_NSI_COUNTERS`, off by default) holds only these two banks. It reads all eighteen words before any
write and keeps them as reset values, and refuses a bank whose enable bit is already set. A phase follows the vendor's
sequence (`__nsi_pmu_timer_store_v2`): period, disable, clear, enable, then 10 µs. Each written word is read back. The
end of a phase disables the bank, reads the counts twice 10 µs apart, and restores the period, clear and enable words
to their reset values. A failed readback restores every programmed bank and refuses later writes. A failed run's
GPU quiesce restores any bank left programmed. The owner writes six words in all, three per bank, and no QoS,
priority, mode or limit word. [checks/nsi-counters.c](../../checks/nsi-counters.c) runs the sequence against a
register model, with a failing or corrupt access injected at every read, write and readback.

The vendor device tree places port 6 in the GPU_TOP power domain and port 18 in the NPU domain. A write to a port
in a powered-off domain can hang the interconnect, so the OS owner
([drivers/dram/a733_nsi_counters_guard.c](../../drivers/dram/a733_nsi_counters_guard.c)) refuses every access to
the port-6 bank while GPU_TOP is not on. The GPU power controller calls it when a power-off begins, before any OFF
step, and the owner then restores the bank while GPU_TOP is still on. From then until the controller finishes the
next power-on, a call that would reach the bank is refused, and the bank starts refused until the GPU's first
power-on. Each access sets an in-flight bit before it tests the refusal, with IRQs masked, so a power-off that
arrives during a call refuses the rest of that call and waits for at most the one access already under way. Such a
bank, and any bank whose restore missed, may hold programmed words while it is refused. The next power-on restores
its CYCLE, CLR and ENABLE words to the values OPEN read, each read back, while GPU_TOP is on; if a call holds the owner
at that moment, the call restores the bank before it returns. The guard therefore does not depend on whether
GPU_TOP's power-on resets the NSI words.
[checks/nsi-counters-gpu-power.py](../../checks/nsi-counters-gpu-power.py) runs the owner with the GPU platform and
power controller against a modeled GPU_TOP: no access when the counters are unused, the restore before the TOP5 OFF
command, refusal with no access while GPU_TOP is off, a power-off in the middle of a call, use after the next
power-on, and the restore at a power-on that keeps the words, from the power-on and from a call that holds the owner.
Moving the restore after the OFF command, dropping the refusal, or dropping either power-on restore makes it fail.
The NPU domain stays on once the NPU has started: its local stop leaves domain 4 on (drivers/npu/a733_npu_startup.c).

The application reaches the owner through the GPU call gateway, from the GPU owner task only. An earlier counter build
of accel-overlap ran four counted phases: idle for 100 ms, then the GPU alone, the NPU alone and the core-2 stream
alone, one second each. Those phases set the period word to its largest value, 7.16 s at the 600 MHz NSI clock, and
sampled at half of each phase. Two window probes followed: the GPU alone on port 6 and the NPU alone on port 18, 600 ms each, with
a 100 ms period and a sample every 5 ms. The vendor's readers print each count times its unit with no division by
time, and the driver calls the period a sample timer, so the probes tested whether a count only becomes visible when
a period ends.

One returning run on port 3-1 (entry `1794721288049775573-7d82471a`) showed that the counts latch:

- **Counted phases.** Every count read 0 in all four counted phases, before and after the disable, because no
  period ended inside them.
- **Window probes.** Each count stayed 0 until the first period end, 100.1 ms after enable on port 6 and 101.1 ms on
  port 18. It then stepped once per period, 100.2 ms and 100.0 ms, to that period's total, and held that value
  until the next period end.
- **The period clock.** The NSI clock runs at 600 MHz, as the vendor device tree assigns it to both ports
  (`master_clks`).
- **Readbacks and rates.** Every readback matched, open and close returned OK, and the GPU and NPU rates fell in
  their bands.

A count therefore reports a completed period only. **Every phase that reads the counters needs a period that ends
inside it, and the owner must sample at the period ends:** each sample comes just after an end and is that period's
total. A phase shorter than one period reads 0.

The probe periods gave these counts per job:

| Port and direction | Data units (16 B) | Ratio to the bytes moved / 16 | Requests | Mean latency |
|---|---|---|---|---|
| GPU, read | 201,867 | 1.54 | 102,859 | 421 ns, 29.1 requests outstanding |
| GPU, write | 131,235 | 2.00 | 32,833 | |
| NPU, read | 36,172 | 1.61 | 3,230 | |
| NPU, write | 32,790 | 1.46 | 2,690 | |

The GPU counts fit a model of the four-elements-per-lane add in which a data unit is one 16-byte beat:

- **Vector loads:** each lane's two 16-byte loads merge into 32,768 four-beat line requests, 131,072 beats.
- **Argument loads:** each of the 65,536 lanes loads the 12-byte argument block in its own one-beat request. These are
  48% of the port's requests.
- **Stores:** each 8-byte store fills a beat, so the two stores per lane give 131,072 beats in 32,768 requests.
- **Residual:** 4,555 read requests and 5,259 read beats remain, with 65 write requests and 163 write beats.

The NPU relu (1,024 rows of 176 16-bit values) writes 32,768 units, 512 bytes per 352-byte row, within 0.07%. Its
reads are those units plus a residual of 3,404 units in 1,182 requests. Its write requests (2,690) fit neither 16-beat
bursts (2,048) nor splits at 256-byte boundaries (2,944).

The two CPU bridges (AXI2HIF, 0x0a030000 and 0x0a040000) have counters too, at +0x80 to +0x94. Their clock
(`cpu_direct`, DRAM0 at 510 MHz) and the path select read open at EL1, and the counters read 0 while disabled
([both bridges read at EL1](#both-bridges-read-at-el1-match-boot0s-values-with-the-limiter-off)). Enabling them needs
writes to +0x20 to +0x28, which no run has made.

### Arguments once per task

Two explanations fit the GPU counts of the four-elements-per-lane add:

- **A request-rate limit.** The GPU's path to DRAM serves a fixed number of requests per second. The add sustained
  69.2 M read requests/s (673.2 jobs/s times 102,859 requests).
- **Low residency.** About two tasks are resident at a time, each waiting on its memory accesses in series. Two
  resident tasks at the measured 421 ns read latency predict 28.5 reads outstanding, against 29.1 measured.

A program that loads its arguments once per task separates them. It removes the 65,536 per-lane argument requests, 64%
of the read requests, and one of the five serial waits. A request-rate limit then gives at least 1.5 times the job
rate; residency gives at most 1.25 times, since four waits replace five.

**The program.** [vector_add4_inline.cl](../../apps/accel-overlap/add4inline/vector_add4_inline.cl) uses the inline
argument ABI of [the compute queue](gpu-compute-queue.md#programs-keep-the-compilers-two-pointer-register-layout), in
which the PDS writes the argument block into unified registers once per task. A job's block is binding 1's address,
a count and a mode word. The queue creates one GPU context per boot, and a context holds one program, so both GPU
phases run this program:

- **Mode 1, arguments per lane:** binding 1 is a 12-byte record of the input address and count, which every lane
  loads, as the four-elements-per-lane add loads its argument block. This phase repeats the earlier measurement.
- **Mode 0, arguments once:** binding 1 is the input itself, and no lane loads its arguments.

The mode is the same for every lane of a job, and both modes compile into one program with 18 temps, as the
four-elements-per-lane add has. [checks/gpu-queue-inline.py](../../checks/gpu-queue-inline.py) checks that the queue's
PDS data and program write the unified registers this program's compiler record reads.

**The counter build.** The counter build of accel-overlap runs eight phases in order: idle, GPU mode 1, GPU mode 0,
the relu at 176, 128, 192 and 256 values per row (1,024 rows each), and the core-2 stream. Each phase starts its
devices, waits 20 ms, then counts both ports over five 100 ms periods. It samples both banks 3 ms before and 2 ms
after each period end, so each pre sample shows the previous period's total and each post sample shows the period just
ended. Every job count is sampled at the same times, and the decoder interpolates the jobs of each period between its
two samples. The core-2 stream and idle are controls: neither moves data through ports 6 or 18. The result is
9,496 bytes, and [host.py](../../apps/accel-overlap/host.py) decodes it with the predictions below
([checks/accel-overlap-counters.py](../../checks/accel-overlap-counters.py) decodes modeled records of each outcome).

**GPU predictions, per job.** Mode 1 must repeat the earlier counts within 2% and its rate within 10%; a miss voids
the comparison. Mode 0 drops the argument requests and their beats and keeps the writes.

| Phase | Read requests | Read units | Write requests | Write units | Jobs/s |
|---|---|---|---|---|---|
| GPU mode 1 | 102,859 | 201,867 | 32,833 | 131,235 | 606-741 |
| GPU mode 0 | 35,000-40,000 (37,323) | 136,331 | 32,833 | 131,235 | Request rate: 1,302-1,855; residency: at most 841 |

If reads alone are limited, mode 0 runs at mode 1's read-request rate: 69.2 M/s, 1,855 jobs/s, 2.76 times mode 1. If
reads and writes share the limit, it runs at mode 1's combined rate: 91.4 M/s, 1,302 jobs/s, 1.93 times. A ratio of at least 1.5 decides for the request-rate model, at most 1.25 for residency, and a ratio between
them decides neither. At 1,855 jobs/s the add would move 5.8 GB/s of vector data, so DRAM bandwidth may bound the
gain first.

**NPU predictions, per job.** Two rules fit the relu's 32,768 write units at 176 values per row:

- **Rows:** every row of at most 512 bytes writes one 512-byte unit.
- **Bursts:** each row rounds up to a whole number of 256-byte bursts.

| Width | Bytes per row | Known units | Rows rule | Bursts rule |
|---|---|---|---|---|
| 176 | 352 | 22,528 | 32,768 | 32,768 |
| 128 | 256 | 16,384 | 32,768 | 16,384 |
| 192 | 384 | 24,576 | 32,768 | 32,768 |
| 256 | 512 | 32,768 | 32,768 | 32,768 |

A rule holds when its write units fit every width within 1%. Width 128 separates the two rules, and width 192 tests
both against the known bytes. Each width's read units are the rule's units plus the 3,404-unit residual, within 3%.
No rate model exists for the other widths, so their rates are checked only at 1,000 jobs/s or more. The controls must
move fewer than 10,000 units per period on each port, 0.05% of a GPU period.

**What a rule means for tile graphs.** The tile-graph planner of
[npu-tiled-execution.md](npu-tiled-execution.md) chooses tensor shapes without regard to row length. Under the rows
rule, a tile whose rows hold fewer than 256 16-bit values moves 512 bytes per row: a 176-value row costs 1.45 times
its bytes, and a 128-value row twice. The planner would then prefer innermost dimensions of 256 values. Under the
bursts rule, rows round up to multiples of 128 values: 128 costs nothing extra and 176 costs as much as 256. If
neither rule holds, the counts give no shape rule. The planner stays unchanged until a run decides.

**Results.** One returning run on port 3-1 (entry `1794731628675614053-3bc9fbc0`, image built from 3c1d021c7) gave
these counts per job:

| Phase | Read requests | Read units | Write requests | Write units | Jobs/s |
|---|---|---|---|---|---|
| GPU mode 1 | 102,767 | 201,687 | 32,800 | 131,107 | 699.9 |
| GPU mode 0 | 37,219 | 136,118 | 32,797 | 131,096 | 1,080.2 |
| NPU, 176 values per row | 3,228 | 36,145 | 2,688 | 32,765 | 10,189 |
| NPU, 128 | 3,100 | 24,884 | 2,048 | 20,480 | 14,654 |
| NPU, 192 | 3,612 | 37,169 | 3,072 | 30,718 | 10,257 |
| NPU, 256 | 5,149 | 45,373 | 4,097 | 40,968 | 8,189 |

Every sample fell on the predicted side of its period end, every pre sample showed the previous period, idle and the
core-2 stream counted 0 on both ports, every output matched its reference, and PLL_NPU and the top point held.

- **GPU: both models missed.** Mode 1 repeated the four-elements-per-lane counts within 0.2% and ran 4% faster.
  Mode 0 dropped 65,548 read requests per job, the 65,536 per-lane argument loads, and kept the writes within 0.05%.
  The rate rose 1.54 times. The decoder's threshold of 1.5 classed this as the request-rate model, but that model
  predicted 1,302 to 1,855 jobs/s and the run measured 1,080, below its range; residency predicted at most 1.25
  times, which the run exceeded. The read-request rate fell from
  71.9 M/s to 40.2 M/s, and the mean read latency from 245.6 to 173.1 NSI cycles. Reads outstanding, rate times
  latency, fell from about 29 to about 12. The port therefore did not run at a fixed request rate in mode 0.
- **NPU: the row-rule prediction missed.** Neither rule fits the four widths, and the read units missed their
  range at 128 and 256 values per row. At 128, 192 and 256 values per row, each write request carries 10 units and
  there is one request per 64 values, so the write units are 1.25 times the bytes written divided by 16. At 176
  values per row the write units equal 512 bytes per row, 1.45 times the bytes. The rows of 192 values moved fewer
  write units than the rows of 176 values, at the same job rate.

| Width | Write units, rows rule | Bursts rule | Measured | Read units predicted (rows rule) | Measured |
|---|---|---|---|---|---|
| 176 | 32,768 | 32,768 | 32,765 | 35,087-37,257 | 36,145 |
| 128 | 32,768 | 16,384 | 20,480 | 35,087-37,257 | 24,884 (miss) |
| 192 | 32,768 | 32,768 | 30,718 | 35,087-37,257 | 37,169 |
| 256 | 32,768 | 32,768 | 40,968 | 35,087-37,257 | 45,373 (miss) |

The arguments-once gain is measured; the GPU throughput model and the NPU row rule remain open. The run returned in
4.50 s from arming, with 4.23 s of phases, against the run's 55 s bound.

### Two descriptions fit the GPU add's rates, and neither predicts them

**Status: open, and the line is stopped.** Arguments once per task already took the measured gain, and no further run
is planned for this question.

The three measured rates of the four-elements-per-lane add come from two distinct configurations. The width build ran
676 jobs/s and the counter build's mode 1 ran 699.9 jobs/s with the same request counts within 0.1%; mode 0 ran
1,080.2 jobs/s. Each per-task time below is (1/rate − 103 µs) / 2,048 tasks, where 103 µs is the per-job overhead
that stage 1 measured on a three-task job.

- **Affine per-task cost.** Per-task time = a + b × read requests per task. Mode 1 makes 50.18 read requests per task
  in 647.4 ns, and mode 0 makes 18.17 in 401.7 ns, so b = 7.67 ns per request and a = 262.3 ns. The fit treats the 16
  write requests per task as part of a. It predicts 699.6 jobs/s for the width build (676 measured, +3.5%). It also
  predicts 215–222 jobs/s for the stage-1c one-element add (225 measured), if that add's loads merge into 36 to 38 line
  requests per task; that run had no counters. If a write request costs as much as a read, a = 139.4 ns and the
  one-element prediction becomes 265–275 jobs/s.
- **Fixed residency at the measured latency.** Five waits of 421 ns over 647 ns per task give 3.25 resident tasks, and
  four waits of 297 ns over 402 ns give 2.96. About three resident tasks therefore describe both modes, with the
  latency each run measured.

Both descriptions have two parameters fitted to two points, and neither predicts the read latency. So neither predicts
the reads in flight (29, then 12), which are the read request rate times the latency. A single-queue fit, latency =
L0 / (1 − rate / capacity), passes through both points with L0 = 216 ns and a capacity of 148 M requests/s; it uses the
same two points.

A rate-only run cannot separate them. For the larger-job build with arguments once (8,192 tasks, about 4 read and 2
write requests per task), the affine cost predicts 379–816 jobs/s, depending on whether writes cost and whether the
1 MiB output maintenance adds to the overhead. Residency of 2.96 to 3.25 tasks with three waits of 250 to 421 ns
predicts 278–502 jobs/s. The two ranges overlap. Separating the models would need the read latency and the requests
per task of that program, which only a counter build measures.


### Width 144: per-row writes, contiguous chunks or whole units for misaligned rows

At 128, 192 and 256 values per row, the relu writes one request of 10 units per 64 values. Two forms fit those widths:

- **A, per row:** each row writes ceil(width / 64) requests of 10 units.
- **B, contiguous:** the output is written in 64-value chunks across row ends, 10 units each.

Both forms miss the measured counts at 176 values per row, where each 8 rows took 21 write requests and 256 units: A gives
24 and 240, B gives 22 and 220. A 176-value row holds 352 bytes, 32 bytes off a multiple of 64, and the aligned widths have
no such offset. A third form takes its basis from the 176 measurement:

- **C, whole units for misaligned rows:** a row whose length in bytes is not a multiple of 64 writes one 512-byte unit
  (32 units). C predicts no request count.

A 144-value row holds 288 bytes, also 32 bytes off a multiple of 64, so 144 separates the three forms.

**The run.** The counter build runs width 144 in place of 192, as phase 5 of the eight, with the graph `relu-w144` of
`tools/npu-fixtures.json` (1,024 rows of 16-bit values). The other phases repeat run `1794731628675614053-3bc9fbc0`
and serve as controls.

**The job-time fit.** That run's four widths give a relu job time of 14.3 µs plus 2.63 ns per write unit. Its residuals
are within 2.5%:

| Width | Write units | Fit (jobs/s) | Measured (jobs/s) |
| --- | --- | --- | --- |
| 128 | 20,480 | 14,671 | 14,654 |
| 176 | 32,765 | 9,953 | 10,189 |
| 192 | 30,718 | 10,517 | 10,257 |
| 256 | 40,968 | 8,194 | 8,189 |

**Predictions per job at 144 values per row.** Jobs/s comes from the fit, within 5%:

| Form | Write requests | Write units | Jobs/s |
| --- | --- | --- | --- |
| A | 3,072 (24 per 8 rows) | 30,720 | 10,516 (9,990-11,042) |
| B | 2,304 (18 per 8 rows) | 23,040 | 13,352 (12,684-14,020) |
| C | not predicted | 32,768 | 9,952 (9,455-10,450) |

The read requests are the same in every form, so they do not decide among them. The output tiles across a row (two at
144 values, each 127 values wide) plus floor(width / 32) / 4 give 3 per row, plus 28 per job: 3,100 within 5%. This
rule fits 128, 192 and 256 and missed 176 by 4%. No form predicts the read units; they are reported against the range
from 128 to 176 values per row, 24,884 to 36,145.

**Decision order.** [host.py](../../apps/accel-overlap/host.py) applies it, and
[checks/accel-overlap-counters.py](../../checks/accel-overlap-counters.py) decodes a modeled record of each outcome:

1. A control that misses voids the run. The controls are both GPU modes, which repeat their counts per job within 2%,
   and the relu at 176, 128 and 256 values per row, which repeats its write requests and units within 1% and its rate
   within 5%. Idle and the core-2 stream move under 10,000 units per period on each port.
2. The write units at 144 values per row pick A, B or C within 1%. The forms lie at least 6.7% apart.
3. The write requests confirm A or B within 1%. Counts that fit no form decide nothing.

**What each outcome changes in the tile planner** ([npu-tiled-execution.md](npu-tiled-execution.md)):

- **A:** a row costs ceil(width / 64) times 10 units, so the planner picks innermost dimensions in multiples of 64
  values. A 144-value row then costs as much as a 192-value row.
- **B:** the cost follows the bytes written (1.25 units per 16 bytes) with no rounding per row. The planner needs no
  row-length rule.
- **C:** a row that is not a multiple of 64 bytes costs 512 bytes. The planner sets the output row stride (descriptor
  word 17, [npu-command-formats.md](../hardware/npu-command-formats.md)) to a multiple of 64 bytes, or picks widths
  that are.
- **No form:** the planner stays unchanged, and 144 becomes a fourth constraint for host analysis.

The planner changes only after a second width, predicted before its run, also fits:

- **After A or B:** 160 values per row. A predicts 24 requests and 240 units per 8 rows; B predicts 20 and 200.
- **After C:** 240 values per row, a 480-byte row 32 bytes off a multiple of 64. C predicts 32,768 units per job, A
  40,960 and B 38,400.

**Results.** One returning run on port 3-1 (entry `1794739767299812242-b733706f`, image built from bc6179ca4, SHA-256
`5331b464…8967`) decided no form. Every control held, so the run is not void:

- Both GPU modes repeated their counts per job within 0.1% (mode 1: 102,757 read requests, 201,668 read units, 32,798
  write requests, 131,096 write units; mode 0: 37,222, 136,126, 32,799, 131,103). The jobs/s ratio was 1.544.
- The relu at 176, 128 and 256 values per row repeated its write requests and units within 0.02% and its rate within
  0.03%.
- Idle and the core-2 stream counted 0 on both ports. Every output matched its reference, PLL_NPU stayed locked, and
  the top point held at the start and the end.

At 144 values per row:

| Quantity per job | Measured | A | B | C |
| --- | --- | --- | --- | --- |
| Write units | 26,623 | 30,720 | 23,040 | 32,768 |
| Write requests | 2,304 | 3,072 | 2,304 | not predicted |
| Jobs/s | 12,189 | 9,990-11,042 | 12,684-14,020 | 9,455-10,450 |

- **Write units** fit no form within 1%: 208 per 8 rows, against 240 for A, 180 for B and 256 for C. The decision stops
  here, so the outcome is "none".
- **Write requests** equal B's count, 18 per 8 rows. Each request carried 11.56 units, against 10 at the aligned widths.
- **Jobs/s** was 12,189. The job-time fit gives 11,860 at the measured 26,623 units, 2.8% below the measurement and
  within the fit's residuals.
- **Read requests** were 2,844 per job, 8.3% below the rule's 3,100, outside its 5% range.
- **Read units** were 30,003 per job, inside the range from 128 to 176 values per row (24,884 to 36,145).

The tile planner is unchanged. Width 144 adds a fourth constraint for host analysis. Both misaligned widths moved more
units than their bytes predict at the aligned widths' 1.25 units per 16 bytes: 208 per 8 rows against 180 at 144, and
256 against 220 at 176. At 144 the request count follows the contiguous chunks, but at 176 it does not (21 against 22).

The admission before the run read a composed state file: the latest port 3-1 state capture (run
`1794738427185556712-c450b701`) with the five NPU entry-gate and PCK4 words of run 3bc9fbc0's NPU-on proof. At the board
the runner read those five words again, read-only over FEL under the port lock, found the NPU on, and used that read.
The run took 32.9 s, with a 6.0 s reset, against the 39.8 s budget.

### No model of the relu's write units fits the five widths

Host analysis of the five measured widths, with no board run. The counts are per 8 rows of the 1,024-row relu, after
the fixed 28 read requests and 306 read units of each job are removed. The descriptor fields are those of the graphs
that ran, decoded with `tools/npu-descriptor-sweep.py`. Each descriptor matches that tool's prediction from the shape
in all 48 words, so the five graphs differ only in their shape fields.

| Width | Row bytes | Row bytes mod 64 | Write requests | Write units | Read requests | Read units | Tile x by y | Row stride (in, out) | Plane stride | Word 19 bits 26-27 |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 128 | 256 | 0 | 16 | 160 | 24 | 192 | 127 x 2 | 256, 256 | 262,144 | set |
| 144 | 288 | 32 | 18 | 208 | 22 | 232 | 127 x 2 | 288, 288 | 294,912 | set |
| 176 | 352 | 32 | 21 | 256 | 25 | 280 | 127 x 2 | 352, 352 | 360,448 | set |
| 192 | 384 | 0 | 24 | 240 | 28 | 288 | 127 x 2 | 384, 384 | 393,216 | set |
| 256 | 512 | 0 | 32 | 320 | 40 | 352 | 127 x 2 | 512, 512 | 524,288 | set |

- **Word 19 bits 26-27 do not separate the widths.** The bits are clear only when the output's size in bytes is not
  a multiple of 64. A 1,024-row output of any width is a multiple of 64 bytes, so the bits are set in all five graphs.
- **The excess write units** are counted against 1.25 units per 16 bytes, which fits the three aligned widths. They
  are 28 per 8 rows at 144 (3.5 per row) and 36 at 176 (4.5 per row). The two widths share both the bytes past each
  row's last 64-byte boundary (32) and the row-start offsets modulo 128 (0, 32, 64 and 96). The excess still differs,
  so neither quantity alone sets it. In the tile layout, the second tile of a row holds 17 values (34 bytes) at 144
  and 49 values (98 bytes) at 176. Both start 254 bytes into the row, which is not 16-byte aligned.
- **Read requests** at 144 are 22 per 8 rows, fewer than the 24 at 128. A rule that grows with the row's tiles or
  bytes cannot give that. The earlier rule (output tiles plus floor(width / 32) / 4 per row) gives 24.

**Models tested.** Each family below was tested against all five points:

- Writes split per row, per 127-value tile segment, or contiguous across rows.
- Segments taken in row order or in tile order, with time-adjacent contiguous segments merged.
- Requests split at 64-, 128-, 256- or 512-byte boundaries.
- Units per request equal to a full burst, the 16-, 32- or 64-byte granules it touches, or its length, plus 0 to 4.
- Linear fits of one or two terms in the bytes, the segments, the granules touched and the granules partly covered.

No model fits the write units of all five widths within 1%. The best models fit three of them (128, 192 and 256). No model
fits the read requests or the read units.

One two-term expression reproduces the write requests at all five widths: half the 64-byte granules touched by the
tile segments, minus a quarter of the 128-byte granules they cover partly. Its coefficients were fitted to these five
points, and it says nothing about the units, so it is not a model. It would predict 18 requests per 8 rows at 160
values per row.

**No sixth width follows**, since no model predicts one. The SDK simulator computes outputs only and reports no
memory traffic, so a descriptor mutation in the simulator cannot separate traffic models. One board measurement would
separate the two remaining causes. The output row stride is a confirmed field. A 144-value relu whose output rows sit
at a 320-byte stride keeps the tile layout and moves each row to a 64-byte boundary. If the excess follows the row
alignment, it falls; if it follows the tile segments, it stays at 28 units per 8 rows. That run would execute a graph changed after
compilation, so it needs its own approval. The tile planner stays unchanged.

### Stride 320: row alignment or tile segments

A run of the 144-value relu with each output row padded to 320 bytes separates the two remaining causes of the
excess write units. [tools/npu-row-stride.py](../../tools/npu-row-stride.py) changes the compiled graph's output row
stride (descriptor word 17, bits 0-15, a confirmed field) from 288 to 320 bytes. It also widens the output tensor
record to 160 x 1,024 values, so the OS allocates 327,680 bytes of output rows. Every other descriptor word and the
input keep their compiled values. Each row then starts on a 64-byte boundary, and the tile layout is unchanged.

**Simulator check.** `tools/npu-row-stride.py simulate` runs the changed graph in the SDK simulator with its output
prefilled with the byte `0xa5`, which as a 16-bit value is negative, so no relu output can produce it. The output was
widened to the slot's 532,480-byte write window. The first 288 bytes of every row equal the compiled graph's output,
the 32 padding bytes of every row keep the pattern, and none of the 204,800 bytes past 320 x 1,024 changed. The board
graph, with the 327,680-byte output, passes the same checks and is byte-identical to the simulated one.

**Containment.** The OS layout gives the changed graph a 331,776-byte output allocation: 81 pages, 327,680 bytes plus
the runtime's 64, rounded up. Each graph holds its own slot, and a slot's write window is 532,480 bytes, the image's
tensor bound of 528,384 bytes (set by the 256-value relu) plus 64, rounded up to pages. The window holds only this
graph's output, since the graph has no memory pool. A write past the window faults in the NPU MMU. A stray write
inside the window but past the allocation lands only in this slot's own unused pages, which no other graph or task
maps. The simulator check covered the whole window.

**Prefill and cache maintenance.** For a graph whose reference is longer than its input, the application fills the
output tensor with `0xa5` once at registration and marks it dirty. The queue cleans and invalidates every dirty range
to the point of coherency before the graph's first job ([npu_app_queue.c](../../runtime/npu_app_queue.c),
`clean_dirty`, called from `ss_npu_queue_submit`; the cache operation is `CPU_CLEAN_INVALIDATE` in
[npu-queue.c](../../apps/os/npu-queue.c)). Before the CPU reads an output, `ss_npu_queue_acquire_handle` cleans and
invalidates it again, and the output check runs after that call. [checks/npu-app-queue.c](../../checks/npu-app-queue.c)
covers both steps: the first submit cleans each output once, and an acquire cleans the outputs again. The reference
holds the relu's 288 bytes and 32 bytes of `0xa5` in every row, so the check compares the valid bytes and the padding.

**Predictions per 8 rows**, with 128 times these per job. The controls and the void rule are those of the width-144
run, and the stride graph takes phase 5. The write units decide within 1%:

| Outcome | Write units | Write requests | Jobs/s |
| --- | --- | --- | --- |
| Alignment, 1.25 units per 16 bytes | 180 (23,040 per job) | not predicted | 12,684-14,020 |
| Alignment, 16-byte beats plus 2 per request, 3 requests per row | 192 (24,576) | 24, which confirms this form | 12,035-13,302 |
| Tile segments | 208 (26,623), as the compiled 144 graph | reported | 11,580-12,798 |

Both alignment forms give 160, 240 and 320 units at 128, 192 and 256 values per row. They differ when a row ends
partway through a 128-byte request. The alignment rates come from the job-time fit; the tile rate is the compiled
144 graph's measured 12,189 jobs/s, within 5%. The input is unchanged, so the reads are reported against the compiled
graph's 22 requests and 232 units per 8 rows.

**What each outcome changes in the tile planner:**

- **Alignment:** the planner pads every output row stride to a multiple of 64 bytes. At 144 values per row that saves
  13.5% (180) or 7.7% (192) of the write units, for 11% more output memory. The second width is 176 at a 384-byte
  stride: 220 units per 8 rows (1.25 units per 16 bytes) or 240 (beats plus 2 per request), against 256 at the
  compiled stride.
- **Tile segments:** padding does not help, and the planner stays unchanged.
- **No outcome:** the planner stays unchanged.

**Results.** One returning run on port 3-1 (entry `1794741599502372637-a81ae704`, image built from 579f6163e, SHA-256
`84157dd8…d87e`) matched no outcome. Every control held, so the run is not void:

- Both GPU modes repeated their counts per job within 0.1%, and the jobs/s ratio was 1.543.
- The relu at 176 and 128 values per row repeated its write requests, write units and rate within 0.03%. At 256 the
  counts repeated within 0.01%, and the rate, 7,793 jobs/s, was 4.8% below run 3bc9fbc0's 8,189, inside its 5% range.
  The run ran between two runs of the scheduler's latency series on the same board.
- Idle and the core-2 stream counted 0 on both ports. Every output matched its reference, including the stride
  graph's 32 bytes of padding in every row. PLL_NPU stayed locked, and the top point held.

The stride graph, per 8 rows:

| Quantity | Measured | Alignment, 1.25 per 16 bytes | Alignment, beats plus 2 | Tile segments |
| --- | --- | --- | --- | --- |
| Write units | 232 (29,693 per job) | 180 | 192 | 208 |
| Write requests | 20 | not predicted | 24 | reported |
| Jobs/s | 11,583 | 12,684-14,020 | 12,035-13,302 | 11,580-12,798 |

- **Write units** fit no outcome within 1%, so the decision is "none". Padding the rows to 320 bytes raised the write
  units by 11.5% over the compiled 144 graph, from 208 to 232 per 8 rows. It raised the write requests from 18 to 20.
- **Jobs/s** was 11,583, 7.0% above the job-time fit at the measured units (10,823).
- **Reads** repeated the compiled 144 graph: 22 requests and 232 units per 8 rows (2,844 and 30,001 per job).

Rows that start on 64-byte boundaries do not remove the excess write units; they add to it. Padding output rows to 64
bytes therefore costs write traffic at this width, and the tile planner stays unchanged.

The admission before the run read the port 3-1 state capture of run `1794739767299812242-b733706f` with that run's
five NPU entry-gate and PCK4 words. At the board the runner read those words again under the port lock, found the NPU
on, and used that read. The run started at 2026-11-15T11:20:08Z and completed at 11:20:42Z (34.1 s, with a 6.0 s
reset), against the 38.9 s budget.

## Stage 2: DMA completion timing

DMA is a separate later stage. Its known work:

- **The DMA wake path takes two task hops and a 1 ms fallback poll.** The completion interrupt wakes a service task, which
  then wakes the waiting task, and a 1 ms timer polls in case the interrupt is missed. Both break the event-driven driver
  rule, and the hops add to the 250 µs budget. The waiting task must be notified from the interrupt directly.
- **The DMA0 RAM-copy service has no board record.** Its one run was refused before launch. The board-qualified DMA scope
  is the cyclic DMA0 I2S0 loopback ([memory-dma.md](../status/memory-dma.md)).
- **The NPU beside the RAM-copy service** is covered by case 10 of
  checks/accelerator-shared-owner.py, which runs the NPU local stop beside the DMA0 owner's final verification on real threads.

## Stage 3b: NPU jobs on the service core add no wake time on cores 1-7

A cap on CPU bandwidth did not change the wake time of cores 1-7, so queueing in the DRAM controller from CPU traffic does
not set their wake tail. Stage 3b runs the NPU instead, with the NPU's interrupt (INTID 97), its owner tasks and the task
that submits its jobs all on CPU0, the service core. It measures two things in one run: whether NPU traffic beside CPU
streams lengthens the wakes of cores 1-7, and how many NPU jobs per second survive the streams. Status: measured on the
board in three runs.

### Image

The `ret-latency-npu` recipe of `tools/gate_images.py` is the cores 1-7 bar image (CPU0's tick releases CPUs 0 and 5,
CPUs 4-7 stream, the cause, wake-segment and scheduler traces) with `SUNSTONE_LATENCY_NPU`:

- **Placement.** The [image selector](../../cmake/a733-os.cmake) sets `OS_NPU_CORE=0u` for
  the OS core and the image tables. The tables route INTID 97 to CPU0. The NPU boot,
  client and runtime tasks run on that core. Without the option they use CPU1.
  The [placement check](../../checks/latency-npu.py) compares the linked interrupt route
  with the task affinities in `os_npu_start` and the route required by `os_npu_irq_bind`.
  It must reject an image that routes the interrupt to CPU0 with the owner on CPU1.
- **Graph.** Stage 1b's relu: 16 rows of 176 int16 values (`tools/npu-fixtures.json`), 5,632 bytes in and out per job, eight jobs in flight. The input
  regions are those of the stage 1b run, byte for byte; the latency application's session pins their addresses and
  SHA-256 digests, and `checks/latency-npu.py` repacks them from the `npu-graphs` fixture and compares.
- **Producer.** `apps/latency/npu.c` runs at EL0 on CPU0 at priority 2, below the wake tasks. It opens the queue and
  registers the graph before the idle phase, and closes it after the busy phase, so neither cost falls in a measured window.
  After each run of jobs it waits for the last job, then compares that job's output with the simulator reference.

### Phases

1. The idle phase, with the NPU open and idle.
2. The NPU-alone window: 200 ms of continuous jobs with no stream running, opened after 64 completions.
3. The streams start on cores 4-7.
4. The busy phase in four sub-phases of 32 wakes per core: NPU off, on, on, off. One run of jobs spans both on
   sub-phases. It reaches 64 completions before the first opens, and its last job completes before the second off
   sub-phase begins.

Each window records its start and end, the completed-job count and every core's stream sweeps at both edges. The NPU
section follows every other section of the result, with its own footer (`apps/latency/npu.h`), and `apps/latency/host.py`
refuses a section in which an off sub-phase ran a job, a run outlasted its windows, a stream moved in the NPU-alone
window or an output differed.

Nested deadlines, inside the 8 s run budget: open and registration 2 s, one job 1 s, warm-up 100 ms, drain 100 ms, one
busy sub-phase 250 ms, close 1 s. Each is several times its expected time: the open of the 96-graph encoder took 285 ms,
64 jobs take 0.4 ms at stage 1's NPU-alone rate of 177,768 jobs/s, and a sub-phase holds 32 wakes at 1 ms. With every
deadline reached the run takes about 5 s. A miss stops the run with a failure detail from `0xd01` to `0xd0e`.

### Predictions and judgement

`apps/latency/npu-judge.py` judges the runs. For each of cores 1-3, the verdict is each run's mean wake in the on
sub-phases minus its mean wake in the off sub-phase after them, averaged over three runs, against 0.5 µs and 2 µs, as in
stage 3a.

- **Cores 1-3.** The on-minus-off mean stays under 0.5 µs. A difference of 2 µs or more would mean contention between NPU
  and CPU traffic in the DRAM controller lengthens the wakes.
- **Cores 4, 6 and 7.** The difference stays inside the in-run null, the second off sub-phase minus the first.
- **Largest wakes.** The maximum wake in the on sub-phases exceeds the maximum in the off sub-phase after them by at most
  3 µs on each core.
- **NPU alone.** 160,000-195,000 jobs/s, within 10% of stage 1's 177,768 jobs/s with the producer on CPU1. A rate
  outside that range would mean the NPU ran at another clock point or CPU0 delays its completions.
- **NPU loss.** The job rate in the on sub-phases falls 45-60% below the NPU-alone rate. Stage 1b measured 53% with five
  streams and 29% with one; the loss is a measurement and does not decide the stage.
- **CPU0 and CPU5.** CPU0's own largest busy wake in the on and off sub-phases is the cost of placing the NPU there.
  CPU0's tick releases CPU5's wakes, so CPU5 is reported apart and is not judged.

### Results

**Conditions.** Three returning runs on port 3-1 (queue entries `1794768349005512237-d9663a1e`,
`1794768381004364085-1649bff4` and `1794768411282102304-ff080e61`), image `9e1db0391c1b` built from commit f9523c0dd.
The clocks are the approved points: CPU-L 1794 MHz, CPU-B 2002 MHz, DRAM 2040 MHz and the NPU at 852 MHz and 800 mV.
Each run took 24.9 to 26.2 s on the runner, 6.5 s of it in the launch and upload.

**Wakes.** On-minus-off is each run's mean wake in the on sub-phases (P1 and P2) minus its mean in the off sub-phase
after them (N3). The values are the mean of three runs, with the per-run range in brackets.

| Core | On minus off, mean of wakes (µs) | Zone | Largest on wake minus largest off wake (µs) | In-run null N3 minus N0 (µs) |
| --- | --- | --- | --- | --- |
| CPU1 | -0.84 (-1.00 to -0.67) | under 0.5 | +1.83 | -0.59 |
| CPU2 | -0.66 (-0.87 to -0.37) | under 0.5 | +1.08 | -0.63 |
| CPU3 | -0.53 (-0.66 to -0.37) | under 0.5 | +1.92 | -0.69 |
| CPU4 | +0.77 (+0.62 to +0.88) | inside the null | -0.17 | +0.02 (-1.59 to +1.17) |
| CPU6 | -0.10 (-0.59 to +0.35) | inside the null | +3.17 | -0.54 (-1.36 to +0.30) |
| CPU7 | -0.36 (-0.60 to -0.22) | inside the null | +0.67 | -0.26 (-1.08 to +0.39) |
| CPU5, released by CPU0's tick, not judged | +0.61 (+0.04 to +1.41) | outside the null | +7.71 | -1.56 (-2.33 to -1.17) |

The mean wake on cores 1-3 is shorter with the NPU running than without it in every run, so NPU traffic beside the CPU
streams does not lengthen their wakes. On CPU2, leaving out the wakes at the thermal service's 25 ms period gives -0.66 µs
as well. The largest wakes of the on sub-phases exceed those of N3 by at most 1.92 µs on cores 1-3 and 3.17 µs on CPU6.

**NPU throughput.**

- **Alone**, with no stream running: 142,975 to 143,020 jobs/s in the three runs. The prediction of 160,000 to
  195,000 jobs/s missed; stage 1 measured 177,768 jobs/s with the owner on CPU1 and without the latency diagnostic. The
  spread is 0.03%, so the rate is set by a fixed cost per job: 6.99 µs, against 5.63 µs in stage 1. These runs do not
  separate the candidates, which are CPU0's other work (its tick releases two cores, and the OS services run on it)
  and the diagnostic's scheduler and wake-segment traces, which record each interrupt.
- **Beside the streams** of cores 4-7: 77,228 to 78,377 jobs/s, 45.2 to 46.0% below the rate alone (predicted 45 to
  60%).
- **Streams.** The off sub-phases ran at 7.56 to 7.82 GB/s and the on sub-phases at 6.88 to 7.07 GB/s. The NPU's
  77,000 jobs/s move about 0.87 GB/s, so the streams lost about as much bandwidth as the NPU used.
- **Setup.** The queue opened in 107.6 ms and closed in 1.0 ms, both outside the measured windows. Every compared
  output matched the reference, and the off sub-phases ran no job.

**CPU0.** CPU0's largest busy wake was 44.96 µs in the on sub-phases and 50.79 µs in the off ones (maximum over three
runs), against a prediction of 45 to 60 µs off and 2 to 15 µs more on. That figure covers only part of CPU0's wakes. CPU0
does not stream, so a release counts as a sample only when CPU0 is idle (`admitted` in `apps/latency/workload.c`). With
the NPU on, the releases that found CPU0 running the producer or the owner were not sampled. CPU0's 32 samples then
took 87 to 138 ms instead of 33 ms, with gaps of up to 15 ticks between them, while CPU5 kept its 1 ms period. The wake
latency of a CPU0 task that preempts NPU work is unmeasured.

**Conclusion.** NPU work placed on CPU0 at 77,000 jobs/s does not lengthen the wakes of cores 1-7. Interference between
NPU and CPU traffic in the DRAM controller is therefore not what sets their wake tail. The NPU keeps 54% of its alone
rate beside four streaming cores. Two questions stay open: the 20% lower NPU-alone rate with the owner on CPU0, and
CPU0's own wake latency while it runs NPU work.

### Host evidence

`checks/latency-npu.py` runs the `latency-npu-model` recipe on QEMU's multi-threaded TCG. In the model the NPU is a
stand-in device whose jobs complete one at a time on CPU0's virtual timer interrupt. The model prints its whole result,
and the board decoder takes it with every section; only the cause events, which QEMU does not implement, are not decoded.
The check also reads the route of INTID 97 in both images and runs the judge on the decoded model result. QEMU's times are
not the board's, so the model is functional evidence only.
