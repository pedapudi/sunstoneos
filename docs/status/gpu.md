# GPU

Native compute and offscreen graphics are implemented and board-demonstrated
for finite workloads on the PowerVR BXM-4-64 GPU. The OS links raw compute by
default (`SUNSTONE_GPU=ON`) and optionally links recorded-frame replay or the
Mesa Vulkan service (`SUNSTONE_GPU_RENDER=ON`).
[Implementation and application interfaces](../gpu.md)

## Capabilities

| Capability | Board-demonstrated scope | Evidence |
| --- | --- | --- |
| Live clock and voltage selection | Port 3-3 switched from 1008 MHz at 960 mV to 600 MHz at 800 mV and back. All eleven jobs matched in one firmware session with the NPU stopped. The voltage and frequency values are register readbacks. | [Comparison](../designs/gpu-performance.md#bench-comparison), [GPU runs](../evidence/gpu.jsonl) |
| Firmware lifecycle and normal retirement | Port 3-3 completed ten open, job, and close cycles plus one peer job with exact 65-element outputs, then shut off the GPU, parked the worker, and restored the power rails. Successful port 3-1 runs also verify native retirement. | [Owner lifecycle](../evidence/gpu-owner-events.jsonl), [GPU runs](../evidence/gpu.jsonl) |
| Raw compute ownership and visibility | Port 3-1 ran vector addition with two contexts and a replacement generation, rejected overlapping output and stale handles, and returned three exact jobs. Cached mappings preserved visibility on rewritten inputs and across context replacement. A two-dispatch firmware KICK command published the exact first output while the second fence was still pending. | [Compute queue](../evidence/gpu-compute-queue.jsonl), [Cache visibility](../evidence/gpu-slc-coherence.jsonl) |
| Articulated motion | On 3-1, 512 three-link trajectories of 64 steps took 441 µs in free motion, 556 µs with frictionless contact and 764 µs with sliding friction. One A76 took 1,711, 1,884 and 2,468 µs respectively. All three matched desktop MuJoCo within tolerance and chose the same actions. Friction changed the winner from 130 to 186. Times exclude setup, scoring and shutdown. | [Free motion and ground contact](../evidence/gpu-compute-queue.jsonl) |
| Step contact geometry and forces | On 3-3, PowerVR computed foot geometry and solved coupled contacts for 16 commands at each of six fixed poses. Host scoring recovered the same ordering as MuJoCo at every pose. The host assembled the contact matrices. This measures agreement at fixed poses, with no trajectory speedup claim. | [Capture and limits](../evidence/gpu-compute-queue.jsonl) |
| Opening the GPU during clock setup | One early open failed at CPU performance shutdown during a GPU clock read. The worker now drains accepted reads before parking. Repeating the early open returned the same 9,216 bytes as delayed startup and retired normally. The original timing remains unknown. | [Failure and repeat](../evidence/gpu-compute-queue.jsonl) |
| Batched physics predictions | A precompiled spring kernel on 3-1 advanced 65 force sequences by 64 steps in one 133 µs GPU job. All endpoints matched the host MuJoCo 4.2.0 reference within 0.00001 m and 0.00001 m/s. CPU scoring chose the same action. This covers one equation without contacts. | [Run 1798331692420501818-7d3062d6](../evidence/gpu-compute-queue.jsonl) |
| Fresh boot after an application fault | On 3-1, the application failed after two clients submitted jobs. The watchdog returned to FEL with the expected fault. A fresh image completed ten cycles and one peer job (checksum 8840). This tests restart after reset. The failure left no retirement receipt. | [Fault](../evidence/failure-return.jsonl) · [Restart](../evidence/gpu-compute-queue.jsonl) |
| Bounded failure handling | On 3-1, an injected timeout with a peer completion pending returned HANG to the owner and RESET to the peer. Both verified fresh 65-word jobs after restart. The [timeline check](../evidence/gpu.jsonl) `1797969279046215677-fa75de33` was inconclusive on whether the peer update became visible after admission closed. Direct Memory Access (DMA) activity at isolation remains unknown. A separate application-failure run on port 3-3 retired the GPU and accounted for an abandoned output. | [Timeout recovery](../evidence/gpu-slc-coherence.jsonl), [Failure return](../evidence/failure-return.jsonl) |
| Recorded Vulkan frame replay | A persistent 64 × 64 triangle target rendered 100 identical frames. The reported image matched the llvmpipe software renderer byte for byte. Median kick to completion read was 400 µs and median call to return was 592 µs. | [Replay evidence](../evidence/gpu-graphics.jsonl) |
| Native Mesa Vulkan graphics | Port 3-1 alternated two live offscreen framebuffers with one draw in flight. Each image remained intact after drawing to the other. All 245,760 pixels across 60 frames matched llvmpipe. Pipeline compilation took 4.263 ms. Submit to fence took 633 µs at the median and 804 µs at most. | [Cube evidence](../evidence/gpu-vulkan-on-board.jsonl), [Cached buffers](../evidence/gpu-slc-coherence.jsonl) |
| Vulkan queue dependencies | On 3-1 the first draw in each pair waited on a timeline semaphore. All 30 first fences were pending before the other queue submitted its draw. Both fences completed, every timeline value matched, and the board rendered 60 exact frames. The worker serializes draws. Independent compute queues can both have work in flight. | [Two-queue run](../evidence/gpu-vulkan-on-board.jsonl) `1797928303578387728-25ad1e8e` |
| Rendering with resident NPU inference | On 3-3 two queues rendered 21,600 frames while the NPU alternated between two speech inputs. Every pixel and all 10,800 outputs matched. The Vulkan timeline crossed 2³². Outstanding requests overlapped for 19.743 s during the 94.659 s run. The GPU shut off and the NPU stopped cleanly. | [Scope and timing](../designs/gpu-vulkan-on-board.md) · [Record](../evidence/gpu-vulkan-on-board.jsonl) `1797957654246664993-b95cc29b` |
| Vulkan recovery after an application pause | At a 44 °C CPU test trip on 3-3, the application paused between draw pairs while one NPU job finished. Both Vulkan queues resumed at the restored CPU rates. All 2,400 frames and 1,200 speech outputs matched. | [Cooling record](../evidence/gpu-vulkan-on-board.jsonl) `1797967938495681619-e7e0ee5b` |
| Vulkan admission during CPU cooling | On 3-3 the entry sample showed CPU-L throttling and the successful return sample showed NORMAL 168.597 ms later. The NPU completed a matching job in that interval. All 2,040 frames and 1,020 speech outputs matched. | [Admission record](../evidence/gpu-vulkan-on-board.jsonl) `1797969251142204379-9dc42682` |
| Native Mesa Vulkan compute and transfer | Port 3-1 ran one compute dispatch followed by a semaphore-ordered transfer. Both fences completed and all 100 reference words matched, including the 24-word copy and guards. The batched filter and a 16-bit floating-point (binary16) computation also produced exact results. | [Vulkan evidence](../evidence/gpu-vulkan-on-board.jsonl), [Binary16 evidence](../evidence/gpu.jsonl) |
| GPU, NPU and CPU concurrency | The GPU completed 217,322 small vector adds in one minute with five CPU memory streams and NPU rectified linear unit (ReLU) jobs. Each of the four final GPU slots matched. The service parked and powered off the GPU. The test kept both accelerator leases throughout the load. | [Record](../evidence/latency.jsonl) `1797899990885859274-de5a7821` |
| Recognition compatibility | On 3-1 the pinned eight-worker build completed 336 GPU jobs on 512 frames with exact CPU-reference text and checksums. WAV parsing through formatting took 4,834.654 ms with scalar CPU checks. A separate Mimus build with Arm NEON SIMD verification took 2,662.676 ms on the 512-frame input with all rows checked and zero fallback rows. | [Matched comparison](mimus.md) · [Cooperative program](../evidence/gpu-recognition.jsonl) |
| GPU power | The default operating point uses 1008 MHz and 960 mV. Port 3-1 verified the startup rail increase from 800 mV to 960 mV. Board receipts establish GPU shutdown and rail restoration for the named returning runs. | [Vendor point evidence](../evidence/gpu-vendor-default.jsonl), [Owner lifecycle](../evidence/gpu-owner-events.jsonl) |

Host checks cover live operating-point sequencing between 600 MHz at 800 mV
and 1008 MHz at 960 mV, owner notification and deadline races, Vulkan virtual
memory (VM) edits and cleanup, multiple live render targets, parameter
free-list growth, and reset notification routing. Board testing showed that
the ordinary firmware FENCE command tests equality on its shared word
instead of greater-or-equal ordering. The Vulkan service therefore resolves timeline
semaphores on the CPU and supplies firmware with binary fence generations.
Lifecycle wake counters span the full run, so the quiet-phase wake rate and
core Wait-For-Interrupt (WFI) residency remain unmeasured.
[Performance changes](../designs/gpu-performance.md),
[Owner waits](../designs/gpu-owner-events.md),
[Vulkan design](../designs/gpu-vulkan-on-board.md)

The inline argument application binary interface (ABI) loads shader arguments
into shared registers once per hardware task instead of once per lane. The
one-element vector add passed on port 3-1 through ten owner jobs and one peer
job. The [four-elements-per-lane program](../designs/concurrent-accel.md#arguments-once-per-task)
with inline arguments reached 1,179.3 jobs/s on port 3-1. A serial job took
886.8 µs, or 917.2 µs including output cache synchronization. The four final
1 MiB slots matched all 1,048,576 sums, while intermediate outputs were
overwritten. [Record](../evidence/gpu.jsonl) `1797922227585944006-abfa87f0`.
The 2.13 GB/s measurement came from a different build that used per-lane
argument loads. [Inline arguments](../evidence/gpu-compute-queue.jsonl),
[Concurrent workload design](../designs/concurrent-accel.md)

## Compute roofline

At 1008 MHz the BXM-4-64 has a theoretical peak of 32.3 billion 32-bit
floating-point (FP32) multiply-accumulate operations per second (GMAC/s), or
64.5 GMAC/s for 16-bit floating-point (FP16). Each measured rate below applies
to its named input and timing interval. The reference speech recognition
kernel requires exact integer sums for 16-bit signed (`int16`) activations
multiplied by 8-bit signed (`int8`) weights. A binary16 significand has only
11 bits of precision and cannot represent every `int16` activation exactly, so
the FP16 peak does not apply to the exact recognition shader.
[Compute throughput](../designs/gpu-compute-throughput.md)

The empty-job benchmark measured 36–45 µs from firmware KICK to job start and
about 62 µs from start to end. Disabling firmware clock gating and raising
context priority left both intervals unchanged. Batching multiple dispatches
into one submission amortizes that fixed per-submission overhead.
[Dispatch timing](../evidence/gpu.jsonl)

On 3-1, a high-priority compute context interrupted a running normal
grid. With high and low submitted in either order, firmware saved the
normal context, ran high to completion, then resumed normal from the
same snapshot before running low. The check verified 4,194,889 output
words, including the last workgroup of both normal grids. This establishes
mid-grid preemption for this workload. It gives no maximum switch delay
or evidence of preemption inside a workgroup. The production image
leaves firmware tracing off. In that build high finished first, normal
second and low last in both orders. All 715 words across 11 jobs matched.
[Production run, 1798275426103901968-446f9099](../evidence/gpu.jsonl) and
[Compute trace and output verification, 1798272503271557770-22ed472f](../evidence/gpu.jsonl)

### Compute interruption latency

On 3-1, [two Vulkan queues](../evidence/gpu-vulkan-on-board.jsonl)
(`1798274953080307706-9602b094`) ran a short normal grid during a long low
grid. Firmware saved low and resumed it from its snapshot. Both fences
completed without reset and all 262,144 words matched. The short fence
took 1,055 µs from submission, including execution.

| Firmware interval | Native normal to high, two orders | Vulkan low to normal |
| --- | --- | --- |
| Urgent queue update to kick | 116.57 and 111.24 µs | 116.32 µs |
| Save within that interval | 34.03 and 32.25 µs | 37.08 µs |
| Urgent completion to original resume marker | 71.11 and 69.33 µs | 78.22 µs |

The [firmware trace](../designs/gpu-performance.md) clock counts 256 cycles
per tick at 1,008 MHz. In the two rings in each captured `output.bin`,
match context IDs and subtract timestamps for MAIN 14 to 122, CSW 5 to 4
and MAIN 6 to CSW 29 respectively. The last interval includes dispatch.
These three traced switches give no worst-case bound.

With both accelerators running in the small vector-add and ReLU fixture,
adding 6.46 GB/s of CPU DRAM streaming reduced GPU throughput from 7,344 to
3,512 jobs/s and NPU throughput from 175,536 to 81,744 jobs/s. Worst observed
completion wakes under streaming were 17.042 µs for the GPU and 9.958 µs for
the NPU. The larger-job comparison also showed substantial rate losses under
CPU streaming. Scheduling work that shares DRAM therefore requires measuring
concurrent memory bandwidth alongside accelerator occupancy.
[Concurrent workload design](../designs/concurrent-accel.md),
[Concurrent workload evidence](../evidence/latency.jsonl)

| Workload | Measured on the board |
| --- | --- |
| Raw queue, count-zero vector shader | Port 3-1 measured 3.542 µs median submit and 103.667 µs median serial round trip. Chaining eight dispatches cost 13.058 µs per dispatch and chaining 64 cost 3.359 µs (297,751 dispatches/s). The separate eight-job vector check produced 520 exact output words in reverse collection order. [Fast path](../designs/gpu-fast-path.md) · `1797898471624297720-2aded398` |
| Register-resident FP32 and local-memory integer matrix multiplication (GEMM) | The same-input compiler comparison on port 3-1 measured 24.61 versus 13.65 GMAC/s on the FP32 arithmetic kernel and 4.735 versus 3.49 GMAC/s on the integer fixture, with exact outputs. [Compiler evidence](../evidence/gpu.jsonl), [Co-issue design](../designs/gpu-pco-coissue.md) |
| Pre-tiled GEMM and 2D convolution | Port 3-1 measured exact `int8` GEMM at 8.078 GMAC/s with 66,048 sums checked, up from 7.173 GMAC/s in the matching fixture. The same run measured 9.158 GMAC/s for FP32 GEMM and 7.532 GMAC/s for the separate local-memory FP32 GEMM. Other exact tiled fixtures cover FP16 and `int32` GEMM and FP32, FP16, and `int32` convolution. Separate read probes measured 10.78 GB/s from system-level cache (SLC) and 5.05 GB/s streaming from DRAM. [GPU runs](../evidence/gpu.jsonl), [Tiled layout](../designs/gpu-compute-layout.md) |
| Vulkan 32-tap RGBA filter | The same shader and input took 25.102 ms for 32 measured images with eight command buffers, and 23.569 ms with eight dispatches in one command buffer, both with one KICK per round. Outputs were exact. The single-command-buffer rate is 1.424 GMAC/s. [Vulkan evidence](../evidence/gpu-vulkan-on-board.jsonl) |
| Recognition grid replay | The 148-grid replay used original model weights and deterministic synthetic signed activations. The packed variant with ordinary device caching took 176.722 ms, or 3.199 GMAC/s, with exact sums. Expanding both operands and reading weights directly took 234.573 ms, or 2.410 GMAC/s. This fixture measures queue and shader execution for fixed grids. [Replay evidence](../evidence/gpu-linear-replay.jsonl) |
| Recognition with recorded audio | In the matched reference timing comparison on port 3-1, GPU placement took 327.476 ms and CPU-only took 135.474 ms. The GPU performed 33.5% of the linear work. CPU-only remains the selected placement. [Recognition comparison](../evidence/gpu.jsonl) |

The [queue benchmark](../designs/gpu-fast-path.md#qualified-figures)
reported 40,056 completions in both the application and the GPU owner, with no
busy retries. The GPU shut down and its worker parked. The serial 99th-percentile
(p99) latency of 109.167 µs exceeded the 50 µs goal, and the depth-four pipeline
delivered 9,611 jobs/s against a goal of 10,000 jobs/s.

## Open work

1. Reduce queue wait time without bypassing any output checks, and qualify
   sustained recognition and recovery with the cooperative program.
2. Trace the Vulkan admission wait and wake during [CPU cooling](power-thermal.md)
   to verify that the task blocks inside the driver. Qualify clock changes with
   both accelerators active, critical shutdown, and recovery from a GPU that
   cannot advance while memory traffic is outstanding. The forced timeout
   exercises a controlled missing-completion case, and the code's retained
   failure path does not establish that every hardware fault can be isolated.
3. Exercise independent rendering under load, free-list growth, and reset
   notification routing on hardware before qualifying mixed-engine workloads or
   connecting graphics output to a display. Measure quiet owner wakes and core
   idle residency in a dedicated window.
4. Calibrate the host-checked GPU-master interconnect traffic counters before
   using them to attribute stalls to measured bytes.
   [Traffic counters](../designs/gpu-nsi-traffic.md)

## Evidence

Board records name the workload, image, conditions, result, and retirement
scope. [Evidence rules](../evidence.md), [GPU records](../evidence/gpu.jsonl)
