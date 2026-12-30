# NPU

SunstoneOS executes application-supplied neural graphs on the Allwinner A733
Neural Processing Unit (NPU) through either a synchronous service or a resident
command queue. The native FreeRTOS runtime owns model admission, private device
Memory Management Unit (MMU) page tables, clock and shared Static RAM (SRAM)
transitions, Generic Interrupt Controller (GIC) interrupt ID 97, and fault
retention. The [NPU implementation](../npu.md) details both programming
interfaces and the offline host compiler and simulator dependencies.

**Native compilation.** The [SunstoneOS graph application](../../apps/npu-graphs/compile.c)
calls the [C library](../../tools/npu/README.md) under FreeRTOS. It checks
each binary before registration. On 3-1 the [basic and extended runs](../evidence/npu.jsonl)
(`1798489468912256318-aa427c37`, `1798490809866191032-a1f970a9`) matched
all 85,528 simulator bytes across 23 graphs including the first Mimus
query projection. The key projection has host evidence only.

In `1798491221515787897-84aaa63f` all six shader binaries matched. Exp,
Floor, Gather, Resize and Pad agreed on every output. At Sin element 628
(input −0.1591796875) the NPU gave `0xb113` and both simulators gave
`0xb112`. Silicon gives the closer value to sin(x) for this input.
For that binary the default emulator models the SDK result. After scaling the input by the stored
binary32 reciprocal of π, truncating the sine to binary32 lands at magnitude
2597/16384, halfway between these half codes. Ties round to `0xb112`.
The difference is 2⁻¹³ here. A later capture of both factors led to the
[device arithmetic model](../npu-conformance.md#finite-binary16-inputs).
Changing the paired Sin instruction
to mode 2 matched the simulator but failed on 2,037 of 2,048 bytes on 3-1
(`1798497594210822864-ed547b96`). We withdrew that mode. In the same
run the two-stage convolution and ten other graphs matched. The application
spent 3.340 ms compiling all twelve, including 2.176 ms on the projection.
The largest binary used 34,248 of 52,104 reserved output bytes. This excludes
stack and source tensors. All four runs closed and returned normally.

**Current Sin and Exp.** Both [new shaders](../npu-conformance.md#finite-binary16-inputs)
matched all 63,488 finite inputs per operation on 3-1 against an independent
binary128 calculation with A733 rounding, saturation and subnormal handling.
The original SDK binaries remain available for explicit comparisons.
The [broadcast matrix check](../npu-conformance.md#broadcast-matrix-offsets)
also uses independent arithmetic. The SDK export advances singleton batch
dimensions and can read past both operands. The loader rejects that export.

**LeNet.** A [source rebuild](../npu-conformance.md#lenet) ran all four
layers and linked UINT8 Softmax on 3-1. Three inputs matched the simulator
on all 30 logits and 30 half probabilities. The host alone can read the
original 0x10020 model.

**Handwritten digits.** On 3-1 (`1798497870954915259-292d9547`) two
source-built 8×8 classifiers each matched 968 simulator bytes for 121
held-out images. The 2,720-byte graph matched the pinned compiler exactly
with explicit scales. Native calibration differed by one binary32 step in
the output scale. The emulator and hardware still matched every output.
Both variants and the floating-point model classified 115 images correctly.
The NPU runs both Conv/ReLU stages. Channel sums and the final decision
are host postprocessing. The training and evaluation sets contain only
zeros and ones. This does not qualify a general vision network.

A [ten-class network](../npu-conformance.md#larger-graphs-and-connected-stages)
ran both convolutions and the classifier on 3-1 with a CPU conversion
between them. It classified 345 of 360 held-out images correctly, matching
the floating-point accuracy. Keeping the intermediate in UINT8 instead
allowed a single joined submission and scored 344/360. All 3,600 scores
matched the emulator.

**Whole encoder on the board.** In [run 1798499054462256626-a9730653](../evidence/npu.jsonl)
a SunstoneOS application on CPU6 compiled all 81 Mimus graphs using
[`npu_encoder_block`](../../tools/npu/encoder.c). All 15,618,192 payload bytes
matched the deployed pack. The host prepared quantized tensors and formats.
The application reused 1,805,892 input bytes and 2,389,084 output bytes,
plus a 64 KiB comparison buffer and a 64 KiB task stack. The compiler calls
took 1,019.384 ms in total, with a maximum of 87.502 ms. The timer excluded
file reads and comparison. [A separate run](mimus.md) executed these graphs.

[Run 1798500311975092226-49f39abb](../evidence/npu.jsonl) used the same
application, tensors and reference pack with the [shared CRC](../../include/nbg_crc.h).
All bytes matched again. Compiler time was 723.220 ms with a 60.878 ms
maximum, 29.1% less total time in this pair.
[Run 1798532824494400823-574fd57d](../evidence/npu.jsonl) packed coefficients
through a bit buffer. CPU6 compiled the same 81 graphs in 497.842 ms,
another 31.2% reduction, with identical bytes. The slowest graph uses
the separate 16-bit subsampler and still took 61.665 ms. To reproduce
these bytes use `NPU_ENCODER_REFERENCE`. The [native layout](../npu-conformance.md#encoder-layout)
preserves the arithmetic and reduces recognition time.

The NPU and source emulator matched the pinned SDK on
[84 jobs](../npu-conformance.md#physical-comparison-and-remaining-work).
The application rebuilt four of the five graphs. The source emulator also
ran all 125 operations in the published ShuffleNetV2 graph on CPU6. Its
original floating-point weights and calibration are unavailable. The host
[rebuilt all quantized filters](../../tools/npu/README.md#rebuilding-the-published-shufflenetv2-filters).
One graph now runs the filters and shuffles on the NPU. All five scores
matched. The [paired comparison](../npu-conformance.md#rebuilt-shufflenetv2)
took 2.65 ms per image versus 2.95 ms for the published model.
The advantage held over 1,000 timed frames with and without concurrent
CPU preparation. Energy use and thermal equilibrium remain unmeasured.

**Image classifiers.** With [interleaved RGB](../npu-conformance.md#interleaved-rgb)
MobileNetV1 matched all 1,001 SDK scores per frame in 1.370 ms versus 1.421 ms.
With concurrent CPU and GPU work, [42,000 measured frames](../npu-conformance.md#interleaved-rgb)
averaged 1.350 ms versus 1.402 ms after six minutes of warmup.
Keeping ten rounded [MobileNetV2 projections](../npu-conformance.md#rounding-and-residuals)
in SRAM reduced the sequence from 26 to 16 graphs. In a paired run
with serial preparation the native sequence took 1.371 ms per frame
and the SDK graph took 1.536 ms. Each matched its own simulator on all
96 timed frames. The SDK adds before rounding the projection, changing
the scores by up to six codes. [Inception](../npu-conformance.md#inception)
matched the SDK on all three inputs. It still spills more data to DRAM.

**Emulation on the board.** In [run 1798499744478386434-87b820b4](../evidence/npu.jsonl)
a separate application on CPU6 called `npu_emulate` for 97 SDK input/output
pairs, including 16 aliases. All 7,303,168 output bytes matched. Calls took
4,859.879 ms in total, excluding reads and comparisons. The application
reused 7,316,216 bytes including graph, workspace and comparison buffers.
It submitted no work to the NPU.

**Cooperative cancellation.** In [run 1798500544314276988-12498621](../evidence/npu.jsonl)
the application stopped compilation after a kernel write and emulation after
one frame. Both calls returned zero. Retrying in the same buffers matched
all 1,363,088 graph bytes and 45,056 output bytes. The application released
its memory and returned. This checks CPU work before submission.

**Whole encoder on the host.** With the deployed calibration, recompiling
from the Mimus weights reproduced both layouts of the graph pack (16,490,496
and 15,769,600 bytes) and the 16 KiB layer table exactly. The smaller pack has
145 slots, 81 payloads and 2,876 operations. One reused emulator workspace
matched 7,303,168 reference bytes across 97 non-spare slots in the older
layout. See [speech comparisons](mimus.md) for independently calibrated graphs.
The library covers specific profiles. It cannot compile arbitrary ONNX graphs.

**Implemented.** The synchronous API copies concatenated logical tensors and
supports local stop and restart after `CLOSE`. The resident queue uses shared
tensor buffers and [three priority FIFOs](../designs/scheduler-dispatch.md#npu-ordering).
Fences and backpressure are local to each FIFO. It supports runtime graph registration, zero-copy tensor links,
joined command sequences, and internal clock gating. Closing the resident queue
is final for the OS boot lifetime. Both internal idle clock gating and the
synchronous service's local stop leave power domain 4 and the shared 800 mV
DCDC2 supply powered.

On 3-1, CPU6 sent a request to the NPU producer on CPU1. After
`ss_npu_queue_wait_any()` reported the wake, CPU1 read the request
and submitted 30 low-priority graphs followed by one high-priority graph.
With and without a sender, the high-priority graph finished before the
low-priority tail and all 31 outputs matched. The round timer excludes the wake.
[Queue ordering and cross-core delivery](../evidence/npu.jsonl)
cover runs `1798268576857412666-aa330dba` and `1798271059753429390-a2feb876`.

[Run 1798271814929883438-118f5ecc](../evidence/npu.jsonl) timed CPU6
publishing a request through CPU1 checking its sequence number. With
no competing test task, the median was 4.292 µs and the maximum was
8.167 µs. With a priority-1 loop on CPU1 below the priority-2 producer,
the median was 3.854 µs and the maximum was 4.042 µs. Each phase delivered
32 requests in order. The graphs ran after both phases.

**Host-checked.** [Service checks](../../checks/os-npu-service.py) cover
construction, resource declarations, graph admission, synchronous restart, and
thermal cancellation with modeled hardware effects.
[Queue and sequence checks](../../checks/npu-queue.c) test joined sequences
across hardware fetch boundaries. The
[application queue fixture](../../checks/npu-app-queue.c) verifies that
submissions wait until the producer collects a pending sequence handle, and
checks cache addresses and fence ownership across 1,024 jobs sharing three of
145 handles. The [two-fetch ReLU pair](../npu.md#prepare-the-two-fetch-relu-pair)
exercises the public ring with one fence per submission under modeled
interrupts and outputs. [Memory checks](../../checks/npu-memory.py) and
[MMU checks](../../checks/npu-mmu.py) test buffer and page-table admission.
[Idle checks](../../checks/npu-idle-queue.py) cover internal clock gating,
in-place resume, and fault retention, verifying that a resident job failing to
reach full idle before its deadline fails its fence and stays retained even if
its interrupt arrived on time. [Owner-event evidence](../evidence/npu-owner-events.jsonl)
covers notification waits and synchronous timeouts. The
[host worker check](../../checks/event-npu.py) confirms that a failed
cancellation read during MMU recovery reports the I/O error to the waiting
caller, that a missing interrupt expires at the requested deadline, and that
both failures retain the controller so a late interrupt emits no second reply.

## Capabilities

The board results cover returning images on ports 3-1 and 3-3.
In the [paired graphics workload](gpu.md), two speech tiles alternated on
CPU1 alongside Vulkan rendering, all 30 resident NPU jobs matched the full
reference, and both Vulkan fences in each pair finished before its NPU
interrupt. The [owner-event check](../designs/npu-owner-events.md) covers
deferred queue startup and bootstrap failure on the host. In the
[warm speech corpus](mimus.md), 32 recordings ran across 9,858 NPU jobs with
matching feature checksums on every recording, while five transcripts differed
from the CPU reference. Independent host replay of the frozen quantized graphs
reproduced all five board transcripts and log-probability checksums.

The NPU boots at 852 MHz and 800 mV. Entry IDs refer to the
[board results](../evidence/npu.jsonl).

| Capability | Board-demonstrated scope |
| --- | --- |
| Startup, IRQ completion, and local stop | The retired [finite diagnostic](../designs/npu-irq-completion.md) started in 4.0 ms, stopped locally and returned to ROM. ShuffleNetV2 took 2.91 ms from doorbell to IRQ 97. Its saturated two-byte output gives limited evidence of accuracy. |
| Model and operator admission | Published ShuffleNetV2 and selected neural-network (`NN`), scalar-processor (`SP`), activation, transpose, and shader graphs match reference outputs. Tests cover 15 single-operation graphs and two layer-normalization graphs. A separate run completes 200 jobs. The 184- and 276-frame attention layers run in blocks of 92 rows at 4.83 and 8.00 ms per job. The tested flat gather width fails at 65,536 elements. [Command format and limits](../hardware/npu-command-formats.md#shader-operations-kind-1) |
| Synchronous recovery and restart | Injected descriptor and command address MMU faults recover in about 32 ms. Under eight-core CPU load, 20 local stop and restart cycles produce 40 exact ShuffleNetV2 and `conv8` outputs. The run declaring a 520 KiB command budget and 1.5 s caller timeout executes single-fetch jobs with a slowest call of 6.615 ms and a maximum `CLOSE` plus local stop of 101.125 µs. [Lifecycle](../designs/npu-lifecycle.md) · `1796954556489889631-9102f56e` |
| [Clock changes after local stop](../designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops) | On port 3-1, the synchronous service stopped locally and restarted at 492 MHz and then 852 MHz. Live readbacks confirmed both rates at 800 mV. Both the fixed-rate control and the switched run matched 40 outputs under eight-core CPU load. |
| Resident queue | A ring with 31 resident slots and depth 64 demonstrates backpressure. The `relu` sweep averages 5.45 µs per job (183,400 jobs/s), and the `add` sweep averages 10.4 µs per job. Ring depth is bounded by the application's declared `in_flight` and available memory. [Resources](../designs/npu-resources.md) · `npu-status-runs-and-queue` |
| Graph supply and tensor links | An application registers 31 graphs at run time in 12.5 ms with no graphs linked into the OS. A separate image loads 18 graphs from a runner input region and runs them in 22.75 ms per pass. Compatible resident tensors link at queue open. `1793935520100554658-94afd2bd` · [Model-pack evidence](../evidence/npu-resources.jsonl) |
| Joined submissions ([issue 15](https://github.com/pedapudi/sunstoneos/issues/15)) | Two linked ReLU graphs match reference outputs through the public API with one fence per joined pair. A joined pair averages 10.365 µs versus 12.184 µs as two dependent jobs, and the first joined pair after gated idle takes 22.625 µs, meeting the single-fetch join milestone (524,280 bytes per fetch). [Joined sequences](../designs/npu-resources.md#joined-command-sequences) · `1796954447746298538-647795e8` |
| [Two-fetch ReLU pair](../npu.md#prepare-the-two-fetch-relu-pair) | On port 3-1, a 524,520-byte joined sequence crossed the hardware fetch boundary under one fence. Both cleared outputs matched after gated idle and on replay. Three gates and resumes completed with a longest resume of 7 µs, and the NPU stopped with zero retained work. `1797897496365777912-fafaa229` |
| Resident queue idle clocks | At the 10 ms gate threshold, the idle test records 34 gates and resumes with zero gates in 5 ms gaps. The longest ungate is 7 µs. First-job median latency is 16.67 µs after 20 ms idle and 6.88 µs after 5 ms. The joined-job image gates and resumes across three 20 ms gaps with exact outputs. Energy savings and break-even idle duration remain unmeasured. [Power owner](../designs/npu-idle-power-owner.md) · `1796895505999593045-3607f364` · `1796896511913674791-f6838835` |
| Sustained ReLU with CPU and GPU load | The queue completed 4,814,631 jobs in one minute with at least 79,711 per observed interval. The application verified the final tensor of each phase and the runner confirmed clean retirement for this small graph. [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Concurrent work and failure return | Four NPU jobs match with eight CPU workers active and measured overlap on every job. A separate application failure with an open queue returns to ROM within the 3 s limit and reports the NPU stopped with zero retained resources. `1793592717914134756-b95efca0` · `1794129852115418766-3f09a1ed` · [Failure return](../designs/failure-return.md) |

### Recognition

On port 3-1, the NPU-assisted Mimus image processes a 20.46 s recording of 512
encoder frames. It runs convolutional subsampling and all 16 encoder layers on
the NPU while keeping the audio front end and Connectionist Temporal
Classification (CTC) head on the CPU. WAV parsing through formatted text takes
249.164 ms across 772 NPU jobs, compared with 537.503 ms on eight CPU workers
(excluding model load, graph preparation, and runner transfer). Preparing 145
graphs takes 43.684 ms, including 2.053 ms of native setup. Both raw and
formatted transcripts and the feature checksum match the CPU reference, while
the log-probability checksum matches the quantized host simulator chain.

The queue walks ordered members of a Direct Memory Access (DMA) lease. In the
[host fixture](../../checks/npu-app-queue.c) with 145 handles and 290 tensors,
queue metadata tables occupy 28,864 bytes (down from 49,288 bytes).
[Mimus records](../evidence/mimus.jsonl) `1797917407238779442-fcf738b1` and
`1797902540945539507-da3233bb` differ by 113 µs on hardware, which is one pair
and cannot establish a throughput change ([CPU comparison](mimus.md)).

The encoder-only image opens a 96-graph pack in 33.719 ms and runs 768 jobs in
233.524 ms with every output Cyclic Redundancy Check (CRC) matching the
reference. It keeps up to two step jobs in flight with one tensor link per
layer (`1796968809383531182-4974dfe6`, [tiled execution](../designs/npu-tiled-execution.md)).

Host simulator runs reproduce the CPU transcript at 90, 300, 512, and 1,024
frames, and match CPU Word Error Rate (WER) on 12 held-out utterances at 5.63%
(8 errors in 142 words). Hardware reproduced the 90- and 512-frame transcripts
across 210 transcriptions with one model load. The 1,024-frame clip ran 2,568
NPU jobs with zero reported saturation and 10,256,544 bytes of arena space,
with step copies taking 274.745 ms of CPU time that can overlap NPU execution
([recognition status](mimus.md)).

The [Swish and multiply pair](../npu.md#prepare-swish-and-multiplication-across-two-fetches)
crosses two hardware fetches. Both the intermediate Swish tensor and the final
product tensor matched byte for byte after idle gating and on replay. Joined
execution averaged 94.391 ms per round versus 94.395 ms for two dependent jobs,
confirming the cross-fetch dependency without establishing a speedup over two
rounds ([record](../evidence/npu.jsonl) `1797921040770381976-cdcac335`).

On 3-1, [three jobs](../evidence/npu.jsonl) (`1798274248040861356-61da03bd`)
were outstanding before the first completion. The two low stages shared
their tensor on the device while a high-priority ReLU ran between them.
The application observed Swish, ReLU and product fences at 30.667, 61.304 and
125.046 ms from first submission. All three 5,632-byte outputs matched.
A joined job exposes only one fence and cannot switch at this boundary.

## Open work

1. **Production multi-fetch graphs.** On the host, the [command assembler](../../drivers/npu/nbg_assembly.c)
   reports a maximum of 5,320 bytes including the footer across the 145 graph
   registrations in the [Mimus pack](../evidence/mimus.jsonl)
   `1797953611418798776-2e61db15`. The [published ShuffleNetV2 model](../../tools/npu-models.json)
   needs 3,112 command bytes. Each graph fits in one fetch. When a production
   graph exceeds 524,280 command bytes, check an intermediate tensor and the
   final result under one fence.
2. **Fault recovery and repeated clock switching under load.** Qualify
   missing IRQ 97 delivery, startup refusals, repeated
   clock switches across local restarts, and thermal interruptions under
   concurrent load. Reopening the resident queue after `CLOSE` would require
   separate lifecycle changes. An [active wait timeout](../npu.md)
   drained successfully when the device delivered its completion IRQ.
3. **Idle power and shared SRAM.** Measure shared-SRAM access while internal
   clocks are gated, fault recovery from gated idle, and electrical power
   savings plus break-even idle time using an external current meter (the Power
   Management Integrated Circuit provider has no current readback for DCDC2).
   Physical domain-4 power-off remains unsupported because the boot ROM depends
   on shared SRAM. The failed physical-OFF diagnostic produced no return or
   retained first failure (`1793514996007883230-40e64d60`).
4. **Thermal stop and card boot.** [Passive CPU cooling](power-thermal.md)
   allows NPU work to continue. Qualify terminal thermal `STOP`, stale thermal
   readings, other sustained loads, and card-booted NPU execution
   using an admitted graph pack ([resident NPU](../designs/resident-npu.md)).
5. **Speech recognition parity and live peripherals.** Investigate the operations
   behind the [transcript differences](mimus.md#transcript-differences)
   (five deployed, three with fresh calibration),
   qualify paced NPU replay and live microphone/headset concurrency when
   accessories are attached, and compare native compilation against the
   pinned tools before migrating a workload ([compiler record](../npu-compiler.md)).
6. **Concurrent memory-bandwidth contention.** Measure speech recognition
   latency under concurrent GPU and CPU memory traffic. The combined benchmark
   loses 54% of its `relu` job rate when five CPU workers stream 6.5 GB/s. In
   the 512-frame profiling run, per-step tensor copies occupied 59.2 ms of CPU
   time (overlapped with NPU work). Measure their memory-bandwidth impact
   before adding per-job tensor rebinding ([concurrent benchmark](application.md),
   [tile buffers](../designs/npu-tiled-execution.md),
   `1794505489803680032-17215a28`).

## Evidence

Board results and their run conditions are in [npu.jsonl](../evidence/npu.jsonl).
