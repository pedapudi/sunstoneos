# Eight inference workers with GPU recognition

The [pinned eight-worker build](../status/mimus.md) ran the 512-frame
recording on 3-1. The GPU completed 336 jobs. The checked path took more
time than CPU-only recognition. The count does not establish how many
GPU results the engine consumed.

## The engine joins GPU readout across eight workers

The engine is the mimus revision named by [apps/mimus/source.json](../../apps/mimus/source.json); the relevant files are `firmware/components/asr/src/kernels.cc`, `exact_sum_readout.cc` and `include/mimus/asr/parallel.h`.

`HookFor` admits the exact-sum hook only on the task that installed it. `SetExactSumHook` records that task's `platform::TaskIdentity()`, so the recognizer owns every GPU Begin and Finish call and the other workers never share the mutable call record in `gpu_hook.cc`.

After the activation producers join, Begin lends immutable codes to the GPU. `HookedSums` computes the remaining CPU channels through `HookedBlocks`, calls Finish on the owner, then passes the returned sums to the synchronous `ForRowRanges`. Its callback creates private readout arguments and writes separate output rows, with residual accumulation and an elementwise sink on local values. Every worker joins before the next Finish can reuse the GPU sum region, and a non-elementwise sink completes on the owner after the whole call. The row splitter admits up to eight aligned ranges, small jobs use fewer workers, and stateful producers, LogMel scratch and unaligned packed-row repair keep their two-context limits. Asynchronous engine dispatch is disabled for eight workers.

The application requests a one-second kick-to-timeline deadline and
uses a 2,000-tick queue wait. The OS supervises application progress
separately. [Failure handling](../gpu-mimus-service.md#failure-classes)

## Fixed placement

`parallel_runtime.cc` places the owner on A76 core 6 and worker 1 on core 7, both at priority 3. Workers 2 through 7 run on A55 cores 0 through 5 at priority 2. The PMIC service runs at priority 3 on core 0, and USB and thermal at priority 4. The GPU service runs at priority 4 on core 6 with the priority-3 recognizer, and IRQ 95 keeps its core-6 route. Neither the IRQ nor GPU reply ownership moves to an inference worker.

The main task configures the worker pair with `mimus_parallel_init(6, 7)`.
The [placement model](recognition-dispatch.md) still uses an A76 pair.
The other six workers affect the time spent on CPU channels and readout.

## Cost

Six additional worker stacks cost 393,216 bytes and six private queue and task slots 5,760 bytes. A fully populated parallel dispatch adds six job messages and six completion messages relative to a pair, using the existing queue synchronization, and no GPU request, output copy or device operation. Sparse ranges keep the splitter's smaller active count. Heap, pools, stacks, model inputs and GPU regions stay within their reservations, and no heterogeneous CPU speed ratio is assumed.

## Qualified figures

| Figure | Value | Record |
| --- | --- | --- |
| Worker jobs completed in the focused fixture, core mask | 56, 255 | `gpu-eight-workers-software` |
| Host admission outcomes; CMake and header refusals | 13; 4 | `gpu-eight-workers-software` |
| Worker stacks; slots (native image) | 458,752 B; 6,720 B | `gpu-eight-workers-software` |
| Executable growth against the two-worker GPU plus CPU image | 6,336 B; mutable 401,440 B | `gpu-eight-workers-software` |

Records: [gpu-eight-workers.jsonl](../evidence/gpu-eight-workers.jsonl). The fixture runs eight emulated homogeneous CPUs, so it establishes software ordering, not A55 and A76 timing or GPU behavior.

## Limitations and open work

- The concurrent GPU and NPU composition owns optional-device conditions, combined asset admission and shared-provider lifecycle ([os-gpu-npu.md](os-gpu-npu.md)); this design admits neither NPU nor GPU performance commands.
- Measure sustained service latency and recovery alongside other device traffic.
